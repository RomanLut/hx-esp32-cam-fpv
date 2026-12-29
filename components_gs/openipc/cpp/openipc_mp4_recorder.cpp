#include "openipc_mp4_recorder.h"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "Log.h"
#include "openipc_sps.h"
// minimp4 is a single-header library whose implementation is always compiled (its
// MINIMP4_IMPLEMENTATION guard is commented out upstream), so it is included in exactly
// this translation unit.
#include "minimp4.h"

namespace gs::openipc
{

namespace
{

// The MP4 track timescale is the RTP video clock (90 kHz), so RTP timestamp
// differences are sample durations as they are.
constexpr uint32_t kTimescale = 90000;
// Bounds of a duration measured by arrival time (streams without RTP timestamps): a gap
// longer than this is a pause in reception, not the frame interval, and is not
// stretched into one long frame.
constexpr uint32_t kMinDuration = kTimescale / 240;
constexpr uint32_t kMaxDuration = kTimescale / 5;
// Largest RTP timestamp step taken as a duration. Frames lost on the link make the
// step longer than the frame interval, and the previous picture is shown for that time,
// as it was live; a larger step is a camera restart or timestamp jump.
constexpr uint32_t kMaxRtpDuration = kTimescale;
// Duration of a picture before any interval was measured (30 fps).
constexpr uint32_t kDefaultDuration = kTimescale / 30;
// Most picture data held while the next file is being opened: over 2 s at 25 Mbit/s. The
// file normally comes within one transport tick (0.25 s on Android).
constexpr size_t kMaxHeldBytes = 8 * 1024 * 1024;
// A power cut takes at most what came after the last sync.
constexpr auto kSyncPeriod = std::chrono::seconds(2);
// minimp4 collects the header in a buffer of a fixed size plus that of the SPS and PPS, and writes the VPS into it without
// counting it. 127 bytes were measured to be left; a longer one runs over the end of the buffer. The VPS of cameras and
// encoders has 20 to 40 bytes. The length of a parameter set is a 16-bit number in the file.
constexpr size_t kMaxVpsBytes = 100;
constexpr size_t kMaxParameterSetBytes = 4096;
// With a 32-bit off_t, the default on 32-bit Linux, the recording fails at 2 GB.
static_assert(sizeof(off_t) >= 8, "build with _FILE_OFFSET_BITS=64");
// Box sizes up to the end of the duration field (box header, version/flags, times,
// timescale or track id/reserved, duration) for version 0 and version 1.
constexpr size_t kMvhdSizeV0 = 8 + 4 + 4 + 4 + 4 + 4;
constexpr size_t kMvhdSizeV1 = 8 + 4 + 8 + 8 + 4 + 8;
constexpr size_t kTkhdSizeV0 = 8 + 4 + 4 + 4 + 4 + 4 + 4;
constexpr size_t kTkhdSizeV1 = 8 + 4 + 8 + 8 + 4 + 4 + 8;
constexpr size_t kMdhdSizeV0 = 8 + 4 + 4 + 4 + 4 + 4;
constexpr size_t kMdhdSizeV1 = 8 + 4 + 8 + 8 + 4 + 8;

//===================================================================================
//===================================================================================
// minimp4 write callback: positional write into the recording file descriptor.
int writeCallback(int64_t offset, const void* buffer, size_t size, void* token)
{
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(token));
    const uint8_t* p = static_cast<const uint8_t*>(buffer);
    while (size > 0)
    {
        const ssize_t written = pwrite(fd, p, size, static_cast<off_t>(offset));
        if (written < 0 && errno == EINTR)
        {
            continue;
        }
        if (written <= 0)
        {
            return 1;
        }
        p += written;
        offset += written;
        size -= static_cast<size_t>(written);
    }
    return 0;
}

//===================================================================================
//===================================================================================
// Big-endian field access for the box patcher.
uint32_t readU32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

//===================================================================================
//===================================================================================
// Writes a big-endian 32-bit value.
void writeU32(uint8_t* p, uint32_t value)
{
    p[0] = static_cast<uint8_t>(value >> 24);
    p[1] = static_cast<uint8_t>(value >> 16);
    p[2] = static_cast<uint8_t>(value >> 8);
    p[3] = static_cast<uint8_t>(value);
}

//===================================================================================
//===================================================================================
// Writes a big-endian 64-bit value.
void writeU64(uint8_t* p, uint64_t value)
{
    writeU32(p, static_cast<uint32_t>(value >> 32));
    writeU32(p + 4, static_cast<uint32_t>(value));
}

//===================================================================================
//===================================================================================
// Writes a duration field of a version 0 (32-bit) or version 1 (64-bit) full box.
void writeDuration(uint8_t* p, uint8_t version, uint64_t duration)
{
    if (version == 1)
    {
        writeU64(p, duration);
    }
    else
    {
        writeU32(p, static_cast<uint32_t>(std::min<uint64_t>(duration, 0xFFFFFFFEu)));
    }
}

//===================================================================================
//===================================================================================
// Checks that a full box (version 0 or 1) is long enough for the fields read or written:
// v0_size / v1_size are the box sizes up to the end of the duration field.
bool fullBoxFits(const uint8_t* header, long box, size_t box_size, size_t v0_size, size_t v1_size)
{
    if (box < 0 || box_size < 12)
    {
        return false;
    }
    const uint8_t version = header[box + 8];
    return (version == 0 && box_size >= v0_size) || (version == 1 && box_size >= v1_size);
}

//===================================================================================
//===================================================================================
// Finds a child box of the given type in [begin, end); returns its offset or -1.
// size_out receives the box size.
long findBox(const uint8_t* data, size_t begin, size_t end, const char* type, size_t& size_out)
{
    size_t offset = begin;
    while (offset + 8 <= end)
    {
        const uint32_t size = readU32(data + offset);
        if (size < 8 || offset + size > end)
        {
            return -1;
        }
        if (std::memcmp(data + offset + 4, type, 4) == 0)
        {
            size_out = size;
            return static_cast<long>(offset);
        }
        offset += size;
    }
    return -1;
}

//===================================================================================
//===================================================================================
// Strips the Annex-B start code from a stored parameter set.
std::vector<uint8_t> withoutStartCode(const std::vector<uint8_t>& nal)
{
    const size_t prefix = AccessUnitAssembler::startCodeSize(nal.data(), nal.size());
    return std::vector<uint8_t>(nal.begin() + static_cast<std::ptrdiff_t>(prefix), nal.end());
}

//===================================================================================
//===================================================================================
// Finishes the file and frees the muxer. MP4E_close frees every track buffer except
// the H.265 VPS (vvps), which would leak once per H.265 recording; the submodule is
// not patched, so the VPS buffers are released here first.
void closeMux(MP4E_mux_t* mux)
{
    const unsigned track_count = static_cast<unsigned>(mux->tracks.bytes / sizeof(track_t));
    for (unsigned i = 0; i < track_count; i++)
    {
        minimp4_vector_reset(&(reinterpret_cast<track_t*>(mux->tracks.data) + i)->vvps);
    }
    MP4E_close(mux);
}

//===================================================================================
//===================================================================================
// Patches mvhd (movie timescale), every tkhd (movie timescale) and mdhd (track timescale).
// Returns false if moov/mvhd is missing or any of the boxes is too short for its
// version's fields; the buffer may then be partly patched.
bool patchDurationsInPlace(uint8_t* header, size_t size, uint64_t duration_90k)
{
    size_t moov_size = 0;
    const long moov = findBox(header, 0, size, "moov", moov_size);
    if (moov < 0)
    {
        return false;
    }
    const size_t moov_begin = static_cast<size_t>(moov) + 8;
    const size_t moov_end = static_cast<size_t>(moov) + moov_size;
    size_t box_size = 0;
    const long mvhd = findBox(header, moov_begin, moov_end, "mvhd", box_size);
    if (!fullBoxFits(header, mvhd, box_size, kMvhdSizeV0, kMvhdSizeV1))
    {
        return false;
    }
    const uint8_t mvhd_version = header[mvhd + 8];
    const size_t mvhd_fields = static_cast<size_t>(mvhd) + 12 + (mvhd_version == 1 ? 16 : 8);
    const uint32_t movie_timescale = readU32(header + mvhd_fields);
    if (movie_timescale == 0)
    {
        return false;
    }
    const uint64_t movie_duration = duration_90k * movie_timescale / kTimescale;
    writeDuration(header + mvhd_fields + 4, mvhd_version, movie_duration);

    size_t offset = moov_begin;
    while (offset < moov_end)
    {
        size_t trak_size = 0;
        const long trak = findBox(header, offset, moov_end, "trak", trak_size);
        if (trak < 0)
        {
            break;
        }
        const size_t trak_begin = static_cast<size_t>(trak) + 8;
        const size_t trak_end = static_cast<size_t>(trak) + trak_size;
        const long tkhd = findBox(header, trak_begin, trak_end, "tkhd", box_size);
        if (tkhd >= 0)
        {
            if (!fullBoxFits(header, tkhd, box_size, kTkhdSizeV0, kTkhdSizeV1))
            {
                return false;
            }
            const uint8_t version = header[tkhd + 8];
            // tkhd: creation/modification time, track id, reserved, then the duration.
            writeDuration(header + tkhd + 12 + (version == 1 ? 24 : 16), version, movie_duration);
        }
        size_t mdia_size = 0;
        const long mdia = findBox(header, trak_begin, trak_end, "mdia", mdia_size);
        if (mdia >= 0)
        {
            const long mdhd = findBox(header, static_cast<size_t>(mdia) + 8, static_cast<size_t>(mdia) + mdia_size, "mdhd", box_size);
            if (mdhd >= 0)
            {
                if (!fullBoxFits(header, mdhd, box_size, kMdhdSizeV0, kMdhdSizeV1))
                {
                    return false;
                }
                const uint8_t version = header[mdhd + 8];
                const size_t fields = static_cast<size_t>(mdhd) + 12 + (version == 1 ? 16 : 8);
                const uint32_t track_timescale = readU32(header + fields);
                writeDuration(header + fields + 4, version, duration_90k * track_timescale / kTimescale);
            }
        }
        offset = trak_end;
    }
    return true;
}

}

//===================================================================================
//===================================================================================
// Finishes a recording still open.
OpenIpcMp4Recorder::~OpenIpcMp4Recorder()
{
    stop();
}

//===================================================================================
//===================================================================================
// Arms recording into fd; the file starts at the next keyframe.
bool OpenIpcMp4Recorder::start(int fd, const std::string& path)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    closeLocked();
    m_needs_next_file = false;
    m_codec_known = false;
    dropHeldLocked();
    if (fd < 0)
    {
        return false;
    }
    armLocked(fd, path);
    LOGI("OpenIPC recording armed: {}", path);
    return true;
}

//===================================================================================
//===================================================================================
// Reports whether the recording waits for its next file.
bool OpenIpcMp4Recorder::needsNextFile() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_needs_next_file;
}

//===================================================================================
//===================================================================================
// Goes on in a new file after the stream parameters changed: writes the pictures held
// since then. Without held pictures the file starts at the next keyframe.
bool OpenIpcMp4Recorder::continueInto(int fd, const std::string& path)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (fd < 0)
    {
        return false;
    }
    if (!m_needs_next_file)
    {
        ::close(fd);
        return false;
    }
    m_needs_next_file = false;
    armLocked(fd, path);
    LOGI("OpenIPC recording continues: {} ({} pictures held)", path, m_held.size());
    for (const HeldUnit& held : m_held)
    {
        writeUnitLocked(held.unit, held.arrival);
    }
    dropHeldLocked();
    return true;
}

//===================================================================================
//===================================================================================
// Resets the per-file state for a new descriptor.
void OpenIpcMp4Recorder::armLocked(int fd, const std::string& path)
{
    m_fd = fd;
    m_path = path;
    // Each recording measures its own frame interval: the previous file's last
    // duration does not carry over into the first picture of this one.
    m_samples = 0;
    m_duration_90k = 0;
    m_last_duration = kDefaultDuration;
    m_pending.clear();
    m_pending_keyframe = false;
    m_pending_has_rtp_timestamp = false;
    m_synced = std::chrono::steady_clock::now();
}

//===================================================================================
//===================================================================================
// Writes the last sample and closes the file.
bool OpenIpcMp4Recorder::stop()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool complete = closeLocked();
    m_needs_next_file = false;
    loseHeldLocked("stopped before the next file was open");
    return complete;
}

//===================================================================================
//===================================================================================
// Reports whether a recording is armed, running or waiting for its next file.
bool OpenIpcMp4Recorder::isRecording() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_fd >= 0 || m_needs_next_file;
}

//===================================================================================
//===================================================================================
// Number of samples written to the current/last file.
uint64_t OpenIpcMp4Recorder::samplesWritten() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_samples;
}

//===================================================================================
//===================================================================================
// Converts an Annex-B access unit to MP4 sample data.
std::vector<uint8_t> OpenIpcMp4Recorder::annexBToLengthPrefixed(const uint8_t* data, size_t size, bool h265)
{
    std::vector<uint8_t> out;
    out.reserve(size + 16);
    size_t pos = 0;
    // Find the first start code.
    while (pos + 3 <= size && AccessUnitAssembler::startCodeSize(data + pos, size - pos) == 0)
    {
        pos++;
    }
    while (pos < size)
    {
        const size_t prefix = AccessUnitAssembler::startCodeSize(data + pos, size - pos);
        if (prefix == 0)
        {
            break;
        }
        const size_t nal_begin = pos + prefix;
        size_t next = nal_begin;
        while (next + 3 <= size && AccessUnitAssembler::startCodeSize(data + next, size - next) == 0)
        {
            next++;
        }
        if (next + 3 > size)
        {
            next = size;
        }
        size_t nal_end = next;
        // A 4-byte start code's leading zero belongs to the next NAL unit, and
        // trailing_zero_8bits are not part of the NAL unit either.
        while (nal_end > nal_begin && data[nal_end - 1] == 0)
        {
            nal_end--;
        }
        if (nal_end > nal_begin)
        {
            const int type = h265 ? ((data[nal_begin] & 0x7e) >> 1) : (data[nal_begin] & 0x1f);
            const bool parameter_set_or_aud = h265 ? (type >= 32 && type <= 35) : (type == 7 || type == 8 || type == 9);
            if (!parameter_set_or_aud)
            {
                const uint32_t len = static_cast<uint32_t>(nal_end - nal_begin);
                out.push_back(static_cast<uint8_t>(len >> 24));
                out.push_back(static_cast<uint8_t>(len >> 16));
                out.push_back(static_cast<uint8_t>(len >> 8));
                out.push_back(static_cast<uint8_t>(len));
                out.insert(out.end(), data + nal_begin, data + nal_end);
            }
        }
        pos = next;
    }
    return out;
}

//===================================================================================
//===================================================================================
// Adds one access unit: starts the file at a keyframe, and ends it when the unit's
// stream parameters are not those of the file. width and height are the decoder's, used
// when the SPS does not tell the size.
void OpenIpcMp4Recorder::writeAccessUnit(const AccessUnit& unit,
                                         const ParameterSets& parameters,
                                         int width,
                                         int height,
                                         std::chrono::steady_clock::time_point arrival)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!unit.has_vcl)
    {
        return;
    }
    if (m_fd < 0 && !m_needs_next_file)
    {
        return;
    }
    if (m_codec_known && unit.h265 != m_h265)
    {
        // Also while the next file is awaited or still empty.
        LOGW("OpenIPC recording stopped: codec changed");
        closeLocked();
        m_needs_next_file = false;
        loseHeldLocked("codec changed");
        return;
    }
    if (m_needs_next_file)
    {
        holdUnitLocked(unit, parameters, arrival);
        return;
    }
    if (m_mux == nullptr)
    {
        if (!unit.keyframe || !parameters.complete(unit.h265))
        {
            return;
        }
        m_parameters = parameters;
        if (!openMuxLocked(unit.h265, width, height))
        {
            closeLocked();
            return;
        }
    }
    else if (!(m_parameters == parameters))
    {
        // The file's header holds the only copy of the parameter sets (samples carry
        // none), so a picture coded with others cannot be decoded from it.
        LOGI("OpenIPC recording: stream parameters changed, going on in a new file");
        if (!closeLocked())
        {
            // A failed write ends the recording here as it does within a file.
            return;
        }
        m_needs_next_file = true;
        holdUnitLocked(unit, parameters, arrival);
        return;
    }
    writeUnitLocked(unit, arrival);
}

//===================================================================================
//===================================================================================
// Keeps a picture for the next file. The first one kept is a keyframe; parameters that
// change once more, or too much data, start over at the next keyframe.
void OpenIpcMp4Recorder::holdUnitLocked(const AccessUnit& unit, const ParameterSets& parameters, std::chrono::steady_clock::time_point arrival)
{
    if (!m_held.empty() && !(m_parameters == parameters))
    {
        loseHeldLocked("stream parameters changed again before the next file was open");
    }
    if (m_held.empty())
    {
        if (!unit.keyframe || !parameters.complete(unit.h265))
        {
            return;
        }
        m_parameters = parameters;
    }
    if (m_held_bytes + unit.data.size() > kMaxHeldBytes)
    {
        loseHeldLocked("the next file takes too long");
        return;
    }
    m_held.push_back({unit, arrival});
    m_held_bytes += unit.data.size();
}

//===================================================================================
//===================================================================================
// Gives up the pictures kept for the next file and logs that they are missing.
void OpenIpcMp4Recorder::loseHeldLocked(const char* reason)
{
    if (!m_held.empty())
    {
        LOGW("OpenIPC recording: {} pictures are missing: {}", m_held.size(), reason);
    }
    dropHeldLocked();
}

//===================================================================================
//===================================================================================
// Forgets the pictures kept for the next file.
void OpenIpcMp4Recorder::dropHeldLocked()
{
    m_held.clear();
    m_held_bytes = 0;
}

//===================================================================================
//===================================================================================
// Writes the previous access unit and holds this one: the duration of the previous one is
// the RTP timestamp step to this one (arrival interval for streams without timestamps).
void OpenIpcMp4Recorder::writeUnitLocked(const AccessUnit& unit, std::chrono::steady_clock::time_point arrival)
{
    if (m_fd < 0)
    {
        return;
    }
    if (m_mux == nullptr && !openMuxLocked(unit.h265, 0, 0))
    {
        closeLocked();
        return;
    }
    if (!m_pending.empty())
    {
        uint32_t duration = 0;
        if (unit.has_rtp_timestamp && m_pending_has_rtp_timestamp)
        {
            // Camera time: arrival times are bunched by FEC recovery and reordering.
            duration = unit.rtp_timestamp - m_pending_rtp_timestamp;
            duration = duration == 0 || duration > kMaxRtpDuration ? m_last_duration : duration;
        }
        else
        {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(arrival - m_pending_tp).count();
            duration = static_cast<uint32_t>(elapsed * kTimescale / 1000000);
            duration = duration < kMinDuration || duration > kMaxDuration ? m_last_duration : duration;
        }
        if (!writePendingLocked(duration))
        {
            // Storage full or the file went away: end the recording instead of
            // dropping every further picture while still reporting it as running.
            closeLocked();
            return;
        }
    }
    m_pending = annexBToLengthPrefixed(unit.data.data(), unit.data.size(), unit.h265);
    m_pending_keyframe = unit.keyframe;
    m_pending_tp = arrival;
    m_pending_rtp_timestamp = unit.rtp_timestamp;
    m_pending_has_rtp_timestamp = unit.has_rtp_timestamp;
}

//===================================================================================
//===================================================================================
// Creates the muxer and its video track from m_parameters.
bool OpenIpcMp4Recorder::openMuxLocked(bool h265, int width, int height)
{
    const std::vector<uint8_t> vps = withoutStartCode(m_parameters.vps);
    const std::vector<uint8_t> sps = withoutStartCode(m_parameters.sps);
    const std::vector<uint8_t> pps = withoutStartCode(m_parameters.pps);
    if ((h265 && vps.size() > kMaxVpsBytes) || sps.size() > kMaxParameterSetBytes || pps.size() > kMaxParameterSetBytes)
    {
        LOGE("OpenIPC recording: unusual stream parameters ({}, {} and {} bytes)", vps.size(), sps.size(), pps.size());
        return false;
    }
    // The size comes from the SPS: right after a resolution change the decoder still
    // reports the previous one.
    SpsPictureSize size;
    if (readSpsPictureSize(m_parameters.sps.data(), m_parameters.sps.size(), h265, size))
    {
        width = size.width;
        height = size.height;
    }
    m_mux = MP4E_open(0, 1, reinterpret_cast<void*>(static_cast<intptr_t>(m_fd)), writeCallback);
    if (m_mux == nullptr)
    {
        LOGE("OpenIPC recording: MP4E_open failed");
        return false;
    }
    m_h265 = h265;
    m_codec_known = true;
    MP4E_track_t track = {};
    track.object_type_indication = m_h265 ? MP4_OBJECT_TYPE_HEVC : MP4_OBJECT_TYPE_AVC;
    track.language[0] = 'u';
    track.language[1] = 'n';
    track.language[2] = 'd';
    track.track_media_kind = e_video;
    track.time_scale = kTimescale;
    track.default_duration = m_last_duration;
    track.u.v.width = width > 0 ? width : 1280;
    track.u.v.height = height > 0 ? height : 720;
    m_track = MP4E_add_track(m_mux, &track);
    if (m_track < 0)
    {
        return false;
    }
    // They fail when there is no memory for a copy. A file without them cannot be decoded.
    if ((m_h265 && MP4E_set_vps(m_mux, m_track, vps.data(), static_cast<int>(vps.size())) != MP4E_STATUS_OK) ||
        MP4E_set_sps(m_mux, m_track, sps.data(), static_cast<int>(sps.size())) != MP4E_STATUS_OK ||
        MP4E_set_pps(m_mux, m_track, pps.data(), static_cast<int>(pps.size())) != MP4E_STATUS_OK)
    {
        LOGE("OpenIPC recording: the stream parameters cannot be stored");
        return false;
    }
    LOGI("OpenIPC recording started: {} {}x{}", m_h265 ? "H.265" : "H.264", track.u.v.width, track.u.v.height);
    return true;
}

//===================================================================================
//===================================================================================
// Writes the held access unit as one sample; false when the muxer failed to write it.
bool OpenIpcMp4Recorder::writePendingLocked(uint32_t duration_90k)
{
    if (m_mux == nullptr || m_pending.empty())
    {
        return true;
    }
    const int kind = m_pending_keyframe ? MP4E_SAMPLE_RANDOM_ACCESS : MP4E_SAMPLE_DEFAULT;
    const int status = MP4E_put_sample(m_mux,
                                       m_track,
                                       m_pending.data(),
                                       static_cast<int>(m_pending.size()),
                                       static_cast<int>(duration_90k),
                                       kind);
    m_last_duration = duration_90k;
    m_pending.clear();
    if (status != MP4E_STATUS_OK)
    {
        LOGE("OpenIPC recording: writing a sample failed ({}), stopping: {}", status, m_path);
        return false;
    }
    m_samples++;
    m_duration_90k += duration_90k;
    return std::chrono::steady_clock::now() - m_synced < kSyncPeriod || syncLocked();
}

//===================================================================================
//===================================================================================
// Brings the file to the storage. False when data written before did not get there.
bool OpenIpcMp4Recorder::syncLocked()
{
    int result = 0;
    do
    {
        result = ::fdatasync(m_fd);
    } while (result != 0 && errno == EINTR);
    m_synced = std::chrono::steady_clock::now();
    // EINVAL: the file system has no sync, which says nothing about the data.
    if (result != 0 && errno != EINVAL)
    {
        LOGE("OpenIPC recording: syncing failed ({}): {}", std::strerror(errno), m_path);
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Flushes the last sample, finishes the file and closes the descriptor. False when a part
// of the file was not written.
bool OpenIpcMp4Recorder::closeLocked()
{
    bool complete = true;
    if (m_mux != nullptr)
    {
        complete = writePendingLocked(m_last_duration);
        closeMux(m_mux);
        m_mux = nullptr;
        complete = patchFileDurationLocked() && complete;
    }
    m_pending.clear();
    m_track = -1;
    if (m_fd >= 0)
    {
        complete = syncLocked() && complete;
        if (::close(m_fd) != 0)
        {
            LOGE("OpenIPC recording: closing failed ({}): {}", std::strerror(errno), m_path);
            complete = false;
        }
        m_fd = -1;
        LOGI("OpenIPC recording finished: {} ({} frames)", m_path, m_samples);
    }
    return complete;
}

//===================================================================================
//===================================================================================
// Reads the file header, writes the recorded duration into it and writes it back. Without it players do not know the
// length of the file.
bool OpenIpcMp4Recorder::patchFileDurationLocked()
{
    if (m_fd < 0 || m_duration_90k == 0)
    {
        return true;
    }
    // minimp4 writes ftyp + moov before the first fragment: the parameter sets, and well under 4 KB for one video track.
    std::vector<uint8_t> header(4096 + kMaxVpsBytes + 2 * kMaxParameterSetBytes);
    const ssize_t got = pread(m_fd, header.data(), header.size(), 0);
    if (got <= 0)
    {
        LOGW("OpenIPC recording: could not read the header of {} to write the duration", m_path);
        return false;
    }
    header.resize(static_cast<size_t>(got));
    if (!patchHeaderDuration(header.data(), header.size(), m_duration_90k) ||
        pwrite(m_fd, header.data(), header.size(), 0) != got)
    {
        LOGW("OpenIPC recording: could not write the duration into {}", m_path);
        return false;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Reads mvhd's duration and timescale.
int64_t OpenIpcMp4Recorder::headerDurationUs(const uint8_t* header, size_t size)
{
    size_t moov_size = 0;
    const long moov = findBox(header, 0, size, "moov", moov_size);
    if (moov < 0)
    {
        return 0;
    }
    size_t mvhd_size = 0;
    const long mvhd = findBox(header, static_cast<size_t>(moov) + 8, static_cast<size_t>(moov) + moov_size, "mvhd", mvhd_size);
    if (!fullBoxFits(header, mvhd, mvhd_size, kMvhdSizeV0, kMvhdSizeV1))
    {
        return 0;
    }
    const uint8_t version = header[mvhd + 8];
    const size_t fields = static_cast<size_t>(mvhd) + 12 + (version == 1 ? 16 : 8);
    const uint32_t timescale = readU32(header + fields);
    const uint64_t duration = version == 1
        ? (static_cast<uint64_t>(readU32(header + fields + 4)) << 32) | readU32(header + fields + 8)
        : readU32(header + fields + 4);
    // All ones: duration unknown.
    if (timescale == 0 || duration == 0 || (version == 0 && duration == 0xFFFFFFFFu) ||
        (version == 1 && duration == UINT64_MAX))
    {
        return 0;
    }
    // Whole seconds and the remainder separately: duration * 1000000 can overflow. A
    // duration beyond the int64 microsecond range is treated as unknown.
    const uint64_t seconds = duration / timescale;
    if (seconds > static_cast<uint64_t>(INT64_MAX) / 1000000 - 1)
    {
        return 0;
    }
    return static_cast<int64_t>(seconds * 1000000 + duration % timescale * 1000000 / timescale);
}

//===================================================================================
//===================================================================================
// Patches a copy of the header and copies it back only when every box fitted: a rejected
// header stays exactly as it was.
bool OpenIpcMp4Recorder::patchHeaderDuration(uint8_t* header, size_t size, uint64_t duration_90k)
{
    std::vector<uint8_t> patched(header, header + size);
    if (!patchDurationsInPlace(patched.data(), size, duration_90k))
    {
        return false;
    }
    std::memcpy(header, patched.data(), size);
    return true;
}

}
