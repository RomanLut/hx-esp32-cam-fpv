#pragma once

#include <chrono>
#include <string>

#include "gs_recordings_storage.h"

//===================================================================================
//===================================================================================
// Implements Linux-specific filesystem access for shared recording logic.
class LinuxRecordingsStorage final : public RecordingsStorage
{
public:
    ~LinuxRecordingsStorage() override;

protected:
    bool queryGroundStorageStatus(GroundStorageStatus& status) const override;
    std::string recordingDirectory() const override;
    bool openRecordingFile(const std::string& path) override;
    bool writeRecordingData(const void* data, size_t size) override;
    bool seekRecordingFile(long offset, int origin) override;
    bool truncateRecordingFile(uint64_t size) override;
    bool flushRecordingFile(bool now) override;
    bool closeRecordingFile(bool keep) override;

private:
    bool syncRecordingFile();

    int m_record_fd = -1;
    std::string m_record_path;
    std::chrono::steady_clock::time_point m_synced = {};
};

//===================================================================================
//===================================================================================
// Returns the shared Linux recordings storage instance for explicit binding.
RecordingsStorage& getLinuxRecordingsStorage();
