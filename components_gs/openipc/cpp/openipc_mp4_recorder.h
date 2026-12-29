#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "openipc_access_unit.h"

struct MP4E_mux_tag;

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Writes the received H.264/H.265 stream into a fragmented MP4 without re-encoding.
// Every access unit becomes one sample (length-prefixed NAL units, parameter sets and
// AUDs removed), so a multi-slice picture stays one sample; minimp4's own NAL helper
// would write one fragment per slice. Fragmented MP4 keeps everything written so far
// playable if the process is killed. Recording starts at the next keyframe. Samples
// are timed by the camera's RTP timestamps.
// A file describes one set of stream parameters, and with them one picture size: when
// the camera changes them (a new resolution), the file is finished and the pictures from
// the next keyframe on wait in memory until continueInto() brings the next file.
// It does not lock the storage out of its callers: StreamRecorder calls it on a thread of its own.
class OpenIpcMp4Recorder
{
public:
    // The stream parameters a file is written with (NAL units with start codes).
    struct ParameterSets
    {
        std::vector<uint8_t> vps;
        std::vector<uint8_t> sps;
        std::vector<uint8_t> pps;

        static ParameterSets of(const AccessUnitAssembler& assembler)
        {
            return {assembler.vps(), assembler.sps(), assembler.pps()};
        }
        bool complete(bool h265) const
        {
            return !sps.empty() && !pps.empty() && (!h265 || !vps.empty());
        }
        bool operator==(const ParameterSets& other) const
        {
            return vps == other.vps && sps == other.sps && pps == other.pps;
        }
    };

    ~OpenIpcMp4Recorder();

    // Takes ownership of fd (closed by stop()).
    bool start(int fd, const std::string& path);
    // False when the end of the file could not be written.
    bool stop();
    // Also true while the recording waits for its next file.
    bool isRecording() const;
    // Samples written to the current/last file.
    uint64_t samplesWritten() const;

    // The stream parameters changed: the finished file is closed, and the recording goes
    // on when continueInto() is called. The recorder does not open files itself: on
    // Android that is a MediaStore call, too slow for the thread that decodes the video.
    bool needsNextFile() const;
    // Takes ownership of fd, also when it returns false (no next file is needed).
    bool continueInto(int fd, const std::string& path);

    // "arrival" is when the unit was received; it times streams without RTP timestamps.
    void writeAccessUnit(const AccessUnit& unit,
                         const ParameterSets& parameters,
                         int width,
                         int height,
                         std::chrono::steady_clock::time_point arrival = std::chrono::steady_clock::now());
    void writeAccessUnit(const AccessUnit& unit, const AccessUnitAssembler& assembler, int width, int height)
    {
        writeAccessUnit(unit, ParameterSets::of(assembler), width, height);
    }

    // Converts an Annex-B access unit to MP4 sample data; drops parameter sets and AUDs.
    static std::vector<uint8_t> annexBToLengthPrefixed(const uint8_t* data, size_t size, bool h265);

    // Writes the total duration into the mvhd, tkhd and mdhd boxes of a file header
    // (ftyp + moov at the start of the buffer). minimp4's fragmented mode leaves them 0,
    // so players could not show the length. Returns false if no moov/mvhd was found.
    static bool patchHeaderDuration(uint8_t* header, size_t size, uint64_t duration_90k);

    // Reads the movie duration (microseconds) from a file header; 0 if unknown. Android 7's
    // extractor reports no duration for fragmented MP4 even when mvhd carries one.
    static int64_t headerDurationUs(const uint8_t* header, size_t size);

private:
    void armLocked(int fd, const std::string& path);
    void writeUnitLocked(const AccessUnit& unit, std::chrono::steady_clock::time_point arrival);
    void holdUnitLocked(const AccessUnit& unit, const ParameterSets& parameters, std::chrono::steady_clock::time_point arrival);
    void loseHeldLocked(const char* reason);
    void dropHeldLocked();
    bool openMuxLocked(bool h265, int width, int height);
    bool writePendingLocked(uint32_t duration_90k);
    bool closeLocked();
    bool patchFileDurationLocked();
    bool syncLocked();

    mutable std::mutex m_mutex;
    int m_fd = -1;
    std::string m_path;
    MP4E_mux_tag* m_mux = nullptr;
    int m_track = -1;
    // Codec of the recording, known from its first picture on and the same in all its files.
    bool m_codec_known = false;
    bool m_h265 = false;
    // Parameters of the open file, or of the held pictures.
    ParameterSets m_parameters;

    struct HeldUnit
    {
        AccessUnit unit;
        std::chrono::steady_clock::time_point arrival;
    };
    // Pictures for the next file, the first one a keyframe.
    bool m_needs_next_file = false;
    std::vector<HeldUnit> m_held;
    size_t m_held_bytes = 0;

    std::vector<uint8_t> m_pending;
    bool m_pending_keyframe = false;
    std::chrono::steady_clock::time_point m_pending_tp;
    uint32_t m_pending_rtp_timestamp = 0;
    bool m_pending_has_rtp_timestamp = false;
    uint32_t m_last_duration = 90000 / 30;
    // When the file was last brought to the storage.
    std::chrono::steady_clock::time_point m_synced = {};
    uint64_t m_samples = 0;
    uint64_t m_duration_90k = 0;
};

}
