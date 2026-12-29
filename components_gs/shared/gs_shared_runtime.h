#pragma once

#include <cstdint>

#include "gs_runtime_config.h"
#include "gs_runtime_event_flow.h"
#include "gs_runtime_event_pipeline.h"
#include "gs_runtime_protocol.h"
#include "gs_runtime_video_flow.h"
#include "gs_shared_state.h"
#include "settings_storage.h"

// A recording ends when the storage has less than this left, so that settings and logs can still be written.
constexpr uint64_t kGSMinFreeSpaceBytes = 20ull * 1024 * 1024;
// And it does not start with less than this, or it would end at once.
constexpr uint64_t kGSMinFreeSpaceToStartBytes = 50ull * 1024 * 1024;

extern SettingsStorage s_settingsStorage;
extern Ground2Air_Config_Packet s_ground2air_config_packet;
