#pragma once

#include <cstdint>
#include <string>

#include "ini.h"

class SettingsStorage : public mINI::INIStructure
{
public:
    explicit SettingsStorage(const std::string& filename = "gs.ini");

    bool save(bool pretty = false);
    bool read();
    void setPath(const std::string& filename);
    const std::string& path() const;
    void loadGroundStationConfig();
    void loadGround2AirConfig();
    void saveGroundStationConfig();
    void saveGround2AirConfig();
    // OpenIPC settings (section "openipc", s_openipcConfig).
    void loadOpenIpcConfig();
    void saveOpenIpcConfig();
    // Settings of one OpenIPC camera (section "openipc_camera_<key>", the key from
    // IOpenIpcControl::openIpcCameraKey(): "link_<id>", "ap_<bssid>"): OSD on/off, the
    // MAVLink element layout and the lens profile of s_openipcConfig. A camera without
    // its own OSD settings or lens profile, and an empty key, use those in section
    // "openipc".
    void loadOpenIpcCameraSettings(const std::string& camera_key);
    void saveOpenIpcCameraOsd(const std::string& camera_key);
    void saveOpenIpcCameraLens(const std::string& camera_key);
    // OSD font of one OpenIPC camera (same section). Empty when none was chosen.
    std::string openIpcOsdFont(const std::string& camera_key);
    void setOpenIpcOsdFont(const std::string& camera_key, const std::string& font_name);
    // Web password that worked for the camera's settings (Camera Settings).
    std::string openIpcCameraPassword(const std::string& camera_key);
    void saveOpenIpcCameraPassword(const std::string& camera_key, const std::string& password);

private:
    mINI::INIFile m_ini_file;
    std::string m_path;
};
