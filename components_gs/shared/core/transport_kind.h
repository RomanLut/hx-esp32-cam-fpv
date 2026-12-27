#pragma once

namespace gs::core
{

//===================================================================================
//===================================================================================
// Lists the runtime-selectable transport backends shared by Linux and Android GS.
enum class TransportKind
{
    RawBroadcast = 0,
    APFPV = 1,
    TestTransport = 2,
    WifiChannelScan = 3,
    // OpenIPC camera over wfb-ng on the USB monitor-mode adapters (GS_ENABLE_OPENIPC
    // builds only; other builds fall back to RawBroadcast when it is loaded).
    OpenIpcWfb = 4,
    // OpenIPC apfpv camera: the USB adapter joins the camera's open Wi-Fi access point
    // as a station (GS_ENABLE_OPENIPC builds only, same fallback as OpenIpcWfb).
    OpenIpcApfpv = 5,
    // Received power over a whole band, whatever the transmitter (GS_ENABLE_SPECTRUM builds
    // only).
    Spectrum = 6,
    // Analog video cameras (GS_ENABLE_ANALOG builds only).
    Analog = 7,
    // Walksnail Avatar video transmitters (GS_ENABLE_AVATAR builds only).
    Avatar = 8,
    Count = 9
};

//===================================================================================
//===================================================================================
// Parses a persisted integer transport identifier and falls back to the provided default.
TransportKind transportKindFromInt(int value, TransportKind fallback);

//===================================================================================
//===================================================================================
// Converts a transport kind to a stable persisted integer identifier.
int transportKindToInt(TransportKind kind);

//===================================================================================
//===================================================================================
// True for the OpenIPC camera modes, whose menu, OSD and recording are OpenIPC's.
bool isOpenIpcTransportKind(TransportKind kind);

//===================================================================================
//===================================================================================
// True for the modes that measure the band instead of receiving video. They fill the screen
// with their own graph and have no link.
bool isMeasurementTransportKind(TransportKind kind);

//===================================================================================
//===================================================================================
// True for the modes with a driver of their own for one USB adapter: the measurements, the
// analog video and Walksnail Avatar.
bool usesOwnAdapterTransport(TransportKind kind);

}
