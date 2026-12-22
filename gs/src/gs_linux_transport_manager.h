#pragma once

#include <memory>
#include "core/transport_manager_base.h"

namespace gs::imgui
{
struct TopOverlayData;
}

//===================================================================================
//===================================================================================
// Owns the Linux transports and hands the USB adapters to the active mode.
class LinuxTransportManager final : public gs::core::TransportManagerBase
{
public:
    LinuxTransportManager();
    ~LinuxTransportManager() override;
    bool switchTransport(gs::core::TransportKind kind) override;
    void shutdown();
    void populateRadioOverlay(gs::imgui::TopOverlayData& input) const;
    void forwardTelemetry();

private:
    bool prepareTransportSwitch(gs::core::TransportKind from, gs::core::TransportKind to) override;
    gs::core::ITransport& resolveTransport(gs::core::TransportKind kind) override;
    const gs::core::ITransport& resolveTransport(gs::core::TransportKind kind) const override;
    bool isTransportInitialized(gs::core::TransportKind kind) const override;
    void setTransportInitialized(gs::core::TransportKind kind, bool initialized) override;

    struct Impl;
    std::unique_ptr<Impl> m_impl;
    bool m_shut_down = false;
};

LinuxTransportManager& getLinuxTransportManager();
