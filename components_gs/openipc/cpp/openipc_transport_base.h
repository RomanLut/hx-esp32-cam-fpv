#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "android_raw_broadcast_transport.h"
#include "core/transport_base.h"
#include "gs_openipc_config.h"
#include "openipc_camera_control.h"
#include "gs_runtime_platform_services.h"
#include "gs_recordings_storage.h"
#include "gs_top_overlay_shared.h"
#include "openipc_session.h"

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// What the OpenIPC transport modes (WFB-ng and APFPV) share: the OpenIpcSession on the
// camera's stream, MP4 recording of it, the OSD, the playback hand-off of the video
// surface, the GS-side lens profile and the status snapshot. The modes differ only in
// how the adapters reach the camera. Both use the USB adapters of the raw-broadcast
// transport (one devourer instance, one USB permission flow); the esp32 session packet
// interface (send/receive) is unused: OpenIPC video goes straight to the decoder and the
// renderer's external video surface.
class OpenIpcTransportBase : public gs::core::TransportBase,
                             public IOpenIpcControl,
                             public IExternalRecorder
{
public:
    explicit OpenIpcTransportBase(AndroidRawBroadcastTransport& raw);
    ~OpenIpcTransportBase() override;

    bool init(const gs::core::RXDescriptor& rx_descriptor,
              const gs::core::TXDescriptor& tx_descriptor) override;
    // The raw transport's descriptor: its init() names the adapters ("RTL USB Adapter N"),
    // and setTxInterface() accepts only those names. The descriptor stored by this class
    // has no names on Android and USB ports on Linux, so the TX Interface menu built from
    // it offered only "auto" or names that select nothing.
    const gs::core::RXDescriptor& getRXDescriptor() const override
    {
        return m_raw.getRXDescriptor();
    }
    bool usesChannelSearch() const override
    {
        return false;
    }
    bool supportsMenuSearchOrConnect() const override
    {
        return true;
    }
    bool supportsApfpvInterfaceSelection() const override
    {
        return false;
    }
    bool supportsNetworkInterfaceStatus() const override
    {
        return false;
    }
    std::vector<std::string> copyInterfaceStatusLines() const override;
    std::vector<std::string> copyInterfaceModels() const override
    {
        return m_raw.copyInterfaceModels();
    }

    // UI-thread tick: adapter statistics, recording state, playback hand-off, the OSD
    // grid and the status snapshot.
    void process() override;

    void send(const void* data, size_t size, bool flush) override;
    bool receive(void* data, size_t& size, bool& restoredByFEC) override;
    void setTxInterface(const std::string& interface) override;
    size_t get_data_rate() const override;
    void contributeGroundStats(GSStats& stats) override;

    // Applies s_openipcConfig changes made in the menu.
    virtual void applyConfig() = 0;
    // Whether the mode sends GS telemetry (UART, HXRC, BLE share) to the camera.
    virtual bool telemetryUplinkSupported() const = 0;
    // Runtime thread: passes GS telemetry bytes on to the camera.
    void sendTelemetryUplink(const uint8_t* data, size_t size);
    // Status chips for the top overlay.
    virtual std::vector<gs::imgui::ExternalLinkChip> overlayChips() const = 0;

    OpenIpcSession& session()
    {
        return m_session;
    }
    bool isActive() const
    {
        return m_active;
    }
    float videoQuality() const
    {
        return m_video_quality;
    }

    // IOpenIpcControl (shared menu).
    void applyOpenIpcConfig() override
    {
        applyConfig();
    }
    void applyOpenIpcOsdConfig() override;
    void setOpenIpcOsdPreview(bool preview) override;
    bool isOpenIpcSearching() const override
    {
        return m_searching;
    }
    std::string openIpcSearchResult() const override
    {
        return m_search_result;
    }
    std::string openIpcTelemetryProtocol() const override;
    OpenIpcTelemetryCounters openIpcTelemetryCounters() const override;
    // The mode's rows (openIpcStatsRows) and the graphs' history.
    OpenIpcStats openIpcStats() const override;
    uint64_t openIpcDecodedFrames() const override;
    // Camera settings: unsupported unless the mode overrides them (WFB-ng and APFPV do).
    void loadOpenIpcCameraSettings(const std::vector<std::string>& /* passwords */) override
    {
    }
    void tryOpenIpcCameraPassword(const std::string& /* password */) override
    {
    }
    void applyOpenIpcCameraSetting(OpenIpcCameraSetting /* setting */, const std::string& /* value */) override
    {
    }
    OpenIpcCameraSettings openIpcCameraSettings() const override
    {
        return {};
    }

    // IExternalRecorder: the GS record toggle records the received stream as MP4.
    const char* recordingExtension() const override
    {
        return "mp4";
    }
    bool startExternalRecording(const std::string& path) override;
    void stopExternalRecording() override;
    bool isExternalRecording() const override;

protected:
    // Shared part of activate(), after the adapters are set up for the mode: starts the
    // session, the OSD, the lens profile and the recorder hook.
    void activateSession(const OpenIpcSession::Config& config, OpenIpcSession::InjectFrame inject);
    // Shared part of deactivate() before the adapters stop: ends a recording.
    void beginDeactivate();
    // Stops the session after the adapters stopped feeding it.
    void endDeactivate();
    // True when no decoded picture arrived for a while (the "no video" banner).
    bool videoMissing() const;
    // Rows of the Statistics overlay for the mode (link, adapters, counters); built from
    // the helpers below.
    virtual std::vector<OpenIpcStatsRow> openIpcStatsRows() const = 0;
    // Graphs of the Statistics overlay for the mode, from m_history. The default is the
    // WFB-ng set: bitrate, decoded fps, packets, FEC fixed, lost.
    virtual std::vector<OpenIpcStatsGraph> openIpcStatsGraphs() const;
    // The last per-second value of one graph's history.
    static int lastValue(const Stats& values);

    //===================================================================================
    //===================================================================================
    // Last minute of per-second values behind the graphs, each capped at 255.
    struct StatsHistory
    {
        // Video bitrate in 0.25 Mbit/s steps.
        Stats bitrate_quarter_mbit;
        // Video packets received, in tens.
        Stats packets_tens;
        // Video packets restored by FEC.
        Stats fec_fixed;
        // Video packets lost (FEC could not restore them, or RTP gaps without FEC).
        Stats lost;
        // Decoded frames.
        Stats fps;
        // Frames shown by the renderer (0 where the platform does not count them).
        Stats shown_fps;
        // RSSI + 100 (0 = -100 dBm or no signal).
        Stats rssi_plus_100;
        // Longest render-loop frame interval, in ms.
        Stats max_frame_interval_ms;
    };
    StatsHistory m_history;
    // The latest render-side facts, refreshed with the history once per second.
    RuntimeVideoPipelineInfo m_pipeline;
    // "Adapters: 2", the short link line of the menus (RSSI is on the top line).
    std::string adapterStatusLine() const;
    // Video format, frame rate, bitrate and decoder rows.
    void appendVideoStatsRows(std::vector<OpenIpcStatsRow>& rows) const;
    // Telemetry protocol and byte counter rows.
    void appendTelemetryStatsRows(std::vector<OpenIpcStatsRow>& rows) const;
    // Chips shared by both modes after the mode-specific ones (bitrate, format, fps).
    void appendVideoChips(std::vector<gs::imgui::ExternalLinkChip>& chips) const;
    // The mode's camera control (temperature reads, camera settings); nullptr if none.
    virtual OpenIpcCameraControl* cameraControl() const
    {
        return nullptr;
    }
    // Camera chip temperature in C, 0 when unknown.
    int cameraTemperature() const;
    // "Air:NNC" from kAirTemperatureChipC and "OVERHEAT!" from kAirOverheatC, as the
    // esp32 mode shows its air unit's temperature (last chips of the line).
    void appendCameraTemperatureChips(std::vector<gs::imgui::ExternalLinkChip>& chips) const;
    // The camera temperature row of the Statistics overlay.
    void appendCameraTemperatureRow(std::vector<OpenIpcStatsRow>& rows) const;

    AndroidRawBroadcastTransport& m_raw;
    OpenIpcSession m_session;
    bool m_active = false;
    OpenIpcSession::Status m_status;
    bool m_searching = false;
    std::string m_search_result;

private:
    // Stops the recorder if needed and finalizes an open MediaStore entry (once).
    void finishRecordingLocked();
    // Publishes the finished file of a running recording and opens its next one.
    void continueRecordingLocked();

    // Steady-clock epoch, not time_point::min(): now - min() overflows.
    Clock::time_point m_last_status_tp = {};
    uint64_t m_last_video_packets = 0;
    uint64_t m_last_video_lost = 0;
    float m_video_quality = 0.0f;
    // Per-second history of the Statistics overlay graphs, and the counters of the last
    // sample ({} until the first status of the session).
    void sampleStatsHistory(Clock::time_point now);
    Clock::time_point m_history_tp = {};
    uint64_t m_history_packets = 0;
    uint64_t m_history_fec_fixed = 0;
    uint64_t m_history_lost = 0;
    bool m_osd_visible = false;
    // Layout preview of the Mavlink Elements pages (set by the menu, read by process()).
    std::atomic<bool> m_osd_preview{false};
    // The MediaStore entry of the current recording is open (created, not yet
    // finalized). Kept apart from the recorder, which can close its file by itself.
    std::mutex m_recording_mutex;
    bool m_recording_transaction = false;
    // First file of the recording and the number of its files so far.
    std::string m_recording_path;
    int m_recording_files = 0;
    bool m_live_suspended_for_playback = false;
};

}
