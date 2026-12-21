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
class OpenIpcMp4Recorder
{
public:
    ~OpenIpcMp4Recorder();

    // Takes ownership of fd (closed by stop()).
    bool start(int fd, const std::string& path);
    void stop();
    bool isRecording() const;
    uint64_t samplesWritten() const;

    void writeAccessUnit(const AccessUnit& unit, const AccessUnitAssembler& assembler, int width, int height);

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
    bool openMuxLocked(const AccessUnit& unit, const AccessUnitAssembler& assembler, int width, int height);
    bool writePendingLocked(uint32_t duration_90k);
    void closeLocked();
    void patchFileDurationLocked();

    mutable std::mutex m_mutex;
    int m_fd = -1;
    std::string m_path;
    MP4E_mux_tag* m_mux = nullptr;
    int m_track = -1;
    bool m_h265 = false;
    std::vector<uint8_t> m_pending;
    bool m_pending_keyframe = false;
    std::chrono::steady_clock::time_point m_pending_tp;
    uint32_t m_pending_rtp_timestamp = 0;
    bool m_pending_has_rtp_timestamp = false;
    uint32_t m_last_duration = 90000 / 30;
    uint64_t m_samples = 0;
    uint64_t m_duration_90k = 0;
};

}
