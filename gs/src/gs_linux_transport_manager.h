#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>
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
    // Call before init(): radios plugged into other ports later are used too. Without it only
    // the ports given to init() are, because the user named them.
    void takeNewRadios();
    bool switchTransport(gs::core::TransportKind kind) override;
    // Closes radios that were unplugged and opens those that came. Closes all while the reception is paused. Call it regularly, with
    // s_transport_mutex locked, from the thread that processes the active transport.
    void followRadios();
    void shutdown();
    void populateRadioOverlay(gs::imgui::TopOverlayData& input) const;
    void forwardTelemetry();
    // The last good picture again, false without one or in another mode.
    bool showLastAnalogPicture();

private:
    void followDevourerRadios();
    void followKernelRadios();
    void pauseRadios();
    void openRadios(const std::vector<std::string>& ports);
    bool prepareTransportSwitch(gs::core::TransportKind from, gs::core::TransportKind to) override;
    gs::core::ITransport& resolveTransport(gs::core::TransportKind kind) override;
    const gs::core::ITransport& resolveTransport(gs::core::TransportKind kind) const override;
    bool isTransportInitialized(gs::core::TransportKind kind) const override;
    void setTransportInitialized(gs::core::TransportKind kind, bool initialized) override;

    struct Impl;
    std::unique_ptr<Impl> m_impl;
    // Held while radios are opened or closed: exitApp() shuts down on the main thread while
    // the comms thread may be in followRadios(). Always taken after s_transport_mutex.
    std::mutex m_radios_mutex;
    bool m_shut_down = false;
};

LinuxTransportManager& getLinuxTransportManager();
