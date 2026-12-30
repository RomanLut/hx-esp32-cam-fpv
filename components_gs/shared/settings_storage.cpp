#include "settings_storage.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>

#include "core/osd_menu_common.h"
#include "core/transport_kind.h"
#include "gs_display_mode.h"
#include "gs_analog_radio.h"
#include "gs_avatar_settings.h"
#include "gs_openipc_config.h"
#include "gs_runtime_core.h"
#include "gs_runtime_platform_services.h"
#include "gs_shared_state.h"
#include "wifi_channels.h"

namespace
{

// And the ID of the VTX: what was chosen for it.
constexpr const char* kAvatarVtxSection = "avatar_vtx_";
// In that section: gs::avatar::Settings::most_free_tenths.
constexpr const char* kAvatarVtxMostFree = "most_free_tenths";

//===================================================================================
//===================================================================================
std::string hexId(uint32_t id)
{
    char text[16];
    snprintf(text, sizeof(text), "%08x", static_cast<unsigned>(id));
    return text;
}

//===================================================================================
//===================================================================================
// Without values that are not among the choices.
std::map<uint8_t, int> readAvatarVtxValues(const mINI::INIMap<std::string>& section)
{
    std::map<uint8_t, int> values;
    for (const gs::avatar::VtxSetting& setting : gs::avatar::vtxSettings())
    {
        const std::string value = section.get(setting.key);
        const auto choice = std::find_if(setting.choices.begin(), setting.choices.end(),
                                         [&value](const auto& one) { return std::to_string(one.value) == value; });
        if (choice != setting.choices.end())
        {
            values[setting.number] = choice->value;
        }
    }
    return values;
}

//===================================================================================
//===================================================================================
void writeAvatarVtxValues(mINI::INIMap<std::string>& section, const std::map<uint8_t, int>& values)
{
    for (const gs::avatar::VtxSetting& setting : gs::avatar::vtxSettings())
    {
        const auto value = values.find(setting.number);
        section[setting.key] = value != values.end() ? std::to_string(value->second) : "";
    }
}

} // namespace

SettingsStorage::SettingsStorage(const std::string& filename)
    : m_ini_file(filename),
      m_path(filename)
{
}

bool SettingsStorage::save(bool pretty)
{
    return m_ini_file.write(*this, pretty);
}

bool SettingsStorage::read()
{
    return m_ini_file.read(*this);
}

void SettingsStorage::setPath(const std::string& filename)
{
    m_path = filename;
    m_ini_file = mINI::INIFile(filename);
}

//===================================================================================
//===================================================================================
// Returns the active settings file path used by the shared runtime.
const std::string& SettingsStorage::path() const
{
    return m_path;
}

//===================================================================================
//===================================================================================
// Loads persisted GS preferences without overriding the platform-derived device identity.
void SettingsStorage::loadGroundStationConfig()
{
    {
        std::string& temp = (*this)["gs"]["wifi_channel"];
        const int channel = std::atoi(temp.c_str());
        if ((channel >= MIN_WIFI_CHANNEL) && (channel <= MAX_WIFI_CHANNEL))
        {
            s_groundstation_config.wifi_channel = channel;
        }
        else
        {
            s_groundstation_config.wifi_channel = DEFAULT_WIFI_CHANNEL_2_4GHZ;
        }
    }

    {
        std::string& temp = (*this)["gs"]["wifi_band"];
        const int band = std::atoi(temp.c_str());
        if ((band >= GS_WIFI_BAND_2_4_GHZ) && (band <= GS_WIFI_BAND_DUAL))
        {
            s_groundstation_config.wifiBand = static_cast<uint8_t>(band);
        }
        else
        {
            s_groundstation_config.wifiBand = DEFAULT_GS_WIFI_BAND;
        }
    }

    {
        const uint8_t default_channel = s_groundstation_config.wifiBand == GS_WIFI_BAND_5_8_GHZ
            ? DEFAULT_WIFI_CHANNEL_5_8_GHZ
            : DEFAULT_WIFI_CHANNEL_2_4GHZ;

        if (!isWifiChannelAllowedByBand(s_groundstation_config.wifi_channel, s_groundstation_config.wifiBand))
        {
            s_groundstation_config.wifi_channel = default_channel;
        }
    }

    {
        const auto power = [this](const char* key, int otherwise)
        {
            const int value = std::atoi((*this)["gs"][key].c_str());
            return value >= gs::menu::kMinTxPower && value <= gs::menu::kMaxTxPower ? value : otherwise;
        };
        gs::core::TxPowers& powers = s_groundstation_config.txPower;
        powers.adapter1 = power("tx_power", gs::menu::kDefaultTxPower);
        // An older version had one value for both.
        powers.adapter2 = power("tx_power_2", powers.adapter1);
    }

    {
        std::string& temp = (*this)["gs"]["gpio_keys_layout"];
        const int layout = std::atoi(temp.c_str());
        if ((layout >= 0) && (layout <= 2))
        {
            s_groundstation_config.GPIOKeysLayout = static_cast<uint8_t>(layout);
        }
        else
        {
            s_groundstation_config.GPIOKeysLayout = 0;
        }
    }

    {
        std::string& temp = (*this)["gs"]["screen_aspect_ratio"];
        if (!temp.empty())
        {
            s_groundstation_config.screenAspectRatio =
                static_cast<ScreenAspectRatio>(std::clamp(std::atoi(temp.c_str()), 0, 5));
        }
    }

    {
        std::string& temp = (*this)["gs"]["vsync"];
        if (!temp.empty())
        {
            s_groundstation_config.vsync = std::atoi(temp.c_str()) != 0;
        }
    }

    {
        // Only the modes the Screen menu offers; anything else keeps the default.
        const std::string& temp = (*this)["gs"]["video_mode"];
        if (temp == "1280x720" || temp == "1920x1080")
        {
            const bool full_hd = temp == "1920x1080";
            s_groundstation_config.videoModeWidth = full_hd ? 1920 : 1280;
            s_groundstation_config.videoModeHeight = full_hd ? 1080 : 720;
        }
        s_groundstation_config.videoModeRefreshHz =
            std::clamp(std::atoi((*this)["gs"]["video_refresh_hz"].c_str()), gs::display::kRefreshAutoEvenMotion, 1000);
    }

    {
        std::string& temp = (*this)["gs"]["vr_mode"];
        if (!temp.empty())
        {
            s_groundstation_config.vrMode = std::atoi(temp.c_str()) != 0;
        }
    }

    {
        std::string& temp = (*this)["gs"]["osd_top_status_line"];
        if (!temp.empty())
        {
            s_groundstation_config.osdTopStatusLine = std::atoi(temp.c_str()) != 0;
        }
    }

    {
        std::string& temp = (*this)["gs"]["osd_rc_lq_gauge"];
        if (!temp.empty())
        {
            s_groundstation_config.osdRcLqGauge = std::atoi(temp.c_str()) != 0;
        }
    }

    {
        std::string& temp = (*this)["gs"]["osd_video_lq_gauge"];
        if (!temp.empty())
        {
            s_groundstation_config.osdVideoLqGauge = std::atoi(temp.c_str()) != 0;
        }
    }

    {
        std::string& temp = (*this)["gs"]["osd_margin"];
        if (!temp.empty())
        {
            s_groundstation_config.osdMargin = static_cast<uint8_t>(std::clamp(std::atoi(temp.c_str()), 0, 32));
        }
    }

    {
        // Up to v0.6.5 one setting, "screen_flip_v", turned the whole screen.
        const std::string whole_screen = (*this)["gs"]["screen_flip_v"];
        const std::string image = (*this)["gs"]["image_flip"];
        const std::string osd = (*this)["gs"]["osd_flip"];
        s_groundstation_config.imageFlip = std::atoi((image.empty() ? whole_screen : image).c_str()) != 0;
        s_groundstation_config.osdFlip = std::atoi((osd.empty() ? whole_screen : osd).c_str()) != 0;
    }

    {
        std::string& temp = (*this)["gs"]["screen_zoom"];
        if (!temp.empty())
        {
            s_groundstation_config.screenZoom = std::clamp(std::stof(temp), 0.5f, 1.5f);
        }
    }

    {
        std::string& temp = (*this)["gs"]["vr_separation"];
        if (!temp.empty())
        {
            s_groundstation_config.screenVrSeparation = std::clamp(std::stof(temp), -0.30f, 0.30f);
        }
    }

    {
        std::string& temp = (*this)["gs"]["vr_distance"];
        if (!temp.empty())
        {
            s_groundstation_config.screenVrDistance = std::clamp(std::stof(temp), 1.0f, 3.0f);
        }
    }

    {
        std::string& temp = (*this)["gs"]["vr_curved"];
        if (!temp.empty())
        {
            s_groundstation_config.screenVrCurved = std::atoi(temp.c_str()) != 0;
        }
    }

    {
        std::string& temp = (*this)["gs"]["vr_curvature_angle_deg"];
        if (!temp.empty())
        {
            s_groundstation_config.screenVrCurvatureAngleDeg = std::clamp(std::stof(temp), 30.0f, 85.0f);
        }
    }

    {
        // Validated against the rates the headset publishes when it is applied.
        std::string& temp = (*this)["gs"]["vr_refresh_hz"];
        if (!temp.empty())
        {
            const int rate = std::atoi(temp.c_str());
            s_groundstation_config.screenVrRefreshHz =
                rate == gs::display::kRefreshAutoMinLatency || rate == gs::display::kRefreshAutoEvenMotion ? rate : std::clamp(rate, 30, 240);
        }
    }

    {
        std::string& temp = (*this)["gs"]["vr_passthrough_level"];
        if (!temp.empty())
        {
            s_groundstation_config.screenVrPassthroughLevel = static_cast<uint8_t>(std::clamp(std::atoi(temp.c_str()), 0, 7));
        }
    }

    {
        std::string& temp = (*this)["gs"]["vr_tilt_deg"];
        if (!temp.empty())
        {
            s_groundstation_config.screenVrTiltDeg = std::clamp(std::stof(temp), -20.0f, 20.0f);
        }
    }

    {
        s_postprocessingState.jpeg_deblocking_enabled = true;
        std::string& temp = (*this)["gs"]["postprocessing_jpeg_deblocking"];
        if (!temp.empty())
        {
            s_postprocessingState.jpeg_deblocking_enabled = std::atoi(temp.c_str()) != 0;
        }
    }

    {
        // Default: CPU threads, except where the platform prefers the GPU pass (Raspberry Pi).
        const bool gpu_default = s_RuntimePlatformServices != nullptr &&
            s_RuntimePlatformServices->prefersGpuPostprocessingByDefault();
        s_postprocessingState.postprocessing_location = gpu_default ? 0 : 1;
        std::string& temp = (*this)["gs"]["postprocessing_location"];
        if (!temp.empty())
        {
            s_postprocessingState.postprocessing_location =
                static_cast<uint8_t>(std::clamp(std::atoi(temp.c_str()), 0, 1));
        }
    }

    {
        s_postprocessingState.adaptive_dithering_level = 2;
        std::string& temp = (*this)["gs"]["postprocessing_adaptive_dithering_level"];
        if (!temp.empty())
        {
            const int stored_level = std::atoi(temp.c_str());
            s_postprocessingState.adaptive_dithering_level = static_cast<uint8_t>(std::clamp(stored_level, 0, 3));
        }
    }
    {
        std::string& temp = (*this)["gs"]["postprocessing_pipeline_mode"];
        if (!temp.empty())
        {
            const int stored_mode = std::atoi(temp.c_str());
            s_postprocessingState.pipeline_mode = stored_mode == 0
                ? PostprocessingState::PipelineMode::RGB565
                : PostprocessingState::PipelineMode::RGB888;
        }
        else
        {
            s_postprocessingState.pipeline_mode = PostprocessingState::PipelineMode::RGB888;
        }
    }

    {
        std::string& temp = (*this)["gs"]["transport_kind"];
        if (!temp.empty())
        {
            s_groundstation_config.transportKind =
                gs::core::transportKindFromInt(std::atoi(temp.c_str()), gs::core::TransportKind::RawBroadcast);
        }
    }

    gs::analog::selectChannel(std::max(gs::analog::channelIndex((*this)["gs"]["analog_channel"]), 0));
    gs::analog::setWidePicture((*this)["gs"]["analog_wide"] == "1");
    {
        using gs::analog::Detail;
        const std::string mode = (*this)["gs"]["analog_detail"];
        const bool legacy_high = mode.empty() && (*this)["gs"]["analog_high_detail"] == "1";
        // On when nothing is stored.
        gs::analog::setFinerDetails((*this)["gs"]["analog_finer_details"] != "0");
        gs::analog::setDetail(mode == "smooth" ? Detail::Smooth : mode == "high" || legacy_high ? Detail::High : Detail::Normal);
    }
    {
        gs::analog::PictureSettings picture;
        picture.sharpness = std::atoi((*this)["gs"]["analog_sharpness"].c_str());
        picture.brightness = std::atoi((*this)["gs"]["analog_brightness"].c_str());
        picture.contrast = std::atoi((*this)["gs"]["analog_contrast"].c_str());
        picture.saturation = std::atoi((*this)["gs"]["analog_saturation"].c_str());
        gs::analog::setPictureSettings(picture);
    }
    {
        gs::avatar::Settings avatar;
        const int channel = std::atoi((*this)["gs"]["avatar_channel"].c_str());
        const bool known = std::find(gs::avatar::kChannelsMhz.begin(), gs::avatar::kChannelsMhz.end(), channel) != gs::avatar::kChannelsMhz.end();
        avatar.channel_mhz = known ? channel : avatar.channel_mhz;
        avatar.goggles = static_cast<uint32_t>(std::strtoul((*this)["gs"]["avatar_goggles"].c_str(), nullptr, 16));
        avatar.vtx = static_cast<uint32_t>(std::strtoul((*this)["gs"]["avatar_vtx"].c_str(), nullptr, 16));
        for (const auto& [name, section] : *this)
        {
            if (name.rfind(kAvatarVtxSection, 0) == 0)
            {
                const auto vtx = static_cast<uint32_t>(std::strtoul(name.c_str() + strlen(kAvatarVtxSection), nullptr, 16));
                (vtx == avatar.vtx ? avatar.vtx_values : avatar.other_vtx_values[vtx]) = readAvatarVtxValues(section);
                // The VTX tells it with 16 bits.
                const int most_free = std::atoi(section.get(kAvatarVtxMostFree).c_str());
                if (most_free > 0 && most_free <= 0xffff)
                {
                    avatar.most_free_tenths[vtx] = static_cast<uint32_t>(most_free);
                }
            }
        }
        // An older version had those of one VTX only.
        if (!has(kAvatarVtxSection + hexId(avatar.vtx)))
        {
            avatar.vtx_values = readAvatarVtxValues((*this)["gs"]);
        }
        gs::avatar::setSettings(avatar);
    }

    {
        std::string& temp = (*this)["gs"]["apfpv_camera_id"];
        if (!temp.empty())
        {
            s_groundstation_config.apfpvPreferredCameraId =
                static_cast<uint16_t>(std::clamp(std::atoi(temp.c_str()), 0, 0xFFFF));
        }
    }

    s_groundstation_config.txInterface = (*this)["gs"]["tx_interface"];
    if (s_groundstation_config.txInterface.empty())
    {
        s_groundstation_config.txInterface = "auto";
    }

    s_groundstation_config.apfpvInterface = (*this)["gs"]["apfpv_interface"];
    if (s_groundstation_config.apfpvInterface.empty())
    {
        s_groundstation_config.apfpvInterface = "auto";
    }

    s_groundstation_config.telemetryUart = (*this)["gs"]["telemetry_uart"];
    if (s_groundstation_config.telemetryUart.empty())
    {
        s_groundstation_config.telemetryUart = "auto";
    }

    {
        std::string& temp = (*this)["gs"]["hxrc_ble_key"];
        const int key = std::atoi(temp.c_str());
        s_groundstation_config.hxrcBleKey =
            (key >= 0 && key <= gs::menu::kMaxHxrcBleKey) ? static_cast<uint8_t>(key) : 0;
    }

    {
        std::string& temp = (*this)["gs"]["ble_telemetry_share"];
        const int mode = std::atoi(temp.c_str());
        s_groundstation_config.bleTelemetryShare =
            (mode == static_cast<int>(BleTelemetryShareMode::On) || mode == static_cast<int>(BleTelemetryShareMode::ReadOnly))
                ? static_cast<BleTelemetryShareMode>(mode)
                : BleTelemetryShareMode::Off;
    }

    {
        std::string& temp = (*this)["gs"]["image_stabilization_enabled"];
        if (!temp.empty()) s_imageStabilizationState.enabled = std::atoi(temp.c_str()) != 0;
    }
    {
        std::string& temp = (*this)["gs"]["image_stabilization_debug"];
        if (!temp.empty()) s_imageStabilizationState.debug = std::atoi(temp.c_str()) != 0;
    }

    {
        std::string& temp = (*this)["gs"]["image_stabilization_roi_divisor"];
        s_imageStabilizationState.roi_divisor = 6.0f;
        if (!temp.empty()) s_imageStabilizationState.roi_divisor = std::clamp(std::stof(temp), 3.0f, 10.0f);
    }
    {
        std::string& temp = (*this)["gs"]["image_stabilization_zoom"];
        if (!temp.empty()) s_imageStabilizationState.zoom = std::clamp(std::stof(temp), 1.0f, 2.0f);
    }
    {
        std::string& temp = (*this)["gs"]["image_stabilization_decay"];
        if (!temp.empty()) s_imageStabilizationState.stabilization_decay = std::clamp(std::stof(temp), 0.01f, 1.0f);
    }
    {
        std::string& temp = (*this)["gs"]["image_stabilization_limit_release_boost"];
        s_imageStabilizationState.limit_release_boost = 0.5f;
        if (!temp.empty()) s_imageStabilizationState.limit_release_boost = std::clamp(std::stof(temp), 0.0f, 10.0f);
    }

}

void SettingsStorage::loadGround2AirConfig()
{
    Ground2Air_Config_Packet config = s_runtimeCore.session.copyConfigPacket();
    config.dataChannel.wifi_channel = s_groundstation_config.wifi_channel;

    {
        std::string& temp = (*this)["gs"]["brightness"];
        if (!temp.empty()) config.camera.brightness = std::clamp(std::atoi(temp.c_str()), -2, 2);
    }

    {
        std::string& temp = (*this)["gs"]["contrast"];
        if (!temp.empty()) config.camera.contrast = std::clamp(std::atoi(temp.c_str()), -2, 2);
    }

    {
        std::string& temp = (*this)["gs"]["saturation"];
        if (!temp.empty()) config.camera.saturation = std::clamp(std::atoi(temp.c_str()), -2, 2);
    }

    {
        std::string& temp = (*this)["gs"]["ae_level"];
        if (!temp.empty()) config.camera.ae_level = std::clamp(std::atoi(temp.c_str()), -2, 2);
    }

    {
        std::string& temp = (*this)["gs"]["sharpness"];
        if (!temp.empty()) config.camera.sharpness = std::clamp(std::atoi(temp.c_str()), -3, 3);
    }

    {
        std::string& temp = (*this)["gs"]["vflip"];
        if (!temp.empty()) config.camera.vflip = std::atoi(temp.c_str()) != 0;
    }

    {
        std::string& temp = (*this)["gs"]["resolution"];
        if (!temp.empty()) config.camera.resolution = static_cast<Resolution>(
            std::clamp(std::atoi(temp.c_str()), (int)Resolution::VGA, (int)Resolution::HD));
    }

    {
        std::string& temp = (*this)["gs"]["wifi_rate"];
        if (!temp.empty()) config.dataChannel.wifi_rate = static_cast<WIFI_Rate>(
            std::clamp(std::atoi(temp.c_str()), (int)WIFI_Rate::RATE_G_12M_ODFM, (int)WIFI_Rate::RATE_N_72M_MCS7_S));
    }

    {
        std::string& temp = (*this)["gs"]["fec_n"];
        if (!temp.empty()) config.dataChannel.fec_codec_n = static_cast<uint8_t>(
            std::clamp(std::atoi(temp.c_str()), FEC_K + 1, FEC_N));
    }

    {
        std::string& temp = (*this)["gs"]["ov2640_high_fps"];
        if (!temp.empty()) config.camera.ov2640HighFPS = std::atoi(temp.c_str()) != 0;
    }

    {
        std::string& temp = (*this)["gs"]["ov3660_high_fps"];
        if (!temp.empty()) config.camera.ov3660HighFPS = std::atoi(temp.c_str()) != 0;
    }

    {
        std::string& temp = (*this)["gs"]["ov5640_high_fps"];
        if (!temp.empty()) config.camera.ov5640HighFPS = std::atoi(temp.c_str()) != 0;
    }

    s_runtimeCore.session.setConfigPacket(config);
}

//===================================================================================
//===================================================================================
// Saves GS preferences while removing obsolete persisted device identity values.
void SettingsStorage::saveGroundStationConfig()
{
    (*this)["gs"]["wifi_channel"] = std::to_string(s_groundstation_config.wifi_channel);
    (*this)["gs"]["wifi_band"] = std::to_string((int)s_groundstation_config.wifiBand);
    (*this)["gs"]["screen_aspect_ratio"] = std::to_string((int)s_groundstation_config.screenAspectRatio);
    (*this)["gs"]["vr_mode"] = std::to_string(s_groundstation_config.vrMode ? 1 : 0);
    (*this)["gs"]["osd_top_status_line"] = std::to_string(s_groundstation_config.osdTopStatusLine ? 1 : 0);
    (*this)["gs"]["osd_rc_lq_gauge"] = std::to_string(s_groundstation_config.osdRcLqGauge ? 1 : 0);
    (*this)["gs"]["osd_video_lq_gauge"] = std::to_string(s_groundstation_config.osdVideoLqGauge ? 1 : 0);
    (*this)["gs"]["osd_margin"] = std::to_string(static_cast<int>(s_groundstation_config.osdMargin));
    (*this)["gs"]["vsync"] = std::to_string(s_groundstation_config.vsync ? 1 : 0);
    (*this)["gs"]["video_mode"] = std::to_string(s_groundstation_config.videoModeWidth) + "x" +
        std::to_string(s_groundstation_config.videoModeHeight);
    (*this)["gs"]["video_refresh_hz"] = std::to_string(s_groundstation_config.videoModeRefreshHz);
    (*this)["gs"].remove("screen_flip_v");
    (*this)["gs"]["image_flip"] = std::to_string(s_groundstation_config.imageFlip ? 1 : 0);
    (*this)["gs"]["osd_flip"] = std::to_string(s_groundstation_config.osdFlip ? 1 : 0);
    (*this)["gs"]["screen_zoom"] = std::to_string(s_groundstation_config.screenZoom);
    (*this)["gs"]["vr_separation"] = std::to_string(s_groundstation_config.screenVrSeparation);
    (*this)["gs"]["vr_distance"] = std::to_string(s_groundstation_config.screenVrDistance);
    (*this)["gs"]["vr_curved"] = std::to_string(s_groundstation_config.screenVrCurved ? 1 : 0);
    (*this)["gs"]["vr_curvature_angle_deg"] = std::to_string(s_groundstation_config.screenVrCurvatureAngleDeg);
    (*this)["gs"]["vr_passthrough_level"] = std::to_string(static_cast<int>(s_groundstation_config.screenVrPassthroughLevel));
    (*this)["gs"]["vr_tilt_deg"] = std::to_string(s_groundstation_config.screenVrTiltDeg);
    (*this)["gs"]["vr_refresh_hz"] = std::to_string(s_groundstation_config.screenVrRefreshHz);
    (*this)["gs"]["postprocessing_jpeg_deblocking"] = std::to_string(s_postprocessingState.jpeg_deblocking_enabled ? 1 : 0);
    (*this)["gs"]["postprocessing_location"] = std::to_string(static_cast<int>(s_postprocessingState.postprocessing_location));
    (*this)["gs"].remove("postprocessing_debanding_level");
    (*this)["gs"]["postprocessing_adaptive_dithering_level"] = std::to_string(std::clamp<int>(s_postprocessingState.adaptive_dithering_level, 0, 3));
    (*this)["gs"]["postprocessing_pipeline_mode"] =
        std::to_string(s_postprocessingState.pipeline_mode == PostprocessingState::PipelineMode::RGB565 ? 0 : 1);
    (*this)["gs"].remove("postprocessing_jpeg_deblocking_level");
    (*this)["gs"].remove("postprocessing_adaptive_dithering");
    (*this)["gs"]["tx_power"] = std::to_string(s_groundstation_config.txPower.adapter1);
    (*this)["gs"]["tx_power_2"] = std::to_string(s_groundstation_config.txPower.adapter2);
    (*this)["gs"]["tx_interface"] = s_groundstation_config.txInterface;
    (*this)["gs"]["apfpv_interface"] = s_groundstation_config.apfpvInterface;
    (*this)["gs"]["telemetry_uart"] = s_groundstation_config.telemetryUart;
    (*this)["gs"]["hxrc_ble_key"] = std::to_string((int)s_groundstation_config.hxrcBleKey);
    (*this)["gs"]["ble_telemetry_share"] = std::to_string(static_cast<int>(s_groundstation_config.bleTelemetryShare));
    (*this)["gs"]["transport_kind"] = std::to_string(gs::core::transportKindToInt(s_groundstation_config.transportKind));
    (*this)["gs"]["analog_channel"] = gs::analog::channels()[static_cast<size_t>(gs::analog::selectedChannel())].name;
    (*this)["gs"]["analog_wide"] = gs::analog::widePicture() ? "1" : "0";
    const auto detail = gs::analog::detail();
    (*this)["gs"]["analog_detail"] = detail == gs::analog::Detail::Smooth ? "smooth" : detail == gs::analog::Detail::High ? "high" : "normal";
    (*this)["gs"].remove("analog_high_detail");
    (*this)["gs"]["analog_finer_details"] = gs::analog::finerDetails() ? "1" : "0";
    {
        const gs::analog::PictureSettings picture = gs::analog::pictureSettings();
        (*this)["gs"].remove("analog_sharp_scaling");
        (*this)["gs"]["analog_sharpness"] = std::to_string(picture.sharpness);
        (*this)["gs"]["analog_brightness"] = std::to_string(picture.brightness);
        (*this)["gs"]["analog_contrast"] = std::to_string(picture.contrast);
        (*this)["gs"]["analog_saturation"] = std::to_string(picture.saturation);
    }
    {
        const gs::avatar::Settings avatar = gs::avatar::settings();
        (*this)["gs"]["avatar_channel"] = std::to_string(avatar.channel_mhz);
        (*this)["gs"]["avatar_goggles"] = hexId(avatar.goggles);
        (*this)["gs"]["avatar_vtx"] = hexId(avatar.vtx);
        // An older version had them: the link chooses the video by itself now, and tx_power counts for this mode too.
        (*this)["gs"].remove("avatar_more_video");
        (*this)["gs"].remove("avatar_power");
        for (const gs::avatar::VtxSetting& setting : gs::avatar::vtxSettings())
        {
            (*this)["gs"].remove(setting.key);
        }
        writeAvatarVtxValues((*this)[kAvatarVtxSection + hexId(avatar.vtx)], avatar.vtx_values);
        for (const auto& [vtx, values] : avatar.other_vtx_values)
        {
            writeAvatarVtxValues((*this)[kAvatarVtxSection + hexId(vtx)], values);
        }
        for (const auto& [vtx, tenths] : avatar.most_free_tenths)
        {
            (*this)[kAvatarVtxSection + hexId(vtx)][kAvatarVtxMostFree] = std::to_string(tenths);
        }
    }
    (*this)["gs"]["apfpv_camera_id"] = std::to_string(s_groundstation_config.apfpvPreferredCameraId);
    (*this)["gs"]["gpio_keys_layout"] = std::to_string((int)s_groundstation_config.GPIOKeysLayout);
    // Device identity is derived by the platform and must not follow copied settings.
    (*this)["gs"].remove("gs_device_id");
    (*this)["gs"]["image_stabilization_enabled"] = std::to_string(s_imageStabilizationState.enabled ? 1 : 0);
    (*this)["gs"]["image_stabilization_debug"] = std::to_string(s_imageStabilizationState.debug ? 1 : 0);
    (*this)["gs"].remove("image_stabilization_channel");
    (*this)["gs"]["image_stabilization_roi_divisor"] = std::to_string(s_imageStabilizationState.roi_divisor);
    (*this)["gs"]["image_stabilization_zoom"] = std::to_string(s_imageStabilizationState.zoom);
    (*this)["gs"]["image_stabilization_decay"] = std::to_string(s_imageStabilizationState.stabilization_decay);
    (*this)["gs"]["image_stabilization_limit_release_boost"] = std::to_string(s_imageStabilizationState.limit_release_boost);
    save();
}

void SettingsStorage::saveGround2AirConfig()
{
    const Ground2Air_Config_Packet config = s_runtimeCore.session.copyConfigPacket();
    (*this)["gs"]["brightness"] = std::to_string(config.camera.brightness);
    (*this)["gs"]["contrast"] = std::to_string(config.camera.contrast);
    (*this)["gs"]["saturation"] = std::to_string(config.camera.saturation);
    (*this)["gs"]["ae_level"] = std::to_string(config.camera.ae_level);
    (*this)["gs"]["sharpness"] = std::to_string(config.camera.sharpness);
    (*this)["gs"]["vflip"] = std::to_string(config.camera.vflip ? 1 : 0);
    (*this)["gs"]["resolution"] = std::to_string((int)config.camera.resolution);
    (*this)["gs"]["wifi_rate"] = std::to_string((int)config.dataChannel.wifi_rate);
    (*this)["gs"]["fec_n"] = std::to_string((int)config.dataChannel.fec_codec_n);
    (*this)["gs"]["ov2640_high_fps"] = std::to_string((int)config.camera.ov2640HighFPS ? 1 : 0);
    (*this)["gs"]["ov3660_high_fps"] = std::to_string((int)config.camera.ov3660HighFPS ? 1 : 0);
    (*this)["gs"]["ov5640_high_fps"] = std::to_string((int)config.camera.ov5640HighFPS ? 1 : 0);
    save();
}

namespace
{

//===================================================================================
//===================================================================================
// Reads an integer key; keeps the current value when the key is missing or empty.
void readIniInt(mINI::INIMap<std::string>& section, const char* key, int& value)
{
    if (!section.has(key))
    {
        return;
    }
    const std::string& text = section[key];
    if (!text.empty())
    {
        value = std::atoi(text.c_str());
    }
}

//===================================================================================
//===================================================================================
// Reads a 0/1 key; keeps the current value when the key is missing or empty.
void readIniBool(mINI::INIMap<std::string>& section, const char* key, bool& value)
{
    int number = value ? 1 : 0;
    readIniInt(section, key, number);
    value = number != 0;
}

//===================================================================================
//===================================================================================
// Reads a text key; keeps the current value when the key is missing.
void readIniString(mINI::INIMap<std::string>& section, const char* key, std::string& value)
{
    if (section.has(key))
    {
        value = section[key];
    }
}

//===================================================================================
//===================================================================================
// Reads the OpenIPC OSD settings (on/off, MAVLink element layout) of a section; missing
// keys keep their current values.
void readOpenIpcOsd(mINI::INIMap<std::string>& section, OpenIpcConfig& config)
{
    readIniBool(section, "osd_enabled", config.osd_enabled);
    for (int i = 0; i < static_cast<int>(OpenIpcOsdElement::Count); i++)
    {
        const std::string prefix = "osd_" + std::to_string(i) + "_";
        readIniBool(section, (prefix + "show").c_str(), config.osd[i].show);
        readIniInt(section, (prefix + "x").c_str(), config.osd[i].x);
        readIniInt(section, (prefix + "y").c_str(), config.osd[i].y);
    }
}

//===================================================================================
//===================================================================================
// Writes the OpenIPC OSD settings (on/off, MAVLink element layout) into a section.
void writeOpenIpcOsd(mINI::INIMap<std::string>& section, const OpenIpcConfig& config)
{
    section["osd_enabled"] = std::to_string(config.osd_enabled ? 1 : 0);
    for (int i = 0; i < static_cast<int>(OpenIpcOsdElement::Count); i++)
    {
        const std::string prefix = "osd_" + std::to_string(i) + "_";
        section[prefix + "show"] = std::to_string(config.osd[i].show ? 1 : 0);
        section[prefix + "x"] = std::to_string(config.osd[i].x);
        section[prefix + "y"] = std::to_string(config.osd[i].y);
    }
}

//===================================================================================
//===================================================================================
// Reads an OpenIPC lens profile from a section; missing keys keep their values.
void readOpenIpcLens(mINI::INIMap<std::string>& section, LensCorrectionConfig& lens)
{
    bool lens_enabled = lens.enabled != 0;
    readIniBool(section, "lens_enabled", lens_enabled);
    lens.enabled = lens_enabled ? 1 : 0;
    readIniInt(section, "lens_fx_norm_u6", lens.fx_norm_u6);
    readIniInt(section, "lens_fy_norm_u6", lens.fy_norm_u6);
    readIniInt(section, "lens_cx_norm_u6", lens.cx_norm_u6);
    readIniInt(section, "lens_cy_norm_u6", lens.cy_norm_u6);
    readIniInt(section, "lens_k1_u6", lens.k1_u6);
    readIniInt(section, "lens_k2_u6", lens.k2_u6);
    readIniInt(section, "lens_k3_u6", lens.k3_u6);
    readIniInt(section, "lens_p1_u6", lens.p1_u6);
    readIniInt(section, "lens_p2_u6", lens.p2_u6);
}

//===================================================================================
//===================================================================================
// Writes an OpenIPC lens profile into a section.
void writeOpenIpcLens(mINI::INIMap<std::string>& section, const LensCorrectionConfig& lens)
{
    section["lens_enabled"] = std::to_string(lens.enabled != 0 ? 1 : 0);
    section["lens_fx_norm_u6"] = std::to_string(lens.fx_norm_u6);
    section["lens_fy_norm_u6"] = std::to_string(lens.fy_norm_u6);
    section["lens_cx_norm_u6"] = std::to_string(lens.cx_norm_u6);
    section["lens_cy_norm_u6"] = std::to_string(lens.cy_norm_u6);
    section["lens_k1_u6"] = std::to_string(lens.k1_u6);
    section["lens_k2_u6"] = std::to_string(lens.k2_u6);
    section["lens_k3_u6"] = std::to_string(lens.k3_u6);
    section["lens_p1_u6"] = std::to_string(lens.p1_u6);
    section["lens_p2_u6"] = std::to_string(lens.p2_u6);
}

//===================================================================================
//===================================================================================
// Settings section of one OpenIPC camera.
std::string openIpcCameraSection(const std::string& camera_key)
{
    return "openipc_camera_" + camera_key;
}

}

//===================================================================================
//===================================================================================
// Loads the OpenIPC settings; missing keys keep their defaults.
void SettingsStorage::loadOpenIpcConfig()
{
    mINI::INIMap<std::string>& section = (*this)["openipc"];
    OpenIpcConfig& config = s_openipcConfig;
    readIniInt(section, "wifi_channel", config.wifi_channel);
    readIniInt(section, "bandwidth_mhz", config.bandwidth_mhz);
    if (section.has("link_id") && !section["link_id"].empty())
    {
        config.link_id = static_cast<uint32_t>(std::strtoul(section["link_id"].c_str(), nullptr, 10));
    }
    readIniBool(section, "fec_adaptation", config.fec_adaptation);
    readIniInt(section, "tx_mcs", config.tx_mcs);
    readIniBool(section, "tx_stbc", config.tx_stbc);
    readIniBool(section, "tx_ldpc", config.tx_ldpc);
    // The OSD settings of cameras without their own (loadOpenIpcCameraSettings() replaces
    // them with the current camera's).
    readOpenIpcOsd(section, config);
    // Likewise the lens profile (loadOpenIpcCameraSettings()).
    readOpenIpcLens(section, config.lens_correction);
    readIniInt(section, "apfpv_adapter", config.apfpv_adapter);
    readIniString(section, "apfpv_ssid", config.apfpv_ssid);
    readIniInt(section, "apfpv_channel", config.apfpv_channel);
    readIniInt(section, "apfpv_max_width_mhz", config.apfpv_max_width_mhz);
    readIniBool(section, "apfpv_full_scan", config.apfpv_full_scan);
    readIniString(section, "apfpv_own_mac", config.apfpv_own_mac);
    readIniString(section, "apfpv_own_ip", config.apfpv_own_ip);
    readIniString(section, "apfpv_camera_ip", config.apfpv_camera_ip);
    readIniString(section, "apfpv_web_login", config.apfpv_web_login);
    readIniString(section, "camera_passwords", config.camera_passwords);
    sanitizeOpenIpcConfig(config);
}

//===================================================================================
//===================================================================================
// Puts the OSD settings and the lens profile of the OpenIPC camera camera_key into
// s_openipcConfig: those for cameras without their own (section "openipc", else the
// defaults), then what the camera's own section has (OSD and lens are stored apart, so
// a camera can have its own layout and use the shared lens profile, or the reverse).
void SettingsStorage::loadOpenIpcCameraSettings(const std::string& camera_key)
{
    OpenIpcConfig& config = s_openipcConfig;
    const OpenIpcConfig defaults;
    config.osd_enabled = defaults.osd_enabled;
    resetOpenIpcOsdLayout(config);
    config.lens_correction = defaults.lens_correction;
    readOpenIpcOsd((*this)["openipc"], config);
    readOpenIpcLens((*this)["openipc"], config.lens_correction);
    if (!camera_key.empty() && has(openIpcCameraSection(camera_key)))
    {
        mINI::INIMap<std::string>& section = (*this)[openIpcCameraSection(camera_key)];
        readOpenIpcOsd(section, config);
        readOpenIpcLens(section, config.lens_correction);
    }
    sanitizeOpenIpcConfig(config);
}

//===================================================================================
//===================================================================================
// Saves the OSD settings of s_openipcConfig as the OpenIPC camera camera_key's; with an
// empty key (camera not known yet) as the layout for cameras without their own.
void SettingsStorage::saveOpenIpcCameraOsd(const std::string& camera_key)
{
    writeOpenIpcOsd((*this)[camera_key.empty() ? std::string("openipc") : openIpcCameraSection(camera_key)],
                    s_openipcConfig);
    save();
}

//===================================================================================
//===================================================================================
// Saves the lens profile of s_openipcConfig as the OpenIPC camera camera_key's; with an
// empty key (camera not known yet) as the profile for cameras without their own.
void SettingsStorage::saveOpenIpcCameraLens(const std::string& camera_key)
{
    writeOpenIpcLens((*this)[camera_key.empty() ? std::string("openipc") : openIpcCameraSection(camera_key)],
                     s_openipcConfig.lens_correction);
    save();
}

//===================================================================================
//===================================================================================
// Returns the OSD font chosen for the OpenIPC camera camera_key, empty if none (or when
// the camera is not known yet).
std::string SettingsStorage::openIpcOsdFont(const std::string& camera_key)
{
    if (camera_key.empty() || !has(openIpcCameraSection(camera_key)))
    {
        return {};
    }
    mINI::INIMap<std::string>& section = (*this)[openIpcCameraSection(camera_key)];
    return section.has("osd_font") ? section["osd_font"] : std::string();
}

//===================================================================================
//===================================================================================
// Stores the OSD font for the OpenIPC camera camera_key (saved with the next save()).
void SettingsStorage::setOpenIpcOsdFont(const std::string& camera_key, const std::string& font_name)
{
    if (camera_key.empty())
    {
        return;
    }
    (*this)[openIpcCameraSection(camera_key)]["osd_font"] = font_name;
}

//===================================================================================
//===================================================================================
// Returns the web password that worked for the OpenIPC camera camera_key, empty if none
// is stored (or when the camera is not known yet).
std::string SettingsStorage::openIpcCameraPassword(const std::string& camera_key)
{
    if (camera_key.empty() || !has(openIpcCameraSection(camera_key)))
    {
        return {};
    }
    mINI::INIMap<std::string>& section = (*this)[openIpcCameraSection(camera_key)];
    return section.has("camera_password") ? section["camera_password"] : std::string();
}

//===================================================================================
//===================================================================================
// Saves the web password that worked for the OpenIPC camera camera_key.
void SettingsStorage::saveOpenIpcCameraPassword(const std::string& camera_key, const std::string& password)
{
    if (camera_key.empty())
    {
        return;
    }
    (*this)[openIpcCameraSection(camera_key)]["camera_password"] = password;
    save();
}

//===================================================================================
//===================================================================================
// Saves the OpenIPC settings.
void SettingsStorage::saveOpenIpcConfig()
{
    mINI::INIMap<std::string>& section = (*this)["openipc"];
    const OpenIpcConfig& config = s_openipcConfig;
    section["wifi_channel"] = std::to_string(config.wifi_channel);
    section["bandwidth_mhz"] = std::to_string(config.bandwidth_mhz);
    section["link_id"] = std::to_string(config.link_id);
    section["fec_adaptation"] = std::to_string(config.fec_adaptation ? 1 : 0);
    // An older version had it, the TX power of [gs] counts for all modes now.
    section.remove("tx_power");
    section["tx_mcs"] = std::to_string(config.tx_mcs);
    section["tx_stbc"] = std::to_string(config.tx_stbc ? 1 : 0);
    section["tx_ldpc"] = std::to_string(config.tx_ldpc ? 1 : 0);
    // The OSD settings and the lens profile in s_openipcConfig are the current camera's:
    // they are saved by saveOpenIpcCameraOsd() and saveOpenIpcCameraLens(), not here.
    section["apfpv_adapter"] = std::to_string(config.apfpv_adapter);
    section["apfpv_ssid"] = config.apfpv_ssid;
    section["apfpv_channel"] = std::to_string(config.apfpv_channel);
    section["apfpv_max_width_mhz"] = std::to_string(config.apfpv_max_width_mhz);
    section["apfpv_full_scan"] = std::to_string(config.apfpv_full_scan ? 1 : 0);
    section["apfpv_own_mac"] = config.apfpv_own_mac;
    section["apfpv_own_ip"] = config.apfpv_own_ip;
    section["apfpv_camera_ip"] = config.apfpv_camera_ip;
    section["apfpv_web_login"] = config.apfpv_web_login;
    section["camera_passwords"] = config.camera_passwords;
    save();
}
