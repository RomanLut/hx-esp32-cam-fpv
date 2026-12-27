#include "android_transport_manager.h"

//===================================================================================
//===================================================================================
// Returns the concrete Android APFPV transport for bridge-specific state injection.
AndroidAPFPVTransport& AndroidTransportManager::apfpvTransport()
{
    return m_apfpv_transport;
}

//===================================================================================
//===================================================================================
// Returns the concrete Android APFPV transport for read-only bridge state access.
const AndroidAPFPVTransport& AndroidTransportManager::apfpvTransport() const
{
    return m_apfpv_transport;
}

//===================================================================================
//===================================================================================
// Returns the concrete Android raw-broadcast transport for USB adapter control.
AndroidRawBroadcastTransport& AndroidTransportManager::rawBroadcastTransport()
{
    return m_raw_broadcast_transport;
}

//===================================================================================
//===================================================================================
// Returns the concrete Android raw-broadcast transport for read-only state access.
const AndroidRawBroadcastTransport& AndroidTransportManager::rawBroadcastTransport() const
{
    return m_raw_broadcast_transport;
}

//===================================================================================
//===================================================================================
// Resolves the transport instance that should back a given transport kind on Android.
gs::core::ITransport& AndroidTransportManager::resolveTransport(gs::core::TransportKind kind)
{
    switch (kind)
    {
    case gs::core::TransportKind::RawBroadcast:
        return m_raw_broadcast_transport;

    case gs::core::TransportKind::APFPV:
        return m_apfpv_transport;

    case gs::core::TransportKind::TestTransport:
        return m_test_transport;

    case gs::core::TransportKind::WifiChannelScan:
        return m_wifi_scan_transport;

    case gs::core::TransportKind::Spectrum:
        return m_spectrum_transport;

    case gs::core::TransportKind::Analog:
        return m_analog_transport;

    case gs::core::TransportKind::Avatar:
#if defined(GS_ENABLE_AVATAR)
        return m_avatar_transport;
#else
        return m_raw_broadcast_transport;
#endif

    case gs::core::TransportKind::OpenIpcWfb:
#if defined(GS_ENABLE_OPENIPC)
        return m_openipc_wfb_transport;
#else
        return m_raw_broadcast_transport;
#endif

    case gs::core::TransportKind::OpenIpcApfpv:
#if defined(GS_ENABLE_OPENIPC)
        return m_openipc_apfpv_transport;
#else
        return m_raw_broadcast_transport;
#endif

    case gs::core::TransportKind::Count:
        break;
    }

    return m_apfpv_transport;
}

//===================================================================================
//===================================================================================
// Reports whether the resolved Android transport kind has already been initialized.
bool AndroidTransportManager::isTransportInitialized(gs::core::TransportKind kind) const
{
    switch (kind)
    {
    case gs::core::TransportKind::RawBroadcast:
        return m_raw_broadcast_transport_initialized;

    case gs::core::TransportKind::APFPV:
        return m_apfpv_initialized;

    case gs::core::TransportKind::TestTransport:
        return m_test_transport_initialized;

    case gs::core::TransportKind::WifiChannelScan:
        return m_wifi_scan_transport_initialized;

    case gs::core::TransportKind::Spectrum:
        return m_spectrum_transport_initialized;

    case gs::core::TransportKind::Analog:
        return m_analog_transport_initialized;

    case gs::core::TransportKind::Avatar:
#if defined(GS_ENABLE_AVATAR)
        return m_avatar_transport_initialized;
#else
        return m_raw_broadcast_transport_initialized;
#endif

    case gs::core::TransportKind::OpenIpcWfb:
#if defined(GS_ENABLE_OPENIPC)
        return m_openipc_wfb_transport_initialized;
#else
        return m_raw_broadcast_transport_initialized;
#endif

    case gs::core::TransportKind::OpenIpcApfpv:
#if defined(GS_ENABLE_OPENIPC)
        return m_openipc_apfpv_transport_initialized;
#else
        return m_raw_broadcast_transport_initialized;
#endif

    case gs::core::TransportKind::Count:
        break;
    }

    return false;
}

//===================================================================================
//===================================================================================
// Marks whether the resolved Android transport kind has been initialized.
void AndroidTransportManager::setTransportInitialized(gs::core::TransportKind kind, bool initialized)
{
    switch (kind)
    {
    case gs::core::TransportKind::RawBroadcast:
        m_raw_broadcast_transport_initialized = initialized;
        break;

    case gs::core::TransportKind::APFPV:
        m_apfpv_initialized = initialized;
        break;

    case gs::core::TransportKind::TestTransport:
        m_test_transport_initialized = initialized;
        break;

    case gs::core::TransportKind::WifiChannelScan:
        m_wifi_scan_transport_initialized = initialized;
        break;

    case gs::core::TransportKind::Spectrum:
        m_spectrum_transport_initialized = initialized;
        break;

    case gs::core::TransportKind::Analog:
        m_analog_transport_initialized = initialized;
        break;

    case gs::core::TransportKind::Avatar:
#if defined(GS_ENABLE_AVATAR)
        m_avatar_transport_initialized = initialized;
#else
        m_raw_broadcast_transport_initialized = initialized;
#endif
        break;

    case gs::core::TransportKind::OpenIpcWfb:
#if defined(GS_ENABLE_OPENIPC)
        m_openipc_wfb_transport_initialized = initialized;
#else
        m_raw_broadcast_transport_initialized = initialized;
#endif
        break;

    case gs::core::TransportKind::OpenIpcApfpv:
#if defined(GS_ENABLE_OPENIPC)
        m_openipc_apfpv_transport_initialized = initialized;
#else
        m_raw_broadcast_transport_initialized = initialized;
#endif
        break;

    case gs::core::TransportKind::Count:
        break;
    }
}

//===================================================================================
//===================================================================================
// Resolves the transport instance that should back a given transport kind on Android.
const gs::core::ITransport& AndroidTransportManager::resolveTransport(gs::core::TransportKind kind) const
{
    switch (kind)
    {
    case gs::core::TransportKind::RawBroadcast:
        return m_raw_broadcast_transport;

    case gs::core::TransportKind::APFPV:
        return m_apfpv_transport;

    case gs::core::TransportKind::TestTransport:
        return m_test_transport;

    case gs::core::TransportKind::WifiChannelScan:
        return m_wifi_scan_transport;

    case gs::core::TransportKind::Spectrum:
        return m_spectrum_transport;

    case gs::core::TransportKind::Analog:
        return m_analog_transport;

    case gs::core::TransportKind::Avatar:
#if defined(GS_ENABLE_AVATAR)
        return m_avatar_transport;
#else
        return m_raw_broadcast_transport;
#endif

    case gs::core::TransportKind::OpenIpcWfb:
#if defined(GS_ENABLE_OPENIPC)
        return m_openipc_wfb_transport;
#else
        return m_raw_broadcast_transport;
#endif

    case gs::core::TransportKind::OpenIpcApfpv:
#if defined(GS_ENABLE_OPENIPC)
        return m_openipc_apfpv_transport;
#else
        return m_raw_broadcast_transport;
#endif

    case gs::core::TransportKind::Count:
        break;
    }

    return m_apfpv_transport;
}

//===================================================================================
//===================================================================================
// Returns the analog video transport for the native bridge (picture, overlay).
AndroidAnalogTransport& AndroidTransportManager::analogTransport()
{
    return m_analog_transport;
}

//===================================================================================
//===================================================================================
// Returns the active transport with a USB adapter of its own, nullptr in other modes.
AndroidWifiScanTransport* AndroidTransportManager::activeMeasurementTransport()
{
    switch (activeKind())
    {
    case gs::core::TransportKind::WifiChannelScan:
        return &m_wifi_scan_transport;

    case gs::core::TransportKind::Spectrum:
        return &m_spectrum_transport;

    case gs::core::TransportKind::Analog:
        return &m_analog_transport;

#if defined(GS_ENABLE_AVATAR)
    case gs::core::TransportKind::Avatar:
        return &m_avatar_transport;
#endif

    default:
        return nullptr;
    }
}

//===================================================================================
//===================================================================================
// The adapter may still belong to the mode that was left.
void AndroidTransportManager::stopMeasurementUsbAdapter()
{
    m_wifi_scan_transport.stopUsbAdapter();
    m_spectrum_transport.stopUsbAdapter();
    m_analog_transport.stopUsbAdapter();
#if defined(GS_ENABLE_AVATAR)
    m_avatar_transport.stopUsbAdapter();
#endif
}

#if defined(GS_ENABLE_OPENIPC)
//===================================================================================
//===================================================================================
// Returns the OpenIPC WFB-ng transport for the native bridge (overlay, recording, key).
gs::openipc::OpenIpcWfbTransport& AndroidTransportManager::openIpcWfbTransport()
{
    return m_openipc_wfb_transport;
}

//===================================================================================
//===================================================================================
// Returns the active OpenIPC transport, nullptr when an esp32 mode is active.
const gs::openipc::OpenIpcTransportBase* AndroidTransportManager::activeOpenIpcTransport() const
{
    switch (activeKind())
    {
    case gs::core::TransportKind::OpenIpcWfb:
        return &m_openipc_wfb_transport;

    case gs::core::TransportKind::OpenIpcApfpv:
        return &m_openipc_apfpv_transport;

    default:
        return nullptr;
    }
}

//===================================================================================
//===================================================================================
// The active OpenIPC transport for sending (telemetry uplink), nullptr in other modes.
gs::openipc::OpenIpcTransportBase* AndroidTransportManager::activeOpenIpcTransport()
{
    const AndroidTransportManager& self = *this;
    return const_cast<gs::openipc::OpenIpcTransportBase*>(self.activeOpenIpcTransport());
}
#endif
