// The platform side of the GS (settings file, serial port, renderer services, decoder)
// as far as the transports need it to link and run without a device.

#include "ISerialTelemetry.h"
#include "flight_osd.h"
#include "fontwalksnail.h"
#include "gs_camera_calibration_shared.h"
#include "gs_recordings_storage.h"
#include "gs_runtime_config.h"
#include "gs_runtime_osd_font_storage.h"
#include "gs_runtime_platform_services.h"
#include "gs_udp_broadcast.h"
#include "gs_video_stabilization_shared.h"
#include "linux_openipc_video_decoder.h"

namespace
{

//===================================================================================
//===================================================================================
// A telemetry port nothing is connected to.
class ClosedSerialTelemetry final : public ISerialTelemetry
{
public:
    bool init(const std::string&) override
    {
        return false;
    }
    bool isOpen() const override
    {
        return false;
    }
    int read(uint8_t*, size_t) override
    {
        return 0;
    }
    void write(const uint8_t*, size_t) override {}
};

ClosedSerialTelemetry s_closed_serial;

}

ISerialTelemetry* g_serialTelemetry = &s_closed_serial;
IGSUDPBroadcast* g_gsUDPBroadcast = nullptr;
IRuntimePlatformServices* s_RuntimePlatformServices = nullptr;
IOSDFontStorage* s_OSDFontStorage = nullptr;
RecordingsStorage* s_recordingsStorage = nullptr;
FlightOSD s_flightOSD;

// Telemetry sharing (BLE, UART settings) and drawing, which mode switches do not use.
void publishTelemetryLinkConfig() {}
void shareOutboundTelemetry(const uint8_t*, size_t) {}
FontWalksnail::FontWalksnail(const void*, size_t) {}
FontWalksnail::~FontWalksnail() = default;
void FontWalksnail::drawChar(uint16_t, int, int, int, int) {}

//===================================================================================
//===================================================================================
// No lens calibration runs.
bool gs::calibration::wantsLensCorrectionDisabled()
{
    return false;
}

void gs::stabilization::reset() {}

namespace gs::openipc
{

struct OpenIpcVideoDecoder::MppBackend
{
};

// No camera transmits in these tests, so the session's decoder never gets a picture.
OpenIpcVideoDecoder::OpenIpcVideoDecoder() = default;
OpenIpcVideoDecoder::~OpenIpcVideoDecoder() = default;
void OpenIpcVideoDecoder::attach() {}
void OpenIpcVideoDecoder::detach() {}
void OpenIpcVideoDecoder::submitAccessUnit(const AccessUnit&, const AccessUnitAssembler&) {}

//===================================================================================
//===================================================================================
// An idle decoder.
OpenIpcVideoDecoder::Stats OpenIpcVideoDecoder::stats() const
{
    return {};
}

}
