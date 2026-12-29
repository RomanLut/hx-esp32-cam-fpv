#pragma once

#include "openipc_wfb_key.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "openipc_camera_control.h"
#include "openipc_transport_base.h"
#include "openipc_tunnel_tcp.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// "OpenIPC WFB-ng" transport mode: switches the raw-broadcast transport's adapters to
// the wfb-ng frame mode and runs the OpenIpcSession on the frames.
//
// Switching modes: the raw transport's deactivate() stops its adapters for good (devourer
// cannot restart an RX loop), so the native adapter count drops to 0 and the Kotlin USB
// controller reopens the adapters within its poll period, now in the new frame mode.
class OpenIpcWfbTransport final : public OpenIpcTransportBase
{
public:
    explicit OpenIpcWfbTransport(AndroidRawBroadcastTransport& raw);
    ~OpenIpcWfbTransport() override;

    static void setKeyPaths(WfbKeyFiles paths);
    void process() override;
    bool usesCustomWfbKey() const override;
    std::string wfbKeyMessage() const override;
    void importWfbKey() override;
    void restoreWfbKey() override;

    void activate() override;
    void deactivate() override;
    bool requestImmediateReconnect() override;

    void beginMenuSearchOrConnect() override;
    bool advanceMenuSearchOrConnect() override;
    void cancelMenuSearchOrConnect() override;

    void setChannel(int ch) override;
    void setTxPower(const gs::core::TxPowers& powers) override;
    int get_input_dBm() const override;
    std::string getTransportMessage() const override;

    // Applies s_openipcConfig changes made in the menu (channel, width, link settings).
    void applyConfig() override;
    // GS telemetry goes to the camera's wfb_rx on radio port 0x90.
    bool telemetryUplinkSupported() const override
    {
        return true;
    }

    // Channel search state for the Search & Connect menu.
    bool isSearching() const
    {
        return m_searching;
    }
    int searchChannel() const;
    // Result text of the last search ("Found on channel 161", ...), empty before one.
    const std::string& searchResult() const
    {
        return m_search_result;
    }

    // IOpenIpcControl (shared menu).
    int openIpcSearchChannel() const override
    {
        return searchChannel();
    }
    std::string openIpcSearchProgress() const override;
    std::vector<std::string> openIpcStatusLines() const override;
    std::string openIpcCameraKey() const override;
    bool requestOpenIpcCameraChannel(int channel) override;
    // Camera video settings through majestic's web API over the wfb-ng tunnel.
    void loadOpenIpcCameraSettings(const std::vector<std::string>& passwords) override;
    void tryOpenIpcCameraPassword(const std::string& password) override;
    void applyOpenIpcCameraSetting(OpenIpcCameraSetting setting, const std::string& value) override;
    void loadOpenIpcCameraRadio() override;
    void restartOpenIpcCamera() override;
    OpenIpcCameraSettings openIpcCameraSettings() const override;

    std::vector<gs::imgui::ExternalLinkChip> overlayChips() const override;

protected:
    std::vector<OpenIpcStatsRow> openIpcStatsRows() const override;
    OpenIpcCameraControl* cameraControl() const override
    {
        return m_camera_control.get();
    }

private:
    void startWfbSession();
    void applyKeyChange(std::string error);
    WfbKeyFiles m_keys;
    std::future<WfbKeyInput> m_key_input;
    std::string m_key_message;
    bool m_custom_key = false;

    OpenIpcSession::Config sessionConfig() const;
    void tuneSearchChannel(Clock::time_point now);

    int m_search_index = 0;
    int m_search_steps = 0;
    // Retune request of the current search channel, and when an adapter had applied it
    // (the dwell runs from there; {} while the retune is pending).
    Clock::time_point m_search_tp = {};
    Clock::time_point m_search_applied_tp = {};
    int m_search_foreign_channel = 0;
    // TCP to the camera's web server over the tunnel. Shared with the session's
    // tunnel_in callback, which the session may still call while this object goes away.
    std::shared_ptr<TunnelTcpClient> m_tunnel_tcp;
    // Destroyed before m_tunnel_tcp: its worker uses the client.
    std::unique_ptr<OpenIpcCameraControl> m_camera_control;
    // Link id the camera settings belong to (another link id is another camera).
    uint32_t m_camera_link_id = 0;
};

}
