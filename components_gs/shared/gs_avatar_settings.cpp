#include "gs_avatar_settings.h"

#include <mutex>
#include <utility>

namespace gs::avatar
{

namespace
{

std::mutex s_mutex;
Settings s_settings;
bool s_pairing = false;
bool s_paired = false;

} // namespace

//===================================================================================
//===================================================================================
Settings settings()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return s_settings;
}

//===================================================================================
//===================================================================================
void setSettings(const Settings& settings)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_settings = settings;
}

//===================================================================================
//===================================================================================
// The IDs so far stay until others are read.
void startPairing()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_pairing = true;
}

//===================================================================================
//===================================================================================
void cancelPairing()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_pairing = false;
}

//===================================================================================
//===================================================================================
bool pairingWanted()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return s_pairing || !s_settings.isPaired();
}

//===================================================================================
//===================================================================================
void finishPairing(uint32_t goggles, uint32_t vtx)
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    s_settings.goggles = goggles;
    s_settings.vtx = vtx;
    s_pairing = false;
    s_paired = true;
}

//===================================================================================
//===================================================================================
bool takePaired()
{
    const std::lock_guard<std::mutex> lock(s_mutex);
    return std::exchange(s_paired, false);
}

} // namespace gs::avatar
