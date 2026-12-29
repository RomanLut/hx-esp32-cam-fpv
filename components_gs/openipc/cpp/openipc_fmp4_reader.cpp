#include "openipc_fmp4_reader.h"

#include <algorithm>
#include <cstring>

namespace gs::openipc
{

namespace
{

// Bytes read per block; one fragment of 1080p video is ~30-70 KB.
constexpr size_t kBlockSize = 1024 * 1024;

// ISO BMFF sample_is_non_sync_sample flag.
constexpr uint32_t kSampleNonSync = 0x10000;

// Limits against malformed files: samples per track fragment (the recorder writes one),
// trun box body (16 bytes per sample at most) and one sample (a 1080p keyframe is well
// below 1 MB).
constexpr uint32_t kMaxFragmentSamples = 65536;
constexpr uint64_t kMaxTrunBytes = 20 + 16ull * kMaxFragmentSamples;
constexpr uint32_t kMaxSampleBytes = 16 * 1024 * 1024;
constexpr uint64_t kMaxConfigBytes = 64 * 1024;

//===================================================================================
//===================================================================================
// True when [offset, offset + size) lies inside [0, limit), without overflow.
bool rangeFits(uint64_t offset, uint64_t size, uint64_t limit)
{
    return offset <= limit && size <= limit - offset;
}

//===================================================================================
//===================================================================================
// Box type as a 32-bit big-endian four-character code.
constexpr uint32_t fourcc(const char (&code)[5])
{
    return (static_cast<uint32_t>(static_cast<uint8_t>(code[0])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(code[1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(code[2])) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(code[3]));
}

//===================================================================================
//===================================================================================
// Big-endian 32-bit read.
uint32_t be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

//===================================================================================
//===================================================================================
// Big-endian 64-bit read.
uint64_t be64(const uint8_t* p)
{
    return (static_cast<uint64_t>(be32(p)) << 32) | be32(p + 4);
}

}

//===================================================================================
//===================================================================================
// Stores the read function; open() parses the header.
FragmentedMp4Reader::FragmentedMp4Reader(ReadFn read, uint64_t file_size)
    : m_read(std::move(read)),
      m_file_size(file_size)
{
}

//===================================================================================
//===================================================================================
// Scans the top-level boxes up to the first fragment and parses the movie header.
bool FragmentedMp4Reader::open()
{
    uint64_t offset = 0;
    bool have_moov = false;
    while (offset < m_file_size)
    {
        uint64_t box_size = 0;
        uint32_t type = 0;
        uint32_t header_size = 0;
        if (!readBoxHeader(offset, m_file_size, box_size, type, header_size))
        {
            break;
        }
        if (type == fourcc("moov"))
        {
            have_moov = parseMoov(offset + header_size, offset + box_size);
        }
        else if (type == fourcc("moof"))
        {
            m_fragmented = true;
            m_next_box = offset;
            break;
        }
        offset += box_size;
    }
    return have_moov && m_track_id != 0 && m_timescale != 0;
}

//===================================================================================
//===================================================================================
// Reports whether the samples are stored in moof fragments.
bool FragmentedMp4Reader::isFragmented() const
{
    return m_fragmented;
}

//===================================================================================
//===================================================================================
// Media timescale of the video track (ticks per second).
uint32_t FragmentedMp4Reader::timescale() const
{
    return m_timescale;
}

//===================================================================================
//===================================================================================
// Codec of the video track: H.265 or H.264.
bool FragmentedMp4Reader::isH265() const
{
    return m_h265;
}

//===================================================================================
//===================================================================================
// What a decoder needs before the first sample.
const std::vector<uint8_t>& FragmentedMp4Reader::parameterSets() const
{
    return m_parameter_sets;
}

//===================================================================================
//===================================================================================
// Recover the timeline from complete fragment entries when the recorder never patched
// the header. Skip sample conversion and let the user interrupt a long scan.
int64_t FragmentedMp4Reader::scanDurationUs(const std::atomic<bool>& stop) const
{
    FragmentedMp4Reader scan(m_read, m_file_size);
    if (!scan.open() || !scan.isFragmented())
    {
        return 0;
    }
    uint64_t start = 0;
    uint64_t end = 0;
    while (!stop.load() && scan.loadNextFragment())
    {
        if (end == 0)
        {
            start = scan.m_decode_time;
        }
        for (const FragmentSample& entry : scan.m_samples)
        {
            if (!rangeFits(entry.offset, entry.size, m_file_size) || entry.size > kMaxSampleBytes)
            {
                return end > start ? static_cast<int64_t>((end - start) * 1000000 / scan.m_timescale) : 0;
            }
            scan.m_decode_time += entry.duration;
            end = scan.m_decode_time;
        }
    }
    return end > start ? static_cast<int64_t>((end - start) * 1000000 / scan.m_timescale) : 0;
}

//===================================================================================
//===================================================================================
// Returns the next video sample in Annex-B form.
bool FragmentedMp4Reader::next(Sample& sample)
{
    if (!m_fragmented)
    {
        return false;
    }
    while (m_sample_index >= m_samples.size())
    {
        if (!loadNextFragment())
        {
            return false;
        }
    }
    const FragmentSample& entry = m_samples[m_sample_index++];
    if (!rangeFits(entry.offset, entry.size, m_file_size) || entry.size > kMaxSampleBytes)
    {
        return false;
    }
    std::vector<uint8_t> raw(entry.size);
    if (entry.size > 0 && !readAt(entry.offset, raw.data(), raw.size()))
    {
        return false;
    }
    sample.data.clear();
    if (!toAnnexB(raw.data(), raw.size(), sample.data))
    {
        return false;
    }
    sample.pts_us = static_cast<int64_t>(m_decode_time * 1000000 / m_timescale);
    sample.keyframe = entry.keyframe;
    if (sample.pts_us > m_last_indexed_us)
    {
        if (sample.keyframe)
        {
            m_keyframes.push_back({sample.pts_us, m_moof, m_sample_index - 1, m_decode_time, m_frames});
        }
        m_last_indexed_us = sample.pts_us;
    }
    ++m_frames;
    m_decode_time += entry.duration;
    return true;
}

//===================================================================================
//===================================================================================
// Extend the index only as far as the requested time. Previously visited regions need
// one binary search and a single fragment read, regardless of the recording length.
bool FragmentedMp4Reader::seek(int64_t& target_us)
{
    Sample skipped;
    while (m_last_indexed_us < target_us && next(skipped))
    {
    }
    if (m_keyframes.empty())
    {
        return false;
    }
    target_us = std::clamp(target_us, m_keyframes.front().pts_us, m_last_indexed_us);
    const auto after = std::upper_bound(m_keyframes.begin(), m_keyframes.end(), target_us,
                                        [](int64_t time, const Keyframe& key) { return time < key.pts_us; });
    const Keyframe& key = *(after - 1);
    m_next_box = key.moof;
    if (!loadNextFragment() || key.index >= m_samples.size())
    {
        return false;
    }
    m_sample_index = key.index;
    m_decode_time = key.decode_time;
    m_frames = key.frame;
    return true;
}

//===================================================================================
//===================================================================================
// Reads through the block cache; large or out-of-block ranges refill it.
bool FragmentedMp4Reader::readAt(uint64_t offset, uint8_t* out, size_t size)
{
    if (!rangeFits(offset, size, m_file_size))
    {
        return false;
    }
    if (offset >= m_block_offset && rangeFits(offset - m_block_offset, size, m_block_size))
    {
        std::memcpy(out, m_block.data() + (offset - m_block_offset), size);
        return true;
    }
    if (size > kBlockSize)
    {
        return m_read(offset, out, size) == static_cast<long>(size);
    }
    m_block.resize(kBlockSize);
    const size_t want = static_cast<size_t>(std::min<uint64_t>(kBlockSize, m_file_size - offset));
    const long got = m_read(offset, m_block.data(), want);
    if (got < static_cast<long>(size))
    {
        m_block_size = 0;
        return false;
    }
    m_block_offset = offset;
    m_block_size = static_cast<size_t>(got);
    std::memcpy(out, m_block.data(), size);
    return true;
}

//===================================================================================
//===================================================================================
// Reads a box header (32- or 64-bit size) and checks that the box fits in [offset, end).
bool FragmentedMp4Reader::readBoxHeader(uint64_t offset,
                                        uint64_t end,
                                        uint64_t& box_size,
                                        uint32_t& type,
                                        uint32_t& header_size)
{
    uint8_t header[16];
    if (!rangeFits(offset, 8, end) || !readAt(offset, header, 8))
    {
        return false;
    }
    box_size = be32(header);
    type = be32(header + 4);
    header_size = 8;
    if (box_size == 1)
    {
        if (!rangeFits(offset, 16, end) || !readAt(offset + 8, header + 8, 8))
        {
            return false;
        }
        box_size = be64(header + 8);
        header_size = 16;
    }
    else if (box_size == 0)
    {
        box_size = end - offset;
    }
    // box_size >= header_size >= 8 also guarantees forward progress of box walks.
    return box_size >= header_size && rangeFits(offset, box_size, end);
}

//===================================================================================
//===================================================================================
// Finds the video track and the fragment defaults (trex) in moov.
bool FragmentedMp4Reader::parseMoov(uint64_t begin, uint64_t end)
{
    //===================================================================================
    //===================================================================================
    // Fragment defaults of one track (trex box).
    struct Trex
    {
        uint32_t track_id;
        uint32_t duration;
        uint32_t size;
        uint32_t flags;
    };
    std::vector<Trex> trex;
    uint64_t offset = begin;
    while (offset < end)
    {
        uint64_t box_size = 0;
        uint32_t type = 0;
        uint32_t header_size = 0;
        if (!readBoxHeader(offset, end, box_size, type, header_size))
        {
            return false;
        }
        if (type == fourcc("trak") && m_track_id == 0)
        {
            parseTrak(offset + header_size, offset + box_size);
        }
        else if (type == fourcc("mvex"))
        {
            uint64_t child = offset + header_size;
            while (child < offset + box_size)
            {
                uint64_t child_size = 0;
                uint32_t child_type = 0;
                uint32_t child_header = 0;
                if (!readBoxHeader(child, offset + box_size, child_size, child_type, child_header))
                {
                    break;
                }
                uint8_t body[24];
                if (child_type == fourcc("trex") && child_size >= child_header + 24 &&
                    readAt(child + child_header, body, sizeof(body)))
                {
                    // version/flags, track_ID, default description index, duration, size, flags
                    trex.push_back({be32(body + 4), be32(body + 12), be32(body + 16), be32(body + 20)});
                }
                child += child_size;
            }
        }
        offset += box_size;
    }
    for (const Trex& entry : trex)
    {
        if (entry.track_id == m_track_id)
        {
            m_trex_duration = entry.duration;
            m_trex_size = entry.size;
            m_trex_flags = entry.flags;
        }
    }
    return true;
}

//===================================================================================
//===================================================================================
// Accepts a 'vide' track: its id (tkhd), timescale (mdhd) and NAL length size (stsd).
bool FragmentedMp4Reader::parseTrak(uint64_t begin, uint64_t end)
{
    uint32_t track_id = 0;
    uint32_t timescale = 0;
    bool video = false;
    bool sample_entry_ok = false;
    // Depth-first walk over trak > mdia > minf > stbl.
    std::vector<std::pair<uint64_t, uint64_t>> ranges = {{begin, end}};
    while (!ranges.empty())
    {
        const auto [range_begin, range_end] = ranges.back();
        ranges.pop_back();
        uint64_t offset = range_begin;
        while (offset < range_end)
        {
            uint64_t box_size = 0;
            uint32_t type = 0;
            uint32_t header_size = 0;
            if (!readBoxHeader(offset, range_end, box_size, type, header_size))
            {
                return false;
            }
            const uint64_t body = offset + header_size;
            const size_t body_size = static_cast<size_t>(std::min<uint64_t>(box_size - header_size, 32));
            uint8_t data[32] = {};
            if (type == fourcc("mdia") || type == fourcc("minf") || type == fourcc("stbl"))
            {
                ranges.push_back({body, offset + box_size});
            }
            else if ((type == fourcc("tkhd") || type == fourcc("mdhd")) && body_size >= 24 &&
                     readAt(body, data, body_size))
            {
                // Version 1 has 64-bit creation/modification times before the field.
                const bool v1 = data[0] == 1;
                if (v1 && body_size < 24 + 4)
                {
                    return false;
                }
                const uint32_t value = v1 ? be32(data + 20) : be32(data + 12);
                (type == fourcc("tkhd") ? track_id : timescale) = value;
            }
            else if (type == fourcc("hdlr") && box_size >= header_size + 12 && readAt(body, data, 12))
            {
                video = be32(data + 8) == fourcc("vide");
            }
            else if (type == fourcc("stsd"))
            {
                sample_entry_ok = parseStsd(body, offset + box_size);
            }
            offset += box_size;
        }
    }
    if (!video || !sample_entry_ok || track_id == 0 || timescale == 0)
    {
        return false;
    }
    m_track_id = track_id;
    m_timescale = timescale;
    return true;
}

//===================================================================================
//===================================================================================
// Reads the NAL length size and the parameter sets from the avcC/hvcC box of the first sample entry.
bool FragmentedMp4Reader::parseStsd(uint64_t begin, uint64_t end)
{
    // stsd: version/flags, entry count, then the first sample entry.
    const uint64_t entry = begin + 8;
    uint64_t entry_size = 0;
    uint32_t entry_type = 0;
    uint32_t entry_header = 0;
    if (!readBoxHeader(entry, end, entry_size, entry_type, entry_header))
    {
        return false;
    }
    const bool avc = entry_type == fourcc("avc1") || entry_type == fourcc("avc3");
    const bool hevc = entry_type == fourcc("hvc1") || entry_type == fourcc("hev1");
    if (!avc && !hevc)
    {
        return false;
    }
    // VisualSampleEntry has 78 bytes of fixed fields before its child boxes.
    uint64_t offset = entry + entry_header + 78;
    const uint64_t entry_end = entry + entry_size;
    while (offset < entry_end)
    {
        uint64_t box_size = 0;
        uint32_t type = 0;
        uint32_t header_size = 0;
        if (!readBoxHeader(offset, entry_end, box_size, type, header_size))
        {
            return false;
        }
        if ((avc && type == fourcc("avcC")) || (hevc && type == fourcc("hvcC")))
        {
            const uint64_t config_size = box_size - header_size;
            if (config_size < (hevc ? 23u : 5u) || config_size > kMaxConfigBytes)
            {
                return false;
            }
            std::vector<uint8_t> config(static_cast<size_t>(config_size));
            if (!readAt(offset + header_size, config.data(), config.size()))
            {
                return false;
            }
            m_h265 = hevc;
            m_nal_length_size = (config[hevc ? 21 : 4] & 3u) + 1;
            if (!parseParameterSets(config))
            {
                // Damaged. The samples of other recorders have their own, so this is no error.
                m_parameter_sets.clear();
            }
            return true;
        }
        offset += box_size;
    }
    return false;
}

//===================================================================================
//===================================================================================
// Collects the parameter sets of an avcC or hvcC box; false if it ends too early.
bool FragmentedMp4Reader::parseParameterSets(const std::vector<uint8_t>& config)
{
    size_t at = m_h265 ? 22 : 5;
    // Count of units, then each with a length of 16 bits.
    const auto take = [this, &config, &at](uint32_t count)
    {
        for (; count > 0; count--)
        {
            if (config.size() - at < 2)
            {
                return false;
            }
            const size_t size = static_cast<size_t>(config[at]) << 8 | config[at + 1];
            at += 2;
            if (config.size() - at < size)
            {
                return false;
            }
            const uint8_t start_code[4] = {0, 0, 0, 1};
            m_parameter_sets.insert(m_parameter_sets.end(), start_code, start_code + 4);
            m_parameter_sets.insert(m_parameter_sets.end(), config.begin() + static_cast<long>(at), config.begin() + static_cast<long>(at + size));
            at += size;
        }
        return true;
    };
    if (m_h265)
    {
        for (uint32_t arrays = config[at++]; arrays > 0; arrays--)
        {
            if (config.size() - at < 3)
            {
                return false;
            }
            const uint32_t count = static_cast<uint32_t>(config[at + 1]) << 8 | config[at + 2];
            at += 3;
            if (!take(count))
            {
                return false;
            }
        }
        return true;
    }
    for (const uint32_t mask : {0x1fu, 0xffu})
    {
        if (at >= config.size() || !take(config[at++] & mask))
        {
            return false;
        }
    }
    return true;
}

//===================================================================================
//===================================================================================
// Finds the next moof with samples of the video track and lists them.
bool FragmentedMp4Reader::loadNextFragment()
{
    m_samples.clear();
    m_sample_index = 0;
    while (m_next_box < m_file_size)
    {
        uint64_t box_size = 0;
        uint32_t type = 0;
        uint32_t header_size = 0;
        if (!readBoxHeader(m_next_box, m_file_size, box_size, type, header_size))
        {
            // A truncated box: the recording was cut off here.
            m_next_box = m_file_size;
            return false;
        }
        const uint64_t box = m_next_box;
        m_next_box += box_size;
        if (type != fourcc("moof"))
        {
            continue;
        }
        uint64_t offset = box + header_size;
        while (offset < box + box_size)
        {
            uint64_t child_size = 0;
            uint32_t child_type = 0;
            uint32_t child_header = 0;
            if (!readBoxHeader(offset, box + box_size, child_size, child_type, child_header))
            {
                return false;
            }
            if (child_type == fourcc("traf") && !parseTraf(box, offset + child_header, offset + child_size))
            {
                return false;
            }
            offset += child_size;
        }
        if (!m_samples.empty())
        {
            m_moof = box;
            return true;
        }
    }
    return false;
}

//===================================================================================
//===================================================================================
// Lists the samples of one track fragment (tfhd, optional tfdt, truns).
bool FragmentedMp4Reader::parseTraf(uint64_t moof_offset, uint64_t begin, uint64_t end)
{
    uint32_t default_duration = m_trex_duration;
    uint32_t default_size = m_trex_size;
    uint32_t default_flags = m_trex_flags;
    uint64_t base_offset = moof_offset;
    bool our_track = false;
    uint64_t data_cursor = 0;
    bool have_cursor = false;

    uint64_t offset = begin;
    while (offset < end)
    {
        uint64_t box_size = 0;
        uint32_t type = 0;
        uint32_t header_size = 0;
        if (!readBoxHeader(offset, end, box_size, type, header_size))
        {
            return false;
        }
        const uint64_t body = offset + header_size;
        const uint64_t body_size = box_size - header_size;
        if (type == fourcc("tfhd"))
        {
            std::vector<uint8_t> data(static_cast<size_t>(std::min<uint64_t>(body_size, 40)));
            if (data.size() < 8 || !readAt(body, data.data(), data.size()))
            {
                return false;
            }
            const uint32_t flags = be32(data.data()) & 0xFFFFFFu;
            our_track = be32(data.data() + 4) == m_track_id;
            size_t p = 8;
            auto field32 = [&](uint32_t& value)
            {
                if (p + 4 > data.size())
                {
                    return false;
                }
                value = be32(data.data() + p);
                p += 4;
                return true;
            };
            if ((flags & 0x1u) != 0)
            {
                if (p + 8 > data.size())
                {
                    return false;
                }
                base_offset = be64(data.data() + p);
                p += 8;
                // A base outside the file is invalid (and could wrap with a data offset).
                if (base_offset > m_file_size)
                {
                    return false;
                }
            }
            uint32_t unused = 0;
            if (((flags & 0x2u) != 0 && !field32(unused)) ||
                ((flags & 0x8u) != 0 && !field32(default_duration)) ||
                ((flags & 0x10u) != 0 && !field32(default_size)) ||
                ((flags & 0x20u) != 0 && !field32(default_flags)))
            {
                return false;
            }
        }
        else if (type == fourcc("tfdt") && our_track)
        {
            uint8_t data[12];
            if (body_size < 8 || !readAt(body, data, body_size >= 12 ? 12 : 8))
            {
                return false;
            }
            m_decode_time = data[0] == 1 && body_size >= 12 ? be64(data + 4) : be32(data + 4);
        }
        else if (type == fourcc("trun") && our_track)
        {
            if (body_size < 8 || body_size > kMaxTrunBytes)
            {
                return false;
            }
            std::vector<uint8_t> data(static_cast<size_t>(body_size));
            if (!readAt(body, data.data(), data.size()))
            {
                return false;
            }
            const uint32_t flags = be32(data.data()) & 0xFFFFFFu;
            const uint32_t count = be32(data.data() + 4);
            if (count > kMaxFragmentSamples - std::min<size_t>(m_samples.size(), kMaxFragmentSamples))
            {
                return false;
            }
            size_t p = 8;
            int32_t data_offset = 0;
            uint32_t first_flags = 0;
            const bool has_first_flags = (flags & 0x4u) != 0;
            if ((flags & 0x1u) != 0)
            {
                if (p + 4 > data.size())
                {
                    return false;
                }
                data_offset = static_cast<int32_t>(be32(data.data() + p));
                p += 4;
            }
            if (has_first_flags)
            {
                if (p + 4 > data.size())
                {
                    return false;
                }
                first_flags = be32(data.data() + p);
                p += 4;
            }
            // Without a data offset the samples follow the previous run's data. The data
            // offset is signed; one pointing before the start or past the end of the file
            // is invalid (base_offset is within the file, so the sum cannot wrap).
            if (data_offset < 0 && static_cast<uint64_t>(-static_cast<int64_t>(data_offset)) > base_offset)
            {
                return false;
            }
            if (data_offset > 0 && static_cast<uint64_t>(data_offset) > m_file_size - base_offset)
            {
                return false;
            }
            uint64_t cursor = (flags & 0x1u) != 0 ? base_offset + static_cast<int64_t>(data_offset)
                                                  : (have_cursor ? data_cursor : base_offset);
            const size_t entry_size = (((flags & 0x100u) != 0) + ((flags & 0x200u) != 0) +
                                       ((flags & 0x400u) != 0) + ((flags & 0x800u) != 0)) * 4u;
            if (count > (data.size() - p) / std::max<size_t>(entry_size, 1) && entry_size > 0)
            {
                return false;
            }
            for (uint32_t i = 0; i < count; i++)
            {
                FragmentSample sample;
                sample.duration = default_duration;
                sample.size = default_size;
                uint32_t sample_flags = (i == 0 && has_first_flags) ? first_flags : default_flags;
                if ((flags & 0x100u) != 0)
                {
                    sample.duration = be32(data.data() + p);
                    p += 4;
                }
                if ((flags & 0x200u) != 0)
                {
                    sample.size = be32(data.data() + p);
                    p += 4;
                }
                if ((flags & 0x400u) != 0)
                {
                    sample_flags = be32(data.data() + p);
                    p += 4;
                }
                if ((flags & 0x800u) != 0)
                {
                    p += 4;
                }
                sample.offset = cursor;
                sample.keyframe = (sample_flags & kSampleNonSync) == 0;
                if (!rangeFits(cursor, sample.size, m_file_size))
                {
                    // Data past the end of the file (cut off by a crash): stop here.
                    break;
                }
                cursor += sample.size;
                m_samples.push_back(sample);
            }
            data_cursor = cursor;
            have_cursor = true;
        }
        offset += box_size;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Replaces the NAL length prefixes of a sample with Annex-B start codes.
bool FragmentedMp4Reader::toAnnexB(const uint8_t* data, size_t size, std::vector<uint8_t>& out) const
{
    static const uint8_t kStartCode[4] = {0, 0, 0, 1};
    size_t p = 0;
    while (p < size)
    {
        if (p + m_nal_length_size > size)
        {
            return false;
        }
        uint32_t length = 0;
        for (uint32_t i = 0; i < m_nal_length_size; i++)
        {
            length = (length << 8) | data[p + i];
        }
        p += m_nal_length_size;
        if (length > size - p)
        {
            return false;
        }
        out.insert(out.end(), kStartCode, kStartCode + 4);
        out.insert(out.end(), data + p, data + p + length);
        p += length;
    }
    return true;
}

}
