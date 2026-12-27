#include "core/transport_kind.h"

namespace gs::core
{

//===================================================================================
//===================================================================================
// Parses a persisted integer transport identifier and falls back to the provided default.
TransportKind transportKindFromInt(int value, TransportKind fallback)
{
    switch (value)
    {
    case 0:
        return TransportKind::RawBroadcast;

    case 1:
        return TransportKind::APFPV;

    case 2:
        return TransportKind::TestTransport;

    case 3:
        return TransportKind::WifiChannelScan;

#if defined(GS_ENABLE_OPENIPC)
    case 4:
        return TransportKind::OpenIpcWfb;

    case 5:
        return TransportKind::OpenIpcApfpv;
#endif

#if defined(GS_ENABLE_SPECTRUM)
    case 6:
        return TransportKind::Spectrum;
#endif

#if defined(GS_ENABLE_ANALOG)
    case 7:
        return TransportKind::Analog;
#endif

#if defined(GS_ENABLE_AVATAR)
    case 8:
        return TransportKind::Avatar;
#endif

    default:
        return fallback;
    }
}

//===================================================================================
//===================================================================================
// Converts a transport kind to a stable persisted integer identifier.
int transportKindToInt(TransportKind kind)
{
    switch (kind)
    {
    case TransportKind::RawBroadcast:
        return 0;

    case TransportKind::APFPV:
        return 1;

    case TransportKind::TestTransport:
        return 2;

    case TransportKind::WifiChannelScan:
        return 3;

    case TransportKind::OpenIpcWfb:
        return 4;

    case TransportKind::OpenIpcApfpv:
        return 5;

    case TransportKind::Spectrum:
        return 6;

    case TransportKind::Analog:
        return 7;

    case TransportKind::Avatar:
        return 8;

    case TransportKind::Count:
        break;
    }

    return transportKindToInt(TransportKind::RawBroadcast);
}

//===================================================================================
//===================================================================================
// True for the OpenIPC camera modes, whose menu, OSD and recording are OpenIPC's.
bool isOpenIpcTransportKind(TransportKind kind)
{
    return kind == TransportKind::OpenIpcWfb || kind == TransportKind::OpenIpcApfpv;
}

//===================================================================================
//===================================================================================
// True for the modes that measure the band instead of receiving video.
bool isMeasurementTransportKind(TransportKind kind)
{
    return kind == TransportKind::WifiChannelScan || kind == TransportKind::Spectrum;
}

//===================================================================================
//===================================================================================
// True for the modes with a driver of their own for one USB adapter.
bool usesOwnAdapterTransport(TransportKind kind)
{
    return isMeasurementTransportKind(kind) || kind == TransportKind::Analog || kind == TransportKind::Avatar;
}

}
