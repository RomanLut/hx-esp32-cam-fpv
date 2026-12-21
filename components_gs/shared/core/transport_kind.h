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
    // as a station (GS_ENABLE_OPENIPC Android builds only, same fallback as OpenIpcWfb).
    OpenIpcApfpv = 5,
    Count = 6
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

}
