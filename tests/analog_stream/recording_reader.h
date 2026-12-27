#pragma once

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "gs_analog_sample_file.h"

//===================================================================================
//===================================================================================
// Reads the samples of a recording block by block: a file of the ground station (gs_analog_sample_file.h) or of
// "analog_stream record", which has nothing but samples of 8 bytes.
class RecordingReader
{
public:
    static constexpr size_t kBlock = gs::analog::samplefile::kBlockSamples;

    explicit RecordingReader(const std::string& path) : m_file(path, std::ios::binary)
    {
        gs::analog::samplefile::FileHeader header = {};
        m_file.read(reinterpret_cast<char*>(&header), sizeof(header));
        m_packed = m_file && std::memcmp(header.magic, gs::analog::samplefile::kMagic, sizeof(header.magic)) == 0 && header.block_samples == kBlock;
        m_samples_per_second = m_packed ? header.samples_per_second : 0;
        rewind();
    }

    // What the file says about it, 0 for nothing.
    uint32_t samplesPerSecond() const { return m_samples_per_second; }
    // Whether the file says how the samples were received: header() is valid then.
    bool hasHeaders() const { return m_packed; }

    void rewind()
    {
        m_file.clear();
        m_file.seekg(m_packed ? static_cast<std::streamoff>(sizeof(gs::analog::samplefile::FileHeader)) : 0);
        m_any = false;
    }

    // The next block, false at the end.
    bool next()
    {
        m_samples.resize(kBlock);
        if (!m_packed)
        {
            m_file.read(reinterpret_cast<char*>(m_samples.data()), static_cast<std::streamsize>(kBlock * 8));
            return static_cast<bool>(m_file);
        }
        const gs::analog::samplefile::BlockHeader before = m_header;
        m_bytes.resize(gs::analog::samplefile::kPackedSize);
        m_file.read(reinterpret_cast<char*>(&m_header), sizeof(m_header));
        m_file.read(reinterpret_cast<char*>(m_bytes.data()), static_cast<std::streamsize>(m_bytes.size()));
        if (!m_file)
        {
            return false;
        }
        gs::analog::samplefile::unpack(m_bytes.data(), m_samples.data());
        m_new_run = m_any && m_header.run != before.run;
        m_lost = m_any && !m_new_run ? m_header.sequence - before.sequence - 1 : 0;
        m_any = true;
        return true;
    }

    const uint64_t* samples() const { return m_samples.data(); }
    const gs::analog::samplefile::BlockHeader& header() const { return m_header; }
    // Blocks missing before this one.
    uint32_t lost() const { return m_lost; }
    // The stream was started again before this block: another signal.
    bool isNewRun() const { return m_new_run; }

private:
    std::ifstream m_file;
    bool m_packed = false;
    uint32_t m_samples_per_second = 0;
    bool m_any = false;
    bool m_new_run = false;
    uint32_t m_lost = 0;
    gs::analog::samplefile::BlockHeader m_header = {};
    std::vector<uint8_t> m_bytes;
    std::vector<uint64_t> m_samples;
};
