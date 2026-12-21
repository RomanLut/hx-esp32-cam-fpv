#include "test_framework.h"

#include <cstring>
#include <string>

#include "gs_openipc_config.h"

TEST(OpenIpcConfig, ApfpvStationSlot)
{
    OpenIpcConfig config;
    CHECK_EQ(config.apfpv_adapter, 0);
    CHECK_EQ(config.apfpvStationSlot(), 1);
    for (const int slot : {1, 2})
    {
        config.apfpv_adapter = slot;
        sanitizeOpenIpcConfig(config);
        CHECK_EQ(config.apfpvStationSlot(), slot);
    }
    for (const int invalid : {-1, 3})
    {
        config.apfpv_adapter = invalid;
        sanitizeOpenIpcConfig(config);
        CHECK_EQ(config.apfpv_adapter, 0);
        CHECK_EQ(config.apfpvStationSlot(), 1);
    }
}

TEST(OpenIpcConfig, Defaults)
{
    const OpenIpcConfig config;
    CHECK_EQ(config.wifi_channel, 161);
    CHECK_EQ(config.bandwidth_mhz, 20);
    CHECK_EQ(config.link_id, 7669206u);
    CHECK(config.osd_enabled);
    const OpenIpcOsdElementLayout& mode = config.osd[static_cast<int>(OpenIpcOsdElement::FlightMode)];
    CHECK(mode.show);
    CHECK_EQ(mode.x, 22);
    CHECK_EQ(mode.y, 1);
    CHECK(!config.osd[static_cast<int>(OpenIpcOsdElement::Position)].show);
    // The OpenIPC lens profile starts disabled, centred, without distortion.
    CHECK_EQ(config.lens_correction.enabled, 0);
    CHECK_EQ(config.lens_correction.cx_norm_u6, 500000);
    CHECK_EQ(config.lens_correction.cy_norm_u6, 500000);
    CHECK_EQ(config.lens_correction.k1_u6, 0);
}

TEST(OpenIpcConfig, SanitizeClampsRanges)
{
    OpenIpcConfig config;
    config.wifi_channel = 0;
    config.bandwidth_mhz = 30;
    config.tx_power = 0;
    config.tx_mcs = 9;
    config.osd[0].x = 100;
    config.osd[0].y = -3;
    sanitizeOpenIpcConfig(config);
    CHECK_EQ(config.wifi_channel, 1);
    CHECK_EQ(config.bandwidth_mhz, 20);
    CHECK_EQ(config.tx_power, 1);
    CHECK_EQ(config.tx_mcs, 7);
    CHECK_EQ(config.osd[0].x, 52);
    CHECK_EQ(config.osd[0].y, 0);

    config.wifi_channel = 200;
    config.bandwidth_mhz = 80;
    config.tx_power = 99;
    config.tx_mcs = -1;
    sanitizeOpenIpcConfig(config);
    CHECK_EQ(config.wifi_channel, 177);
    CHECK_EQ(config.bandwidth_mhz, 40);
    CHECK_EQ(config.tx_power, 63);
    CHECK_EQ(config.tx_mcs, 0);
}

TEST(OpenIpcConfig, ApfpvDefaults)
{
    // The apfpv firmware's access point and addresses (PixelPilot's defaults).
    const OpenIpcConfig config;
    CHECK(config.apfpv_ssid == "OpenIPC");
    CHECK_EQ(config.apfpv_channel, 165);
    CHECK_EQ(config.apfpv_max_width_mhz, 80);
    CHECK(!config.apfpv_full_scan);
    CHECK(config.apfpv_own_mac.empty());
    CHECK(config.apfpv_own_ip == "192.168.0.10");
    CHECK(config.apfpv_camera_ip == "192.168.0.1");
}

TEST(OpenIpcConfig, SanitizeApfpv)
{
    OpenIpcConfig config;
    config.apfpv_channel = 0;
    config.apfpv_max_width_mhz = 60;
    config.apfpv_ssid = "";
    sanitizeOpenIpcConfig(config);
    CHECK_EQ(config.apfpv_channel, 1);
    CHECK_EQ(config.apfpv_max_width_mhz, 40);
    CHECK(config.apfpv_ssid == "OpenIPC");

    config.apfpv_channel = 300;
    config.apfpv_max_width_mhz = 10;
    config.apfpv_ssid = std::string(33, 'x');
    sanitizeOpenIpcConfig(config);
    CHECK_EQ(config.apfpv_channel, 177);
    CHECK_EQ(config.apfpv_max_width_mhz, 20);
    CHECK(config.apfpv_ssid == "OpenIPC");

    // Valid values stay.
    config.apfpv_channel = 157;
    config.apfpv_max_width_mhz = 80;
    config.apfpv_ssid = std::string(32, 'y');
    sanitizeOpenIpcConfig(config);
    CHECK_EQ(config.apfpv_channel, 157);
    CHECK_EQ(config.apfpv_max_width_mhz, 80);
    CHECK(config.apfpv_ssid == std::string(32, 'y'));
}

TEST(OpenIpcConfig, ResetLayoutRestoresDefaults)
{
    const OpenIpcConfig defaults;
    OpenIpcConfig config;
    for (OpenIpcOsdElementLayout& element : config.osd)
    {
        element.show = !element.show;
        element.x = 3;
        element.y = 4;
    }
    config.wifi_channel = 44;
    resetOpenIpcOsdLayout(config);
    for (int i = 0; i < static_cast<int>(OpenIpcOsdElement::Count); i++)
    {
        CHECK_EQ(config.osd[i].show, defaults.osd[i].show);
        CHECK_EQ(config.osd[i].x, defaults.osd[i].x);
        CHECK_EQ(config.osd[i].y, defaults.osd[i].y);
    }
    // Only the layout is reset.
    CHECK_EQ(config.wifi_channel, 44);
}

TEST(OpenIpcConfig, ElementNames)
{
    CHECK(std::strcmp(openIpcOsdElementName(OpenIpcOsdElement::FlightMode), "Flight Mode") == 0);
    CHECK(std::strcmp(openIpcOsdElementName(OpenIpcOsdElement::Message), "Message") == 0);
    CHECK(std::strcmp(openIpcOsdElementName(OpenIpcOsdElement::Count), "?") == 0);
    // Every element has a menu label.
    for (int i = 0; i < static_cast<int>(OpenIpcOsdElement::Count); i++)
    {
        CHECK(std::strlen(openIpcOsdElementName(static_cast<OpenIpcOsdElement>(i))) > 1);
    }
}
