#include "openipc_transport_base.h"

#include <algorithm>
#include <cstdio>

#include "Log.h"
#include "flight_osd.h"
#include "gs_lens_correction_shared.h"
#include "ISerialTelemetry.h"
#include "gs_playback_manager.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_runtime_platform_services.h"
#include "gs_shared_runtime.h"
#include "openipc_telemetry.h"

#ifdef __ANDROID__
// Implemented in android_gs_native_bridge.cpp: MediaStore recording file descriptors.
int createRecordingFdFromNative(const std::string& path);
void finalizeRecordingFdFromNative();
#else
#include <fcntl.h>
#endif

namespace gs::openipc
{

namespace
{

constexpr auto kStatusPeriod = std::chrono::milliseconds(250);
// Camera chip (SigmaStar SoC) temperatures that show the top-line chips. Chosen below
// typical SoC junction limits (~105-125 C); a camera without enough cooling drops its
// video long before it reports a fault.
constexpr int kAirTemperatureChipC = 85;
constexpr int kAirOverheatC = 100;
// No decoded picture for this long: show the "no video" banner.
constexpr int64_t kNoVideoBannerMs = 1500;

//===================================================================================
//===================================================================================
// Milliseconds of the steady clock (OpenIpcSession::Status::last_video_ms time base).
int64_t steadyNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

//===================================================================================
//===================================================================================
// Creates a recording file (a MediaStore entry on Android); -1 on failure. Readable too:
// the recorder reads the header back to write the duration into it.
int createRecordingFile(const std::string& path)
{
#ifdef __ANDROID__
    return createRecordingFdFromNative(path);
#else
    return open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
#endif
}

//===================================================================================
//===================================================================================
// Publishes the file that createRecordingFile() created last.
void publishRecordingFile()
{
#ifdef __ANDROID__
    finalizeRecordingFdFromNative();
#endif
}

//===================================================================================
//===================================================================================
// Tells the user that a recording ended by itself.
void reportRecordingEnded(const char* reason)
{
    if (s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->reportRecordingFailure(reason);
    }
}

}

//===================================================================================
//===================================================================================
// Binds the transport to the shared raw-broadcast adapters. The last constructed
// OpenIPC transport answers the menu until one is activated.
OpenIpcTransportBase::OpenIpcTransportBase(AndroidRawBroadcastTransport& raw)
    : m_raw(raw)
{
    s_openipcControl = this;
}

//===================================================================================
//===================================================================================
// Finalizes a recording and stops the session before the raw transport goes away (the
// mode's own destructor has already detached it from the adapters).
OpenIpcTransportBase::~OpenIpcTransportBase()
{
    if (s_openipcControl == this)
    {
        s_openipcControl = nullptr;
    }
    if (m_active && s_recordingsStorage != nullptr)
    {
        // The recordings storage outlives the native handle: finalize a running MP4
        // recording and drop the pointer to this transport (as deactivate() does).
        s_recordingsStorage->setExternalRecorder(nullptr);
    }
    {
        std::lock_guard<std::mutex> lock(m_recording_mutex);
        finishRecordingLocked();
    }
    m_active = false;
    m_session.stop();
}

//===================================================================================
//===================================================================================
// Initializes the shared raw transport (driver wrapper and TX state).
bool OpenIpcTransportBase::init(const gs::core::RXDescriptor& rx_descriptor,
                                const gs::core::TXDescriptor& tx_descriptor)
{
    storeDescriptors(rx_descriptor, tx_descriptor);
    return m_raw.init(rx_descriptor, tx_descriptor);
}

//===================================================================================
//===================================================================================
// Starts the session on the camera's stream once the mode has set up the adapters.
void OpenIpcTransportBase::activateSession(const OpenIpcSession::Config& config, OpenIpcSession::InjectFrame inject)
{
    s_openipcControl = this;
    // A recording that is still playing keeps the video surface: the new session's
    // decoder must start detached, from the same state process() tracks.
    m_live_suspended_for_playback = s_playbackManager != nullptr && s_playbackManager->status().active;
    m_session.setLiveVideoSuspended(m_live_suspended_for_playback);
    OpenIpcSession::Config session_config = config;
    // Camera telemetry goes to the GS UART and the BLE share as in the esp32 modes
    // (GsSessionCore::dispatchOutboundTelemetry); both sinks may be called from any thread.
    session_config.telemetry_out = [](const uint8_t* data, size_t size)
    {
        shareOutboundTelemetry(data, size);
        if (g_serialTelemetry->isOpen())
        {
            g_serialTelemetry->write(data, size);
        }
    };
    m_session.start(session_config, std::move(inject));
    m_session.telemetry().setConfig(s_openipcConfig);
    // The renderer applies s_lensCorrectionState; OpenIPC cameras use the GS-side profile.
    gs::lens::applyConfigToState(s_openipcConfig.lens_correction, s_lensCorrectionState);
    if (s_recordingsStorage != nullptr)
    {
        s_recordingsStorage->setExternalRecorder(this);
    }
    m_active = true;
    m_searching = false;
    m_status = {};
    m_last_status_tp = {};
    m_video_quality = 0.0f;
    // The new session's counters start at zero; so do the quality gauge baselines.
    m_last_video_packets = 0;
    m_last_video_lost = 0;
    m_history = {};
    m_history_tp = {};
    s_flightOSD.clear();
    // Another mode may have another camera, with its own OSD settings and font.
    pendingOsdFontReload();
}

//===================================================================================
//===================================================================================
// Pushes the OSD settings of s_openipcConfig (the current camera's) into the telemetry
// renderer.
void OpenIpcTransportBase::applyOpenIpcOsdConfig()
{
    m_session.telemetry().setConfig(s_openipcConfig);
}

//===================================================================================
//===================================================================================
// Ends a recording before the mode stops its adapters.
void OpenIpcTransportBase::beginDeactivate()
{
    m_active = false;
    m_searching = false;
    if (s_recordingsStorage != nullptr)
    {
        // Stops a running MP4 recording before the session goes away.
        s_recordingsStorage->setExternalRecorder(nullptr);
    }
    // Also an entry whose recorder already closed by itself.
    std::lock_guard<std::mutex> lock(m_recording_mutex);
    finishRecordingLocked();
}

//===================================================================================
//===================================================================================
// Stops the session once the adapters no longer feed it.
void OpenIpcTransportBase::endDeactivate()
{
    m_session.stop();
    s_flightOSD.clear();
}

//===================================================================================
//===================================================================================
// Adapter status lines for the Ground Station Wi-Fi menu.
std::vector<std::string> OpenIpcTransportBase::copyInterfaceStatusLines() const
{
    return m_raw.copyInterfaceStatusLines();
}

//===================================================================================
//===================================================================================
// UI-thread tick: adapter statistics, the OSD grid and the overlay status.
void OpenIpcTransportBase::process()
{
    m_raw.process();
    if (!m_active)
    {
        return;
    }
    // The camera answers web requests only while its link works: read its temperature
    // while video arrives.
    if (OpenIpcCameraControl* control = cameraControl(); control != nullptr && !videoMissing())
    {
        control->pollTemperature();
    }

    // A playing recording owns the video surface; live video keeps being received and
    // recorded, and takes the surface back when the playback ends.
    {
        // The recorder closes its file by itself on a codec change or a failed write;
        // the MediaStore entry is finalized here then (checked under the lock, so a
        // recording being started is not mistaken for an ended one).
        // A changed resolution is not an end: the recording goes on in its next file.
        std::lock_guard<std::mutex> lock(m_recording_mutex);
        if (m_recording_transaction && m_session.recordingNeedsNextFile())
        {
            continueRecordingLocked();
        }
        if (m_recording_transaction && !m_session.isRecording())
        {
            LOGW("OpenIPC recording ended by the recorder; finalizing it");
            finishRecordingLocked();
            reportRecordingEnded("the recorder closed the file");
        }
    }

    const bool playback_active = s_playbackManager != nullptr && s_playbackManager->status().active;
    if (playback_active != m_live_suspended_for_playback)
    {
        m_live_suspended_for_playback = playback_active;
        m_session.setLiveVideoSuspended(playback_active);
    }

    // The layout preview draws also with the OSD switched off.
    if (s_openipcConfig.osd_enabled || m_osd_preview.load())
    {
        OSDBuffer osd;
        if (m_session.telemetry().takeOsdUpdate(osd))
        {
            s_flightOSD.setBuffer(osd);
            m_osd_visible = true;
        }
    }
    else if (m_osd_visible)
    {
        s_flightOSD.clear();
        m_osd_visible = false;
    }

    const Clock::time_point now = Clock::now();
    if (now - m_last_status_tp < kStatusPeriod)
    {
        return;
    }
    m_last_status_tp = now;
    const OpenIpcSession::Status status = m_session.status();
    if (status.link.video_packets != m_status.link.video_packets)
    {
        const uint64_t packets = status.link.video_packets - m_last_video_packets;
        const uint64_t lost = status.link.video_lost - m_last_video_lost;
        m_video_quality = packets + lost > 0
            ? static_cast<float>(packets) / static_cast<float>(packets + lost)
            : 0.0f;
        m_last_video_packets = status.link.video_packets;
        m_last_video_lost = status.link.video_lost;
    }
    if (status.last_video_ms == 0 || steadyNowMs() - status.last_video_ms > kNoVideoBannerMs)
    {
        m_video_quality = 0.0f;
    }
    m_status = status;
    sampleStatsHistory(now);
}

//===================================================================================
//===================================================================================
// Adds one value per second to the Statistics overlay graphs: rates from the counter
// deltas since the previous sample (counters start at zero with each session).
void OpenIpcTransportBase::sampleStatsHistory(Clock::time_point now)
{
    const OpenIpcWfbLink::Counters& link = m_status.link;
    if (m_history_tp == Clock::time_point{})
    {
        m_history_tp = now;
        m_history_packets = link.video_packets;
        m_history_fec_fixed = link.video_fec_recovered;
        m_history_lost = link.video_lost;
        return;
    }
    if (now - m_history_tp < std::chrono::seconds(1))
    {
        return;
    }
    const double seconds = std::chrono::duration<double>(now - m_history_tp).count();
    const auto perSecond = [seconds](uint64_t current, uint64_t previous, double scale)
    {
        const double rate = current >= previous ? static_cast<double>(current - previous) / seconds : 0.0;
        return static_cast<uint8_t>(std::min(255.0, rate / scale + 0.5));
    };
    m_history.packets_tens.add(perSecond(link.video_packets, m_history_packets, 10.0));
    m_history.fec_fixed.add(perSecond(link.video_fec_recovered, m_history_fec_fixed, 1.0));
    m_history.lost.add(perSecond(link.video_lost, m_history_lost, 1.0));
    m_history.bitrate_quarter_mbit.add(static_cast<uint8_t>(std::min<uint32_t>(255, (m_status.video_kbps + 125) / 250)));
    m_history.fps.add(static_cast<uint8_t>(std::min<uint32_t>(255, m_status.frames_per_second)));
    const int rssi = get_input_dBm();
    m_history.rssi_plus_100.add(static_cast<uint8_t>(rssi < 0 ? std::clamp(rssi + 100, 0, 100) : 0));
    m_pipeline = s_RuntimePlatformServices != nullptr ? s_RuntimePlatformServices->getVideoPipelineInfo()
                                                      : RuntimeVideoPipelineInfo{};
    m_history.shown_fps.add(static_cast<uint8_t>(std::clamp(m_pipeline.shown_fps, 0, 255)));
    m_history.max_frame_interval_ms.add(
        static_cast<uint8_t>(std::clamp(static_cast<int>(m_pipeline.max_frame_interval_ms + 0.5f), 0, 255)));
    m_history_tp = now;
    m_history_packets = link.video_packets;
    m_history_fec_fixed = link.video_fec_recovered;
    m_history_lost = link.video_lost;
}

//===================================================================================
//===================================================================================
// Statistics overlay: the mode's rows and graphs.
OpenIpcStats OpenIpcTransportBase::openIpcStats() const
{
    OpenIpcStats stats;
    stats.rows = openIpcStatsRows();
    stats.graphs = openIpcStatsGraphs();
    return stats;
}

//===================================================================================
//===================================================================================
// The last per-second value of one graph's history.
int OpenIpcTransportBase::lastValue(const Stats& values)
{
    return static_cast<int>(Stats::getter(const_cast<Stats*>(&values), values.count() - 1));
}

//===================================================================================
//===================================================================================
// WFB-ng graphs: bitrate, decoded fps, packets, FEC fixed, lost.
std::vector<OpenIpcStatsGraph> OpenIpcTransportBase::openIpcStatsGraphs() const
{
    std::vector<OpenIpcStatsGraph> graphs;
    char overlay[64];
    std::snprintf(overlay, sizeof(overlay), "%.1f Mbit/s", lastValue(m_history.bitrate_quarter_mbit) / 4.0f);
    graphs.push_back({"Bitrate", m_history.bitrate_quarter_mbit, overlay, 8.0f});
    std::snprintf(overlay, sizeof(overlay), "%d fps", lastValue(m_history.fps));
    graphs.push_back({"FPS", m_history.fps, overlay, 10.0f});
    std::snprintf(overlay, sizeof(overlay), "%d/s", lastValue(m_history.packets_tens) * 10);
    graphs.push_back({"Packets", m_history.packets_tens, overlay, 10.0f});
    std::snprintf(overlay, sizeof(overlay), "%d/s", lastValue(m_history.fec_fixed));
    graphs.push_back({"FEC fixed", m_history.fec_fixed, overlay, 5.0f});
    std::snprintf(overlay, sizeof(overlay), "%d/s", lastValue(m_history.lost));
    graphs.push_back({"Lost", m_history.lost, overlay, 5.0f});
    return graphs;
}

//===================================================================================
//===================================================================================
// True when no decoded picture arrived for a while (the "no video" banner).
bool OpenIpcTransportBase::videoMissing() const
{
    return m_status.last_video_ms == 0 || steadyNowMs() - m_status.last_video_ms > kNoVideoBannerMs;
}

//===================================================================================
//===================================================================================
// esp32 session packets are not sent in OpenIPC mode.
void OpenIpcTransportBase::send(const void* /* data */, size_t /* size */, bool /* flush */)
{
}

//===================================================================================
//===================================================================================
// No esp32 session packets are received in OpenIPC mode.
bool OpenIpcTransportBase::receive(void* /* data */, size_t& /* size */, bool& /* restoredByFEC */)
{
    return false;
}

//===================================================================================
//===================================================================================
// Selects the transmitting adapter.
void OpenIpcTransportBase::setTxInterface(const std::string& interface)
{
    m_raw.setTxInterface(interface);
}

//===================================================================================
//===================================================================================
// Received bytes per second of the adapters.
size_t OpenIpcTransportBase::get_data_rate() const
{
    return m_raw.get_data_rate();
}

//===================================================================================
//===================================================================================
// Adapter statistics for the shared stats panel.
void OpenIpcTransportBase::contributeGroundStats(GSStats& stats)
{
    m_raw.contributeGroundStats(stats);
}

//===================================================================================
//===================================================================================
// Creates the output file and starts recording the received stream into it.
bool OpenIpcTransportBase::startExternalRecording(const std::string& path)
{
    std::lock_guard<std::mutex> lock(m_recording_mutex);
    finishRecordingLocked();
    const int fd = createRecordingFile(path);
    if (fd < 0)
    {
        return false;
    }
    // The recorder owns the descriptor from here on, also when start fails.
    if (!m_session.startRecording(fd, path))
    {
        publishRecordingFile();
        return false;
    }
    m_recording_transaction = true;
    m_recording_path = path;
    m_recording_files = 1;
    return true;
}

//===================================================================================
//===================================================================================
// The camera changed the stream and the recorder closed its file: publishes that one and
// goes on in "<first file>_2.mp4", "_3" and so on. The names stay unique when the camera
// changes twice within the second a timestamp resolves.
void OpenIpcTransportBase::continueRecordingLocked()
{
    publishRecordingFile();
    m_recording_files++;
    std::string path = m_recording_path;
    path.insert(path.rfind('.'), "_" + std::to_string(m_recording_files));
    const int fd = createRecordingFile(path);
    if (fd < 0)
    {
        LOGE("OpenIPC recording stopped: cannot create {}", path);
        m_session.stopRecording();
        m_recording_transaction = false;
        reportRecordingEnded("cannot create the next file");
        return;
    }
    // On failure the recording has ended meanwhile; process() publishes the file.
    m_session.continueRecording(fd, path);
}

//===================================================================================
//===================================================================================
// Finishes the MP4 and publishes it in MediaStore on Android.
void OpenIpcTransportBase::stopExternalRecording()
{
    std::lock_guard<std::mutex> lock(m_recording_mutex);
    finishRecordingLocked();
}

//===================================================================================
//===================================================================================
// Stops the recorder if needed and finalizes an open MediaStore entry (once).
void OpenIpcTransportBase::finishRecordingLocked()
{
    if (!m_recording_transaction)
    {
        return;
    }
    const bool complete = m_session.stopRecording();
    publishRecordingFile();
    m_recording_transaction = false;
    if (!complete)
    {
        reportRecordingEnded("cannot finish the file");
    }
}

//===================================================================================
//===================================================================================
// Reports whether an MP4 recording runs.
bool OpenIpcTransportBase::isExternalRecording() const
{
    return m_session.isRecording();
}

//===================================================================================
//===================================================================================
// Pictures output by the live decoder (session status, refreshed about once a second).
uint64_t OpenIpcTransportBase::openIpcDecodedFrames() const
{
    return m_session.status().decoded_frames;
}

//===================================================================================
//===================================================================================
// Telemetry protocol detected on the camera's telemetry stream.
std::string OpenIpcTransportBase::openIpcTelemetryProtocol() const
{
    switch (m_session.telemetry().protocol())
    {
    case OpenIpcTelemetry::Protocol::Msp:
        return "MSP";

    case OpenIpcTelemetry::Protocol::Mavlink:
        return "MAVLink";

    case OpenIpcTelemetry::Protocol::Unknown:
        break;
    }
    return "-";
}

//===================================================================================
//===================================================================================
// Starts or ends the layout preview of the Mavlink Elements pages.
void OpenIpcTransportBase::setOpenIpcOsdPreview(bool preview)
{
    m_osd_preview.store(preview);
    m_session.telemetry().setLayoutPreview(preview);
}

//===================================================================================
//===================================================================================
// Telemetry byte counters of the session for the Telemetry menu and the MCP state.
OpenIpcTelemetryCounters OpenIpcTransportBase::openIpcTelemetryCounters() const
{
    const OpenIpcSession::Status status = m_session.status();
    OpenIpcTelemetryCounters counters;
    counters.down_bytes = status.telemetry_down_bytes;
    counters.up_bytes = status.telemetry_up_bytes;
    counters.up_dropped_bytes = status.telemetry_up_dropped;
    counters.uplink_supported = telemetryUplinkSupported();
    return counters;
}

//===================================================================================
//===================================================================================
// Passes GS telemetry bytes to the session, whose worker sends them to the camera.
void OpenIpcTransportBase::sendTelemetryUplink(const uint8_t* data, size_t size)
{
    if (m_active)
    {
        m_session.sendTelemetryUplink(data, size);
    }
}

//===================================================================================
//===================================================================================
// "Adapters: 2", the short link line of the menus (RSSI is on the top line).
std::string OpenIpcTransportBase::adapterStatusLine() const
{
    return "Adapters: " + std::to_string(m_raw.activeUsbAdapterCount());
}

//===================================================================================
//===================================================================================
// Video rows of the Statistics overlay.
void OpenIpcTransportBase::appendVideoStatsRows(std::vector<OpenIpcStatsRow>& rows) const
{
    char text[64];
    if (m_status.video_width > 0 && m_status.video_height > 0)
    {
        std::snprintf(text,
                      sizeof(text),
                      "%s %dx%d",
                      m_status.video_h265 ? "H265" : "H264",
                      m_status.video_width,
                      m_status.video_height);
        rows.push_back({"Video", text});
    }
    else
    {
        rows.push_back({"Video", "-"});
    }
    rows.push_back({"FPS", std::to_string(m_status.frames_per_second)});
    std::snprintf(text, sizeof(text), "%.1f Mbit/s", static_cast<float>(m_status.video_kbps) / 1000.0f);
    rows.push_back({"Bitrate", text});
    rows.push_back({"Decoded frames", std::to_string(m_status.decoded_frames)});
    // Frames the worker queue had no room for (the receive side is too slow).
    rows.push_back({"RX drops", std::to_string(m_status.dropped_frames)});
}

//===================================================================================
//===================================================================================
// Camera chip temperature in C, 0 when unknown.
int OpenIpcTransportBase::cameraTemperature() const
{
    const OpenIpcCameraControl* control = cameraControl();
    return control != nullptr ? control->temperature() : 0;
}

//===================================================================================
//===================================================================================
// "Air:NNC" from kAirTemperatureChipC and "OVERHEAT!" from kAirOverheatC.
void OpenIpcTransportBase::appendCameraTemperatureChips(std::vector<gs::imgui::ExternalLinkChip>& chips) const
{
    const int celsius = cameraTemperature();
    if (celsius >= kAirTemperatureChipC)
    {
        char text[32];
        std::snprintf(text, sizeof(text), "Air:%02dC", celsius);
        chips.push_back({text, true});
    }
    if (celsius >= kAirOverheatC)
    {
        chips.push_back({"OVERHEAT!", true});
    }
}

//===================================================================================
//===================================================================================
// The camera temperature row of the Statistics overlay.
void OpenIpcTransportBase::appendCameraTemperatureRow(std::vector<OpenIpcStatsRow>& rows) const
{
    const int celsius = cameraTemperature();
    rows.push_back({"Camera temperature", celsius > 0 ? std::to_string(celsius) + "C" : std::string("-")});
}

//===================================================================================
//===================================================================================
// Telemetry rows of the Statistics overlay.
void OpenIpcTransportBase::appendTelemetryStatsRows(std::vector<OpenIpcStatsRow>& rows) const
{
    rows.push_back({"Telemetry", openIpcTelemetryProtocol()});
    rows.push_back({"Camera -> GS", std::to_string(m_status.telemetry_down_bytes) + " B"});
    if (telemetryUplinkSupported())
    {
        std::string up = std::to_string(m_status.telemetry_up_bytes) + " B";
        if (m_status.telemetry_up_dropped > 0)
        {
            up += ", " + std::to_string(m_status.telemetry_up_dropped) + " B dropped";
        }
        rows.push_back({"GS -> Camera", up});
    }
}

//===================================================================================
//===================================================================================
// Bitrate, format and frame rate chips, after the mode-specific ones.
void OpenIpcTransportBase::appendVideoChips(std::vector<gs::imgui::ExternalLinkChip>& chips) const
{
    char text[64];
    std::snprintf(text, sizeof(text), "%.1fMb", static_cast<float>(m_status.video_kbps) / 1000.0f);
    chips.push_back({text, false});
    if (m_status.video_width > 0 && m_status.video_height > 0)
    {
        std::snprintf(text,
                      sizeof(text),
                      "%s %dx%d",
                      m_status.video_h265 ? "H265" : "H264",
                      m_status.video_width,
                      m_status.video_height);
        chips.push_back({text, false});
    }
    std::snprintf(text, sizeof(text), "%02u", static_cast<unsigned>(m_status.frames_per_second));
    chips.push_back({text, m_status.frames_per_second > 0 && m_status.frames_per_second < 20});
}

}
