#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "openipc_camera_control.h"
#include "openipc_transport_base.h"

class StaLink;
struct StaConfig;
struct Packet;

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// "OpenIPC APFPV" transport mode: the selected USB adapter joins the OpenIPC apfpv camera's
// open Wi-Fi access point as a regular station (PixelPilot's StaLink on devourer), with a
// static IP. The camera pushes its RTP video (and telemetry) there by UDP; StaLink hands
// the datagrams to two loopback sockets of this transport, which feed the OpenIpcSession
// (UDP source). Camera control goes over the same link: air_man_ap's set_ap_channel for
// the Channel menu, majestic's /request/idr for key frames (after each (re)association,
// the end of a dropout, and the start of a recording), and majestic's settings API for
// the camera's video settings.
//
// The camera needs PixelPilot's tools/apfpv-open-static-cam.sh once (open network, no
// DHCP). Other adapters stay idle: one association per access point.
class OpenIpcApfpvTransport final : public OpenIpcTransportBase
{
public:
    explicit OpenIpcApfpvTransport(AndroidRawBroadcastTransport& raw);
    ~OpenIpcApfpvTransport() override;

    void activate() override;
    void deactivate() override;
    bool requestImmediateReconnect() override;
    void process() override;

    void beginMenuSearchOrConnect() override;
    bool advanceMenuSearchOrConnect() override;
    void cancelMenuSearchOrConnect() override;

    void setChannel(int ch) override;
    void setTxPower(const gs::core::TxPowers& powers) override;
    size_t get_data_rate() const override;
    int get_input_dBm() const override;
    std::string getTransportMessage() const override;

    // Applies s_openipcConfig changes made in the menu (TX power, width, search scope).
    void applyConfig() override;
    // The uplink to the camera's telemetry port is not implemented for APFPV yet.
    bool telemetryUplinkSupported() const override
    {
        return false;
    }

    // IOpenIpcControl (shared menu).
    int openIpcSearchChannel() const override;
    std::string openIpcSearchProgress() const override;
    std::vector<std::string> openIpcStatusLines() const override;
    std::string openIpcCameraKey() const override;
    bool requestOpenIpcCameraChannel(int channel) override;
    // Camera video settings through majestic's web API over the station's TCP client.
    void loadOpenIpcCameraSettings(const std::vector<std::string>& passwords) override;
    void tryOpenIpcCameraPassword(const std::string& password) override;
    void applyOpenIpcCameraSetting(OpenIpcCameraSetting setting, const std::string& value) override;
    OpenIpcCameraSettings openIpcCameraSettings() const override;

    std::vector<gs::imgui::ExternalLinkChip> overlayChips() const override;

protected:
    std::vector<OpenIpcStatsRow> openIpcStatsRows() const override;
    std::vector<OpenIpcStatsGraph> openIpcStatsGraphs() const override;
    OpenIpcCameraControl* cameraControl() const override
    {
        return m_camera_control.get();
    }

private:
    // The camera's reply to the last command, empty before one.
    std::string commandResult() const;

    //===================================================================================
    //===================================================================================
    // A blocking request to the camera, run on the command thread.
    struct CameraCommand
    {
        //===================================================================================
        //===================================================================================
        // What to ask.
        enum class Kind
        {
            Keyframe,
            SetChannel,
        };
        Kind kind = Kind::Keyframe;
        int channel = 0;
    };

    // StationRunner: runs on an adapter's RX thread until the adapter stops.
    bool runStation(int slot, IRadio& device, devourer::ChipGeneration generation, const std::atomic<bool>& should_stop);
    std::string missingAdapterMessage() const;
    // Every frame the station's adapter receives (RX thread).
    void onStationRx(const Packet& packet);
    // Builds the station settings from s_openipcConfig (generates the MAC once).
    std::unique_ptr<StaConfig> buildStationConfig(bool full_scan);
    // Replaces the running station (if any) with one using config (m_restart_mutex held).
    void startStationLocked(const StaConfig& config);
    // Restarts the running station when the settings it was built from changed.
    void restartStationIfChanged(bool full_scan);
    std::shared_ptr<StaLink> station() const;

    bool openSockets();
    void closeSockets();
    void receiveLoop();
    void postCommand(const CameraCommand& command);
    void commandLoop();
    bool runCameraCommand(const CameraCommand& command);

    // Serializes station (re)starts with the runner's exit, so a station is never built
    // on a device whose adapter is being torn down. Taken before m_rx_mutex.
    std::mutex m_restart_mutex;
    // Guards the running station, the device it runs on and the settings it was built
    // from. Held only briefly: StaLink calls (onRx, stop) run outside it.
    mutable std::mutex m_rx_mutex;
    std::shared_ptr<StaLink> m_station;
    int m_requested_slot = 1;
    int m_station_slot = 0;
    IRadio* m_station_device = nullptr;
    devourer::ChipGeneration m_station_generation = devourer::ChipGeneration::Unknown;
    std::unique_ptr<StaConfig> m_station_config;
    std::condition_variable m_station_exit_cv;

    // Loopback sockets the station forwards the camera's video and telemetry to.
    int m_video_socket = -1;
    int m_telemetry_socket = -1;
    uint16_t m_video_port = 0;
    uint16_t m_telemetry_port = 0;
    std::atomic<bool> m_udp_stop = {false};
    std::thread m_udp_thread;
    std::atomic<uint64_t> m_udp_bytes = {0};

    std::mutex m_command_mutex;
    std::condition_variable m_command_cv;
    std::deque<CameraCommand> m_commands;
    bool m_command_stop = false;
    std::thread m_command_thread;
    // Last camera reply for the Link menu ("Channel 161: OK", ...).
    mutable std::mutex m_command_result_mutex;
    std::string m_command_result;

    // Signal of the camera's frames to us (RX thread), with the time it was taken.
    std::atomic<int> m_rssi_dbm = {0};
    std::atomic<int64_t> m_rssi_ms = {0};
    // Sum and count of those signals since the last second ended (RX thread), and their
    // average over that second (UI thread, 0 without frames): what the GS shows, since
    // single frames jump by several dB.
    std::atomic<int64_t> m_rssi_sum = {0};
    std::atomic<uint32_t> m_rssi_count = {0};
    std::atomic<int> m_rssi_average_dbm = {0};
    // The access point's BSSID, learned from its data frames to us (RX thread).
    mutable std::mutex m_bssid_mutex;
    std::array<uint8_t, 6> m_bssid = {};
    bool m_bssid_known = false;

    // UI-thread snapshot of the station.
    std::string m_station_status;
    // StaLink::State of the running station (kept as int: StaLink is only declared here).
    int m_station_state = 0;
    //===================================================================================
    //===================================================================================
    // The station's counters of the last second (StaLink::takeStats), per second.
    struct StationRates
    {
        uint32_t rx_data = 0;
        uint32_t rx_udp = 0;
        uint32_t rx_dropped = 0;
        uint32_t tx_frames = 0;
    };
    StationRates m_station_rates = {};
    int m_connected_channel = 0;
    uint32_t m_last_recoveries = 0;
    std::string m_camera_key;
    size_t m_data_rate = 0;
    // Camera video settings; its worker sends through the station (station()).
    std::unique_ptr<OpenIpcCameraControl> m_camera_control;
    uint64_t m_last_udp_bytes = 0;
    Clock::time_point m_last_rate_tp = {};
    Clock::time_point m_search_started_tp = {};
};

}
