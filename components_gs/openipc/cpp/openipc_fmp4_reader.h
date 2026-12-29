#pragma once

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// Reader of fragmented MP4 video files (the recorder's format: ftyp, moov,
// then moof+mdat fragments). Returns every sample of the first video track as Annex-B
// (start codes instead of NAL length prefixes) with its presentation time.
//
// Android 7's MPEG4Extractor needs ~70 ms per sample for files with one fragment per
// frame on the FUSE sdcard (many small reads per moof); this reader reads the file in
// large blocks. Non-fragmented files report isFragmented() false; the caller then
// reads them with AMediaExtractor, which is fast for them.
class FragmentedMp4Reader
{
public:
    // Reads size bytes at offset into buffer; returns the bytes read, 0 at the end and
    // a negative value on error.
    using ReadFn = std::function<long(uint64_t offset, uint8_t* buffer, size_t size)>;

    //===================================================================================
    //===================================================================================
    // One video sample as the decoder takes it.
    struct Sample
    {
        std::vector<uint8_t> data;   // Annex-B
        int64_t pts_us = 0;
        bool keyframe = false;
    };

    FragmentedMp4Reader(ReadFn read, uint64_t file_size);

    // Parses the movie header; false if the file has no usable video track.
    bool open();
    bool isFragmented() const;
    uint32_t timescale() const;
    bool isH265() const;
    // VPS, SPS and PPS from the header, Annex-B. The recorder's samples do not have them.
    const std::vector<uint8_t>& parameterSets() const;

    // Next sample of the video track; false at the end of the file or on a damaged
    // fragment (a recording cut off by a crash ends at its last complete fragment).
    bool next(Sample& sample);

    // Position the next read at the preceding keyframe. Clamp the requested time to the
    // available samples, even if a recording was cut short before its duration was saved.
    bool seek(int64_t& target_us);
    uint32_t framesRead() const { return m_frames; }
    // For a file whose movie header has no duration. Does not move the playback cursor.
    int64_t scanDurationUs(const std::atomic<bool>& stop) const;

private:
    //===================================================================================
    //===================================================================================
    // Position, size, duration and sync flag of a sample in the current fragment.
    struct FragmentSample
    {
        uint64_t offset = 0;
        uint32_t size = 0;
        uint32_t duration = 0;
        bool keyframe = false;
    };

    //===================================================================================
    //===================================================================================
    // Everything needed to resume parsing at a random access picture, including files without tfdt.
    struct Keyframe
    {
        int64_t pts_us;
        uint64_t moof;
        size_t index;
        uint64_t decode_time;
        uint32_t frame;
    };

    bool readAt(uint64_t offset, uint8_t* out, size_t size);
    bool readBoxHeader(uint64_t offset, uint64_t end, uint64_t& box_size, uint32_t& type, uint32_t& header_size);
    bool parseMoov(uint64_t begin, uint64_t end);
    bool parseTrak(uint64_t begin, uint64_t end);
    bool parseStsd(uint64_t begin, uint64_t end);
    bool parseParameterSets(const std::vector<uint8_t>& config);
    bool loadNextFragment();
    bool parseTraf(uint64_t moof_offset, uint64_t begin, uint64_t end);
    bool toAnnexB(const uint8_t* data, size_t size, std::vector<uint8_t>& out) const;

    ReadFn m_read;
    uint64_t m_file_size = 0;

    // Block cache for the sequential reads.
    std::vector<uint8_t> m_block;
    uint64_t m_block_offset = 0;
    size_t m_block_size = 0;

    uint32_t m_track_id = 0;
    uint32_t m_timescale = 0;
    uint32_t m_nal_length_size = 4;
    bool m_h265 = false;
    std::vector<uint8_t> m_parameter_sets;
    uint32_t m_trex_duration = 0;
    uint32_t m_trex_size = 0;
    uint32_t m_trex_flags = 0;
    bool m_fragmented = false;
    uint64_t m_next_box = 0;           // where the search for the next moof continues
    uint64_t m_decode_time = 0;        // in m_timescale units
    std::vector<FragmentSample> m_samples;
    size_t m_sample_index = 0;
    uint64_t m_moof = 0;
    uint32_t m_frames = 0;
    int64_t m_last_indexed_us = -1;
    std::vector<Keyframe> m_keyframes;
};

}
