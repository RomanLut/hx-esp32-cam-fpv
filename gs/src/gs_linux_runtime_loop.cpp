#include "gs_linux_runtime_loop.h"

#include <cerrno>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#include "gs_analog_radio.h"
#include "gs_analog_search.h"
#include "gs_analog_search_screen.h"
#include "gs_analog_statistics.h"
#include "gs_avatar_settings.h"
#include "gs_avatar_statistics.h"
#include "gs_linux_log_limit.h"
#include "gs_linux_transport_manager.h"
#include "PI_HAL.h"
#include "cpu_temp.h"
#include "flight_osd.h"
#include "shared/frame_packets_debug.h"
#include "gpio_buttons.h"
#include "gs_linux_render_helpers.h"
#include "gs_linux_runtime.h"
#include "gs_linux_runtime_sink.h"
#include "gs_linux_startup.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_runtime_event_pipeline.h"
#include "gs_recordings_storage.h"
#include "gs_playback_manager.h"
#include "gs_runtime_frame_ui.h"
#include "gs_runtime_input.h"
#include "gs_latency_trace.h"
#include "gs_runtime_menu_ui.h"
#include "gs_shared_state.h"
#include "gs_camera_calibration_shared.h"
#include "gs_openipc_config.h"
#include "gs_runtime_platform_services.h"
#include "gs_runtime_state.h"
#include "gs_runtime_sync.h"
#include "gs_stalled_picture.h"
#include "gs_top_overlay_shared.h"
#include "gs_video_rate.h"
#include "gs_video_layout_shared.h"
#include "gs_video_stabilization_shared.h"
#include "core/osd_menu_controller.h"
#include "core/osd_menu_imgui_shared.h"
#include "crc.h"
#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "jpeg_parser.h"
#include "Log.h"
#include "linux_kms_video_layer.h"
#include "main.h"
#include "util.h"
#include "utils/utils.h"
#include "../../components_gs/mcp/gs_mcp_server.h"

#if defined(GS_ENABLE_DCT_CALIBRATION)
#include "dct_calibration.h"
#endif

namespace
{

std::thread s_comms_thread;
// Longest render-loop frame interval of the current second, and of the last full one
// (for the OpenIPC Statistics overlay). Render thread only.
Clock::duration s_frame_interval_window_max = {};
bool s_menu_in_use = false;
// For the red frame around an old picture.
uint64_t s_new_pictures = 0;
gs::imgui::PictureAge s_picture_age;
float s_last_max_frame_interval_ms = 0.0f;
// Termination signal waiting for the main loop (0 = none); written by signalHandler().
volatile std::sig_atomic_t s_exit_signal = 0;


//===================================================================================
//===================================================================================
// Queues one ImGui key press before the next frame consumes input state.
void queueLinuxPointerKey(ImGuiKey key)
{
    if (key == ImGuiKey_None)
    {
        return;
    }

    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(key, true);
    io.AddKeyEvent(key, false);
}

//===================================================================================
//===================================================================================
// Returns true when a canonical-space tap falls inside the supplied rectangle.
bool linuxPointerInRect(float x, float y, float rect_x, float rect_y, float rect_w, float rect_h)
{
    return rect_w > 0.0f &&
           rect_h > 0.0f &&
           x >= rect_x &&
           x <= rect_x + rect_w &&
           y >= rect_y &&
           y <= rect_y + rect_h;
}

//===================================================================================
//===================================================================================
// Translates Linux pointer taps into the same semantic key actions used by Android.
void handleLinuxPointerTap(float tap_x, float tap_y)
{
    const ImVec2 display_size = ImGui::GetIO().DisplaySize;
    if (display_size.x <= 0.0f || display_size.y <= 0.0f)
    {
        return;
    }

    const bool controls_visible =
        gs::menu::g_osdMenuController.isVisible() ||
        (s_playbackManager != nullptr && s_playbackManager->status().active);
    if (!controls_visible)
    {
        queueLinuxPointerKey(ImGuiKey_Enter);
        return;
    }

    if (s_groundstation_config.osdFlip)
    {
        tap_x = display_size.x - tap_x;
        tap_y = display_size.y - tap_y;
    }

    if (s_groundstation_config.vrMode)
    {
        const float half_w = display_size.x * 0.5f;
        const float offset = s_groundstation_config.screenVrSeparation * half_w;
        if (tap_x >= half_w)
        {
            tap_x -= half_w;
            tap_x += offset;
        }
        else
        {
            tap_x -= offset;
        }
    }

    const float layout_width = s_groundstation_config.vrMode ? (display_size.x * 0.5f) : display_size.x;
    const gs::render::NavPadLayout nav =
        gs::render::buildTouchNavPadLayout(static_cast<int>(layout_width), static_cast<int>(display_size.y));
    const auto in_nav = [&](float x, float y)
    {
        return linuxPointerInRect(tap_x, tap_y, x, y, nav.size, nav.size);
    };

    if (in_nav(nav.center_x, nav.up_y))
    {
        queueLinuxPointerKey(ImGuiKey_UpArrow);
    }
    else if (in_nav(nav.center_x, nav.down_y))
    {
        queueLinuxPointerKey(ImGuiKey_DownArrow);
    }
    else if (in_nav(nav.left_x, nav.mid_y))
    {
        queueLinuxPointerKey(ImGuiKey_LeftArrow);
    }
    else if (in_nav(nav.right_x, nav.mid_y))
    {
        queueLinuxPointerKey(ImGuiKey_RightArrow);
    }
    else if (in_nav(nav.center_x, nav.mid_y))
    {
        queueLinuxPointerKey(ImGuiKey_Enter);
    }
    else if (in_nav(nav.margin, nav.mid_y))
    {
        queueLinuxPointerKey(ImGuiKey_R);
    }
    else if (in_nav(nav.margin, nav.down_y))
    {
        queueLinuxPointerKey(ImGuiKey_G);
    }
}

//===================================================================================
//===================================================================================
// Reports whether a mode updates menu and OSD state while it is processed: that is the render thread's.
bool isProcessedByRenderThread(gs::core::TransportKind kind)
{
    return gs::core::isOpenIpcTransportKind(kind) || kind == gs::core::TransportKind::Avatar;
}

//===================================================================================
//===================================================================================
// Background thread that handles all communication: sending control packets,
// receiving and dispatching session packets, processing telemetry and video frames.
void comms_thread_proc()
{
    Clock::time_point last_stats_tp = Clock::now();
    Clock::time_point last_stats_tp10 = Clock::now();
    Clock::time_point last_comms_sent_tp = Clock::now();

    //===================================================================================
    //===================================================================================
    // Holds a received packet buffer, its size, and the RSSI of the received signal.
    struct RX_Data
    {
        std::array<uint8_t, AIR2GROUND_MAX_MTU> data;
        size_t size;
        int16_t rssi = 0;
    };

    RX_Data rx_data;

    while (true)
    {
        if (isTransportReconnectPauseRequested())
        {
            setTransportReconnectPauseObserved(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        setTransportReconnectPauseObserved(false);

        if (Clock::now() - last_stats_tp >= std::chrono::milliseconds(1000))
        {
            const Clock::time_point now = Clock::now();
            const gs::core::LinkStatusSnapshot link_status = s_runtimeCore.session.consumeLinkStatus(now);
            const gs::core::PeriodicStatsSnapshot periodic_stats = s_runtimeCore.session.consumePeriodicStats();
            const gs::core::VideoFrameAssembler::Stats assembler_stats = s_runtimeCore.assembler.consumeStats();
            const gs::stabilization::StabilizationStats stabilization_stats =
                gs::stabilization::consumeStats();
            s_decoder.accumulate_stats();
            LOGI("Sent: {}, RX len: {}, TlmIn: {}, TlmOut: {}, RSSI: {}/{}, Latency: {}/{}/{}, vfps: {}, AIR:0x{:04X}, GS:0x{:04X}",
                periodic_stats.sent_count, periodic_stats.total_data, periodic_stats.in_tlm_size, periodic_stats.out_tlm_size,
                (int)s_last_gs_stats.rssiDbm[0], (int)s_last_gs_stats.rssiDbm[1],
                link_status.ping_min_ms,
                link_status.ping_max_ms,
                link_status.ping_avg_ms,
                video_fps,
                s_runtimeCore.session.connectedAirDeviceId(), s_groundstation_config.deviceId);

            {
                std::lock_guard<std::mutex> transport_lock(s_transport_mutex);
                std::lock_guard<std::mutex> stats_lock(s_gs_stats_mutex);
                s_transport->contributeGroundStats(s_gs_stats);
            }
            s_total_data = periodic_stats.total_data;
            s_noPing = link_status.no_ping;
            {
                std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
                const bool air_stats_valid = isAirStatsFresh(now);
                const int8_t rssi0 = air_stats_valid ? s_gs_stats.rssiDbm[0] : 0;
                const int8_t rssi1 = air_stats_valid ? s_gs_stats.rssiDbm[1] : 0;
                const int8_t noise_floor = air_stats_valid ? s_gs_stats.noiseFloorDbm : 0;
                s_gs_stats.rssiDbm[0] = rssi0;
                s_gs_stats.rssiDbm[1] = rssi1;
                s_gs_stats.noiseFloorDbm = noise_floor;
                s_gs_stats.outPacketCounter = static_cast<uint16_t>(periodic_stats.sent_count);
                s_gs_stats.pingMinMS = link_status.ping_min_ms;
                s_gs_stats.pingMaxMS = link_status.ping_max_ms;
                s_gs_stats.receivedCompletedFrames = periodic_stats.received_completed_frames;
                s_gs_stats.restoredCompletedFrames = periodic_stats.restored_completed_frames;
                s_gs_stats.stabilizationCount = static_cast<int>(stabilization_stats.count);
                s_gs_stats.stabilizationFeaturesLastMS = static_cast<int>(stabilization_stats.feature_last_ms);
                s_gs_stats.stabilizationFeaturesMaxMS = static_cast<int>(stabilization_stats.feature_max_ms);
                s_gs_stats.stabilizationMotionLastMS = static_cast<int>(stabilization_stats.motion_last_ms);
                s_gs_stats.stabilizationMotionMaxMS = static_cast<int>(stabilization_stats.motion_max_ms);
                s_gs_stats.discardedFramesAssemblerPoolOverflow += static_cast<int>(assembler_stats.discarded_frames);

                s_gs_stats.brokenFrames += s_last_gs_stats.brokenFrames;
                s_last_gs_stats = s_gs_stats;
                s_runtimeCore.last_ground_stats = s_last_gs_stats;
                s_gs_stats = GSStats();
                s_gs_stats.statsPacketIndex = s_last_gs_stats.lastPacketIndex;
                s_gs_stats.statsUniquePacketCounter = s_last_gs_stats.inUniquePacketCounter;
                s_gs_stats.rssiDbm[0] = rssi0;
                s_gs_stats.rssiDbm[1] = rssi1;
                s_gs_stats.noiseFloorDbm = noise_floor;
            }

            last_stats_tp = now;
        }

        if (Clock::now() - last_stats_tp10 >= std::chrono::milliseconds(100))
        {
            s_dataSize_stats.add(s_runtimeCore.session.consumeDataRateSample());
            last_stats_tp10 = Clock::now();
        }

        if (Clock::now() - last_comms_sent_tp >= std::chrono::milliseconds(500))
        {
            std::vector<uint8_t> control_payload;
            if (!gs::core::isOpenIpcTransportKind(currentTransportKind()) &&
                tryBuildControlPacketPayload(s_groundstation_config.deviceId, control_payload))
            {
#if defined(GS_ENABLE_DCT_CALIBRATION)
                if (control_payload.size() == sizeof(Ground2Air_Config_Packet))
                {
                    auto* config_packet =
                        reinterpret_cast<Ground2Air_Config_Packet*>(control_payload.data());
                    gs::ov2640::applyTemporaryQualitySweep(*config_packet);
                    // Calibration mutates the already prepared config payload, so
                    // refresh the CRC or air rejects the forced quality update.
                    config_packet->crc = 0;
                    config_packet->crc = crc8(0, config_packet, sizeof(*config_packet));
                }
#endif

                std::unique_lock<std::mutex> transport_lock(s_transport_mutex, std::try_to_lock);
                if (transport_lock.owns_lock())
                {
                    s_transport->send(control_payload.data(), control_payload.size(), true);
                    s_runtimeCore.session.addSentPackets(1);
                }
            }

            last_comms_sent_tp = Clock::now();
            s_runtimeCore.session.onPingSent(last_comms_sent_tp);
        }

        g_CPUTemp.process();
        processPendingSelectedTransportReconnect();

        // Telemetry UART hot-plug retry. Cheap when the desired port is already
        // open or the selection is "none"; opens the port the first time it
        // appears in /dev when a specific UART is selected.
        {
            static Clock::time_point last_uart_apply_tp = Clock::time_point{};
            const Clock::time_point now_uart = Clock::now();
            if (now_uart - last_uart_apply_tp >= std::chrono::seconds(2))
            {
                last_uart_apply_tp = now_uart;
                applySelectedTelemetryUart();
            }
        }

        // Radios that were plugged in or out. Twice a second: a new one is opened when two checks
        // saw it, see LinuxRadioSlots. Also at once when the reception is paused or goes on.
        {
            static Clock::time_point last_radio_check_tp = Clock::time_point{};
            static bool s_radios_paused = false;
            const bool paused = isReceptionPaused();
            if (paused != s_radios_paused || Clock::now() - last_radio_check_tp >= std::chrono::milliseconds(500))
            {
                std::unique_lock<std::mutex> transport_lock(s_transport_mutex, std::try_to_lock);
                if (transport_lock.owns_lock())
                {
                    getLinuxTransportManager().followRadios();
                    s_radios_paused = paused;
                    limitLinuxLogSize();
                    last_radio_check_tp = Clock::now();
                }
            }
        }

        {
            std::unique_lock<std::mutex> transport_lock(s_transport_mutex, std::try_to_lock);
            if (transport_lock.owns_lock())
            {
                if (gs::core::isOpenIpcTransportKind(currentTransportKind()))
                {
                    getLinuxTransportManager().forwardTelemetry();
                }
                else
                {
                    s_runtimeCore.session.processIncomingTelemetry(
                        s_groundstation_config.deviceId,
                        *s_transport,
                        s_gs_stats_mutex,
                        s_gs_stats);
                }
            }
        }

        bool received_packet_this_iteration = false;
        while (true)
        {
            bool restoredByFEC = false;
            {
                std::unique_lock<std::mutex> transport_lock(s_transport_mutex, std::try_to_lock);
                if (!transport_lock.owns_lock())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    break;
                }

                if (isProcessedByRenderThread(currentTransportKind()))
                {
                    break;
                }
                s_transport->process();
                rx_data.size = rx_data.data.size();
                if (!s_transport->receive(rx_data.data.data(), rx_data.size, restoredByFEC))
                {
                    break;
                }
            }

            if (rx_data.size == 0)
            {
                break;
            }

            received_packet_this_iteration = true;
            s_runtimeCore.decoded_packets_seen++;
            if (rx_data.size >= sizeof(Air2Ground_Header))
            {
                const auto* decoded_header = reinterpret_cast<const Air2Ground_Header*>(rx_data.data.data());
                s_runtimeCore.last_decoded_type = static_cast<uint32_t>(decoded_header->type);
                s_runtimeCore.last_decoded_size = decoded_header->size;
                s_runtimeCore.last_decoded_air = decoded_header->airDeviceId;
                s_runtimeCore.last_decoded_gs = decoded_header->gsDeviceId;
            }

            ProcessedSessionPacket processed_packet = {};
            processed_packet.processed_tp = Clock::now();
            processed_packet.event =
                s_runtimeCore.session.processReceivedPacket(rx_data.data.data(),
                                                           rx_data.size,
                                                           s_groundstation_config.deviceId,
                                                           processed_packet.processed_tp,
                                                           *s_transport);
            s_last_packet_tp = processed_packet.processed_tp;
            rx_data.rssi = (int16_t)s_transport->get_input_dBm();
            if (restoredByFEC)
            {
                s_runtimeCore.restored_transport_packets++;
                std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
                s_gs_stats.restoredTransportPackets++;
            }

            const SessionEventPipelineDispatch dispatch = {
                [&](const gs::core::SessionEvent&)
                {
                    printf("Connecting to Air Device Id 0x%04x\n", s_runtimeCore.session.connectedAirDeviceId());
                },
                [&](const gs::core::SessionEvent& invalid_event)
                {
                    logInvalidLinuxSessionEvent(invalid_event, s_runtimeCore.assembler.currentFrameIndex());
                },
                [](const gs::core::SessionEvent&)
                {
                },
                {
                    [&, restoredByFEC](const ProcessedVideoEvent& video_event, const VideoDispatchDecision& video_decision)
                    {
                        // Latency trace: the Linux FEC decoder has no per-packet RX time at its
                        // output, so the packet's processing time stands in for its arrival.
                        // This hides the USB-to-comms polling delay (the thread sleeps 1 ms when idle).
                        gs::latency::markVideoPart(video_event.frame_index,
                                                   processed_packet.processed_tp,
                                                   processed_packet.processed_tp);
                        gs::display::liveVideoRate().esp32Packet(
                            video_event.frame_index,
                            std::chrono::duration<double, std::milli>(processed_packet.processed_tp.time_since_epoch()).count());
                        const bool playback_active =
                            s_playbackManager != nullptr && s_playbackManager->status().active;
                        if (video_decision.completed_frame.has_frame && !playback_active)
                        {
                            gs::latency::markFrameComplete(video_decision.completed_frame.frame_index, Clock::now());
                        }
                        handleLinuxVideoDispatch(video_decision);

                        // Live video is decoded while it arrives: every part the assembler
                        // appended goes to the decoder. This runs after markFrameComplete() so
                        // the latency trace already knows the frame is complete when the
                        // decoder finishes it.
                        const gs::core::VideoFrameAssembler::Result& frame_result = video_event.frame_result;
                        if (frame_result.appendedPart && !playback_active)
                        {
                            s_decoder.append_stream_part(frame_result.appendedFrameIndex,
                                                         frame_result.appendedPartIndex,
                                                         frame_result.appendedData,
                                                         frame_result.appendedSize,
                                                         frame_result.appendedLastPart);
                        }
                    }
                }
            };
            const RuntimeEventClass event_class =
                processAndDispatchSessionEvent(processed_packet,
                                              s_runtimeCore.assembler,
                                              s_runtimeCore.session,
                                              restoredByFEC,
                                              dispatch);
            if (event_class == RuntimeEventClass::ConnectAccepted ||
                event_class == RuntimeEventClass::Ignore ||
                event_class == RuntimeEventClass::Invalid)
            {
                if (s_runtimeCore.session.syncConfigPacket(s_runtimeCore.config_packet))
                {
                    pendingOsdFontReload();
                }
                break;
            }

            if (s_runtimeCore.session.syncConfigPacket(s_runtimeCore.config_packet))
            {
                pendingOsdFontReload();
            }
        }

        if (!received_packet_this_iteration)
        {
            // Radxa loses decode/render headroom if this thread busy-polls the empty
            // FEC output queue; keep burst draining immediate, but sleep during idle gaps.
            // Nothing is received here in Avatar mode, and with 1 ms this took 14 % of a core of the
            // Radxa, which the decoder of the signal needs. The UART holds what comes in 10 ms.
            const bool avatar = currentTransportKind() == gs::core::TransportKind::Avatar;
            std::this_thread::sleep_for(std::chrono::milliseconds(avatar ? 10 : 1));
        }
    }
}

//===================================================================================
//===================================================================================
// Records SIGTERM, SIGINT and SIGHUP; the main loop then exits through exitApp().
// SIGHUP arrives when the controlling terminal goes away (e.g. `tmux kill-session` of a
// GS started in tmux). The handler does not exit itself: exitApp() stops Devourer,
// which takes locks and joins threads, and the interrupted thread may hold those locks.
void signalHandler(int signal)
{
    if (signal == SIGTERM || signal == SIGINT || signal == SIGHUP)
    {
        s_exit_signal = signal;
    }
}

//===================================================================================
//===================================================================================
// Serves a termination signal on the main thread: removes the pid file and exits
// through exitApp(), which powers the radios down and restores the GPU clock lock.
void serveExitSignal()
{
    if (s_exit_signal == 0)
    {
        return;
    }
    LOGI("Received termination signal {}. Exiting gracefully...", static_cast<int>(s_exit_signal));
    cleanupLinuxSingleInstancePidFile();
    s_RuntimePlatformServices->exitApp();
}

} // namespace


//===================================================================================
//===================================================================================
// Builds and registers the per-frame render callback with the HAL.
// The callback draws the OSD, top overlay, stats panel, menu, and processes hotkeys.
void registerLinuxRenderCallback(Ground2Air_Config_Packet& config, char* argv[])
{
    s_hal->set_pointer_tap_callback([](float tap_x, float tap_y)
    {
        handleLinuxPointerTap(tap_x, tap_y);
    });

    auto render_callback = [&config, argv]
    {
        RuntimeFrameUiState frame_ui = {};
        // Use one mutex-protected snapshot so every AirStats field rendered in this
        // frame comes from the same received packet.
        const AirStats air_stats = s_runtimeCore.session.copyLastAirStats();
        frame_ui.overlay_stats_visible = s_groundstation_config.stats;
        gs::stats::FullscreenStatsSnapshot overlay_stats_snapshot = {};
        if (frame_ui.overlay_stats_visible)
        {
            const Clock::time_point now = Clock::now();
            const bool air_stats_valid = isAirStatsFresh(now);
            AirStats display_air_stats = air_stats;
            if (!air_stats_valid)
            {
                display_air_stats.rssiDbm = 0;
                display_air_stats.noiseFloorDbm = 0;
            }
            GSStats last_gs_stats = {};
            {
                std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
                last_gs_stats = s_last_gs_stats;
            }
            const gs::core::FrameStatsState frame_stats = s_runtimeCore.session.copyFrameStats();
            overlay_stats_snapshot.fec_codec_n = config.dataChannel.fec_codec_n;
            overlay_stats_snapshot.current_quality = air_stats_valid ? s_curr_quality : -1;
            overlay_stats_snapshot.wifi_queue_max = air_stats_valid ? s_wifi_queue_max : -1;
            overlay_stats_snapshot.cpu_temp_c = static_cast<int>(s_RuntimePlatformServices->getCpuTemperatureCelsius() + 0.5f);
            overlay_stats_snapshot.air_stats_valid = air_stats_valid;
            overlay_stats_snapshot.air_stats = display_air_stats;
            overlay_stats_snapshot.ground_stats = last_gs_stats;
            overlay_stats_snapshot.frame_stats = frame_stats.frame_stats;
            overlay_stats_snapshot.frame_parts_stats = frame_stats.frame_parts_stats;
            overlay_stats_snapshot.frame_time_stats = frame_stats.frame_time_stats;
            overlay_stats_snapshot.frame_quality_stats = frame_stats.frame_quality_stats;
            overlay_stats_snapshot.data_size_stats = s_dataSize_stats;
            overlay_stats_snapshot.queue_usage_stats = frame_stats.queue_usage_stats;
            // The OpenIPC, Analog and Avatar modes have their own statistics (the esp32 values stay unset).
            if (gs::core::isOpenIpcTransportKind(currentTransportKind()) && s_openipcControl != nullptr)
            {
                overlay_stats_snapshot.has_mode_stats = true;
                overlay_stats_snapshot.mode_stats = s_openipcControl->openIpcStats();
            }
            else if (currentTransportKind() == gs::core::TransportKind::Analog)
            {
                overlay_stats_snapshot.has_mode_stats = true;
                overlay_stats_snapshot.mode_stats = gs::analog::statistics();
            }
            else if (currentTransportKind() == gs::core::TransportKind::Avatar)
            {
                overlay_stats_snapshot.has_mode_stats = true;
                overlay_stats_snapshot.mode_stats = gs::avatar::statistics();
            }
        }
        frame_ui.menu_footer.clear();
        frame_ui.screen_mode = s_groundstation_config.screenAspectRatio;
        frame_ui.vsync = s_groundstation_config.vsync;
        frame_ui.vr_mode = s_groundstation_config.vrMode;
        frame_ui.flight_osd_is_16x9 = s_decoder.isAspect16x9();

        bool ignore_keys = gs::menu::g_osdMenuController.visible;

        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        // Top chips use absolute fullscreen coordinates. Default ImGui window padding
        // moves the draw-list clip edge inward and clips x=0 even though the window
        // itself begins at x=0, so the fullscreen host must have no content padding.
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::Begin("fullscreen", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        {
            const ImVec2 display_size = ImGui::GetIO().DisplaySize;
            const float overlay_width = frame_ui.vr_mode ? display_size.x * 0.5f : display_size.x;
            // Linux VR is authored once into the left-eye area; PI_HAL replays the
            // final ImGui draw data into both halves so menu/overlay/video match.
            uint32_t shown_frame = 0;
            const Clock::time_point drawing = Clock::now();
            s_picture_age.update(s_new_pictures, drawing);
            if (s_decoder.get_uploaded_frame_id(shown_frame) && gs::imgui::isPictureStalled(s_picture_age, drawing))
            {
                const gs::render::RectI picture = gs::render::buildLetterboxedRect(0, 0, static_cast<int>(overlay_width), static_cast<int>(display_size.y),
                                                                                   frame_ui.flight_osd_is_16x9 ? 16.0f / 9.0f : 4.0f / 3.0f,
                                                                                   s_groundstation_config.screenAspectRatio);
                gs::imgui::drawStalledPictureFrame(*ImGui::GetWindowDrawList(),
                                                   {static_cast<float>(picture.x1), static_cast<float>(picture.y1),
                                                    static_cast<float>(picture.x2 - picture.x1), static_cast<float>(picture.y2 - picture.y1)},
                                                   s_groundstation_config.screenZoom, overlay_width, display_size.y);
            }
            // Its values are those of the last connection, not of the file.
            if (s_playbackManager == nullptr || !s_playbackManager->status().active)
            {
                s_flightOSD.draw(static_cast<int>(overlay_width),
                                 static_cast<int>(display_size.y),
                                 frame_ui.flight_osd_is_16x9 ? 16 : 4,
                                 frame_ui.flight_osd_is_16x9 ? 9 : 3,
                                 static_cast<int>(frame_ui.screen_mode));
            }

            //------------------------------------------------
            gs::imgui::TopOverlayData input = {};
            const Clock::time_point now = Clock::now();
            const bool air_stats_valid = isAirStatsFresh(now);

            input.config = config;
            input.now = now;
            input.air_stats_valid = air_stats_valid;
            input.air_rssi_dbm = air_stats_valid ? air_stats.rssiDbm : 0;
            input.air_temperature = air_stats_valid ? air_stats.temperature : -1;
            input.air_overheat = air_stats_valid && air_stats.overheatTrottling != 0;
            input.air_suspended = air_stats_valid && air_stats.suspended == 1;
            input.has_gs_stats = true;
            input.gs_rssi_dbm0 = air_stats_valid ? s_last_gs_stats.rssiDbm[0] : 0;
            input.gs_rssi_dbm1 = air_stats_valid ? s_last_gs_stats.rssiDbm[1] : 0;
            input.is_ov5640 = air_stats_valid && s_isOV5640;
            input.is_ov3660 = air_stats_valid && s_isOV3660;
            input.is_esp32 = air_stats_valid && s_isEsp32;
            input.is_dual = s_isDual;
            input.wifi_queue_percent = air_stats_valid ? s_wifi_queue_max : -1;
            input.wifi_queue_alert = air_stats_valid && s_wifi_ovf;
            input.throughput_mbps = static_cast<float>(s_total_data) * 8.0f / (1024.0f * 1024.0f);
            input.video_fps = static_cast<int>(video_fps);
            input.video_fps_alert = had_loss;
            // Linux owns a separate statistics lifecycle, but all session-derived
            // warnings are populated by the same helper used by Android.
            populateSessionOverlayState(s_runtimeCore.session, now, input);
            {
                std::lock_guard<std::mutex> stats_lock(s_gs_stats_mutex);
                input.video_received_packet_count = s_gs_stats.inUniquePacketCounter;
                input.video_last_packet_index = s_gs_stats.lastPacketIndex;
                input.gs_out_packet_rate = s_last_gs_stats.outPacketCounter;
            }
            input.video_fec_k = s_runtimeCore.rx_decoder_k;
            input.video_fec_n = s_runtimeCore.rx_decoder_n;
            if (currentTransportKind() == gs::core::TransportKind::TestTransport)
            {
                std::lock_guard<std::mutex> stats_lock(s_gs_stats_mutex);
                populateTestOverlayState(s_last_gs_stats, input);
            }
            input.air_in_packet_rate = air_stats.inPacketRate;
            input.image_stabilization_enabled = s_imageStabilizationState.enabled;
            // Test and Wi-Fi Scan synthesize local air-to-ground packets but do not
            // implement the RAW ping/pong exchange. Showing NO PING in those modes
            // falsely describes a transport capability as a link failure.
            input.no_ping = s_noPing && !isReceptionPaused() &&
                            currentTransportKind() == gs::core::TransportKind::RawBroadcast;
            input.interference = shouldShowInterferenceChip(s_last_gs_stats);
            input.sd_slow = air_stats_valid && s_SDSlow;
            input.air_record = gs::runtime::airUnitControlsApply() && air_stats_valid && s_air_record;
            input.gs_record = s_recordingsStorage->isRecording();
            input.gs_record_alert = s_recordingsStorage->recordingAlert();
            input.hq_dvr = air_stats_valid && air_stats.hq_dvr_mode != 0;
            input.gs_temp_celsius = s_RuntimePlatformServices->getCpuTemperatureCelsius();
            input.osd_font_error = s_flightOSD.isFontError();
            input.incompatible_firmware_time = s_incompatibleFirmwareTime;
            getLinuxTransportManager().populateRadioOverlay(input);
            // There is nothing to say about radios that are closed on purpose.
            input.transport_message = s_transport != nullptr && !isReceptionPaused() ? s_transport->getTransportMessage() : "";

            // Wi-Fi Scan renders its own full-screen channel graph. RAW link status
            // and link-quality gauges are meaningless there and obscure the graph.
            // A hot GS is still told.
            const bool show_link_overlays =
                !gs::core::isMeasurementTransportKind(currentTransportKind());
            if (s_groundstation_config.osdTopStatusLine)
            {
                if (show_link_overlays)
                {
                    gs::imgui::drawTopOverlayStatus(input, overlay_width);
                }
                else
                {
                    gs::imgui::drawMeasurementOverlayStatus(input, overlay_width);
                }
            }
            if (show_link_overlays)
            {
                gs::imgui::drawLinkQualityGauges(input, overlay_width, display_size.y);
            }
            //------------------------------------------------

            if (currentTransportKind() == gs::core::TransportKind::Avatar && gs::avatar::takeUnsaved())
            {
                s_settingsStorage.saveGroundStationConfig();
            }
            if (currentTransportKind() == gs::core::TransportKind::Analog)
            {
                if (gs::analog::takeChannelFound())
                {
                    s_settingsStorage.saveGroundStationConfig();
                }
                if (!ignore_keys && (s_playbackManager == nullptr || !s_playbackManager->status().active))
                {
                    gs::imgui::drawAnalogSearch(*ImGui::GetWindowDrawList(), overlay_width, display_size.y);
                }
            }

            if (frame_ui.overlay_stats_visible)
            {
                gs::stats::drawFullscreenStatsPanel(overlay_stats_snapshot);
            }

            drawPlaybackProgressOverlay(overlay_width, display_size.y);

            if (s_imageStabilizationState.debug)
            {
                const ImVec2 frame_res = s_decoder.get_video_resolution();
                const int frame_w = static_cast<int>(frame_res.x);
                const int frame_h = static_cast<int>(frame_res.y);
                if (frame_w > 0 && frame_h > 0)
                {
                    const float video_aspect = s_decoder.isAspect16x9() ? (16.0f / 9.0f) : (4.0f / 3.0f);
                    const float viewport_w =
                        frame_ui.vr_mode ? (display_size.x * 0.5f) : display_size.x;
                    // PI_HAL replays one canonical left-eye ImGui frame into both eyes.
                    // Keep overlay geometry in canonical eye space here to avoid applying
                    // VR separation twice (once here, once during replay).
                    gs::stabilization::drawStabilizationRoiOverlayLetterboxed(
                        0.0f,
                        viewport_w,
                        overlay_width,
                        display_size.y,
                        video_aspect,
                        s_groundstation_config.screenAspectRatio,
                        s_groundstation_config.screenZoom,
                        frame_w,
                        frame_h);
                }
            }

            gs::calibration::drawCalibrationOverlay(overlay_width, display_size.y);
        }
        ImGui::End();
        ImGui::PopStyleVar(3);

        const bool menu_visible = gs::menu::g_osdMenuController.isVisible();
        const bool playback_active = s_playbackManager != nullptr && s_playbackManager->status().active;
        RuntimeMenuUiState menu_ui = {};
        menu_ui.visible = menu_visible;
        menu_ui.vr_mode = s_groundstation_config.vrMode;
        // touch_nav_enabled intentionally left false for Linux/WSL (keyboard-driven, no DPAD/REC buttons)
        menu_ui.surface_width = s_groundstation_config.vrMode
            ? ImGui::GetIO().DisplaySize.x * 0.5f
            : ImGui::GetIO().DisplaySize.x;
        menu_ui.surface_height = ImGui::GetIO().DisplaySize.y;
        drawRuntimeMenuOverlay(menu_ui);
        // Before the menu, which opens with Enter: the key that stops a search does nothing else.
        const bool search_stopped = !menu_visible && !playback_active &&
            currentTransportKind() == gs::core::TransportKind::Analog &&
            gs::runtime::handleAnalogSearchKeysFromImGui();
        if (!search_stopped)
        {
            gs::menu::g_osdMenuController.draw(config);
        }
        RuntimeMenuUiState touch_nav_ui = menu_ui;
        touch_nav_ui.visible = menu_visible || playback_active || gs::calibration::isActive();
        touch_nav_ui.gs_recording = s_recordingsStorage != nullptr && s_recordingsStorage->isRecording();
        touch_nav_ui.air_recording = currentTransportKind() == gs::core::TransportKind::Avatar ? gs::avatar::vtxReport().recording : s_air_record;
        drawRuntimeMenuTouchNav(touch_nav_ui);

        if (!search_stopped)
        {
            handleRenderHotkeys(config, ignore_keys);
        }
        // Not before both, the menu and the keys of a playback: the end of a playback and the opening of the page after it are
        // one step then.
        setReceptionPaused(gs::menu::g_osdMenuController.isPlaybackPageOpen() ||
                           (s_playbackManager != nullptr && s_playbackManager->status().active));
        processPendingRestart(argv);
        processPendingWifiChannelChange();

        if (s_runtimeCore.session.syncConfigPacket(config))
        {
            pendingOsdFontReload();
        }

        // The flight OSD is drawn by this render callback's thread.
        const std::optional<std::string> reloaded_font = processPendingOsdFontReload(config);
        if (reloaded_font.has_value())
        {
            s_flightOSD.setFontName(*reloaded_font);
        }
    };

    s_hal->add_render_callback(render_callback);
}

namespace
{

//===================================================================================
//===================================================================================
// Whether somebody uses the menu or the keys, or did so a moment ago. Called after every frame.
bool isMenuInUse(Clock::time_point now)
{
    // The picture after the last key has to get to the screen as well.
    constexpr auto kInUseAfter = std::chrono::seconds(1);
    static std::optional<Clock::time_point> s_last_use;
    bool in_use = gs::menu::g_osdMenuController.isVisible();
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END && !in_use; key++)
    {
        in_use = ImGui::IsKeyDown(static_cast<ImGuiKey>(key));
    }
    if (in_use)
    {
        s_last_use = now;
    }
    return s_last_use && now - *s_last_use < kInUseAfter;
}

} // namespace

//===================================================================================
//===================================================================================
// Processes one frame tick: unlocks/locks decoder output, drives the HAL,
// and updates FPS and timing state.
void processLinuxFrameTick(size_t& video_frame_count,
                             Clock::time_point& last_stats_tp,
                             Clock::time_point& last_tp,
                             ImGuiIO& io)
{
    s_decoder.unlock_output();
    size_t count = s_decoder.lock_output();
    if (count == 0)
    {
        //Wait reasonably big interval to make sure we do no swap and stuck in vsynk before new frame is produced
        //50ms is still enougth to produce 20 fps for ui update
        //Pictures on the video layer go to the display without this loop: analog ones never end this wait, so every step in
        //the menu took all of it. There is no swap to get stuck in then
        s_decoder.wait_for_output(std::chrono::milliseconds(s_menu_in_use && gs::kms::videoLayer().active() ? 15 : 50));
        count = s_decoder.lock_output();
    }

    video_frame_count += count;
    s_new_pictures += count;
    s_hal->set_video_channel(s_decoder.get_video_texture_id(), s_decoder.isVideoTextureExternal());

    if (isProcessedByRenderThread(currentTransportKind()))
    {
        s_transport->process();
    }
    s_hal->process();
    s_menu_in_use = isMenuInUse(Clock::now());
    gs::kms::videoLayer().setMenuInUse(s_menu_in_use);

    if (Clock::now() - last_stats_tp >= std::chrono::milliseconds(1000))
    {
        last_stats_tp = Clock::now();
        video_fps = video_frame_count;
        s_lost_frame_count = s_runtimeCore.session.consumeLostFrameCount();
        had_loss = s_lost_frame_count != 0;
        video_frame_count = 0;
        s_last_max_frame_interval_ms =
            std::chrono::duration<float, std::milli>(s_frame_interval_window_max).count();
        s_frame_interval_window_max = {};
    }

    Clock::time_point now = Clock::now();
    Clock::duration dt = now - last_tp;
    last_tp = now;
    s_frame_interval_window_max = std::max(s_frame_interval_window_max, dt);
    io.DeltaTime = std::chrono::duration_cast<std::chrono::duration<float>>(dt).count();
}

//===================================================================================
//===================================================================================
// Longest render-loop frame interval of the last full second, in ms.
float linuxMaxFrameIntervalMs()
{
    return s_last_max_frame_interval_ms;
}

//===================================================================================
//===================================================================================
// Initializes subsystems and runs the main Linux runtime loop until the application exits.
int runLinuxRuntimeLoop(char* argv[])
{
    ImGuiIO& io = ImGui::GetIO();

    s_decoder.init(*s_hal);

    setupNonBlockingInput();

    s_comms_thread = std::thread(&comms_thread_proc);

    Ground2Air_Config_Packet& config = s_runtimeCore.config_packet;
    config = s_runtimeCore.session.copyConfigPacket();
    size_t video_frame_count = 0;

    s_flightOSD.loadFont(s_flightOSD.selectedFontName().c_str());

    Clock::time_point last_stats_tp = Clock::now();
    Clock::time_point last_tp = Clock::now();

    registerLinuxRenderCallback(config, argv);

    std::signal(SIGTERM, signalHandler);
    std::signal(SIGINT, signalHandler);
    std::signal(SIGHUP, signalHandler);

    while (true)
    {
        processLinuxFrameTick(video_frame_count, last_stats_tp, last_tp, io);
        serveExitSignal();
    }

    return 0;
}

