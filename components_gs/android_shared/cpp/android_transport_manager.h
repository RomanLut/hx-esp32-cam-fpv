#pragma once

#include "android_analog_transport.h"
#include "android_apfpv_transport.h"
#include "android_raw_broadcast_transport.h"
#include "android_spectrum_transport.h"
#include "android_wifi_scan_transport.h"
#include "core/transport_manager_base.h"
#include "gs_test_transport.h"
#if defined(GS_ENABLE_AVATAR)
#include "android_avatar_transport.h"
#endif
#if defined(GS_ENABLE_OPENIPC)
#include "openipc_apfpv_transport.h"
#include "openipc_wfb_transport.h"
#endif

//===================================================================================
//===================================================================================
// Owns Android transport implementations and switches the active runtime transport at runtime.
class AndroidTransportManager final : public gs::core::TransportManagerBase
{
public:
    AndroidAPFPVTransport& apfpvTransport();
    const AndroidAPFPVTransport& apfpvTransport() const;

    AndroidRawBroadcastTransport& rawBroadcastTransport();
    const AndroidRawBroadcastTransport& rawBroadcastTransport() const;

    AndroidAnalogTransport& analogTransport();
#if defined(GS_ENABLE_AVATAR)
    const AndroidAvatarTransport& avatarTransport() const { return m_avatar_transport; }
#endif
    // The active transport with a USB adapter of its own (usesOwnAdapterTransport()), nullptr in
    // other modes.
    AndroidWifiScanTransport* activeMeasurementTransport();
    void stopMeasurementUsbAdapter();

#if defined(GS_ENABLE_OPENIPC)
    gs::openipc::OpenIpcWfbTransport& openIpcWfbTransport();
    // The active OpenIPC transport (overlay chips, video quality), nullptr in other modes.
    const gs::openipc::OpenIpcTransportBase* activeOpenIpcTransport() const;
    gs::openipc::OpenIpcTransportBase* activeOpenIpcTransport();
#endif

private:
    gs::core::ITransport& resolveTransport(gs::core::TransportKind kind) override;
    const gs::core::ITransport& resolveTransport(gs::core::TransportKind kind) const override;
    bool isTransportInitialized(gs::core::TransportKind kind) const override;
    void setTransportInitialized(gs::core::TransportKind kind, bool initialized) override;

    AndroidAPFPVTransport         m_apfpv_transport;
    AndroidRawBroadcastTransport  m_raw_broadcast_transport;
    GSTestTransport               m_test_transport;
    AndroidWifiScanTransport      m_wifi_scan_transport;
    AndroidSpectrumTransport      m_spectrum_transport;
    AndroidAnalogTransport        m_analog_transport;
#if defined(GS_ENABLE_AVATAR)
    AndroidAvatarTransport        m_avatar_transport;
    bool m_avatar_transport_initialized = false;
#endif
#if defined(GS_ENABLE_OPENIPC)
    // Declared after the raw transport it shares the adapters with, so it is destroyed
    // first (its session stops before the adapters go away).
    gs::openipc::OpenIpcWfbTransport m_openipc_wfb_transport{m_raw_broadcast_transport};
    gs::openipc::OpenIpcApfpvTransport m_openipc_apfpv_transport{m_raw_broadcast_transport};
    bool m_openipc_wfb_transport_initialized = false;
    bool m_openipc_apfpv_transport_initialized = false;
#endif
    bool m_apfpv_initialized               = false;
    bool m_raw_broadcast_transport_initialized = false;
    bool m_test_transport_initialized      = false;
    bool m_wifi_scan_transport_initialized = false;
    bool m_spectrum_transport_initialized = false;
    bool m_analog_transport_initialized = false;
};
