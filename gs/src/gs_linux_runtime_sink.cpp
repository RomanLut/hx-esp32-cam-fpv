#include "gs_linux_runtime_sink.h"

#include "avi.h"
#include "flight_osd.h"
#include "shared/frame_packets_debug.h"
#include "gs_recordings_storage.h"
#include "gs_playback_manager.h"
#include "gs_linux_runtime.h"
#include "gs_runtime_core.h"
#include "gs_runtime_state.h"
#include "gs_stats.h"
#include "jpeg_parser.h"
#include "Log.h"
#include "gs_udp_broadcast.h"

#if defined(GS_ENABLE_DCT_CALIBRATION)
#include "dct_calibration.h"
#endif

void logInvalidLinuxSessionEvent(const gs::core::SessionEvent& event, uint32_t current_frame_index)
{
    if (event.kind == gs::core::SessionEventKind::InvalidVideoPacket)
    {
        LOGE("Video frame {}: invalid packet {}", current_frame_index, event.packet_info.packetSize);
    }
    else if (event.kind == gs::core::SessionEventKind::InvalidTelemetryPacket)
    {
        LOGE("Telemetry frame: invalid packet {}", event.packet_info.packetSize);
    }
    else if (event.kind == gs::core::SessionEventKind::InvalidOsdPacket)
    {
        LOGE("OSD frame: invalid packet");
    }
    else if (event.kind == gs::core::SessionEventKind::UnsupportedPacket)
    {
        LOGE("Unknown air packet: {}", event.packet_info.header->type);
    }
}

//===================================================================================
//===================================================================================
// Dispatches a completed Linux GS video frame to decoder, recording, and UDP sinks.
void handleLinuxVideoDispatch(const VideoDispatchDecision& video_decision)
{
    if (video_decision.restored_video_part)
    {
        s_runtimeCore.restored_video_parts++;
        std::lock_guard<std::mutex> lg(s_gs_stats_mutex);
        s_gs_stats.restoredVideoParts++;
    }

    const CompletedVideoFrameView& completed_frame = video_decision.completed_frame;
    if (!completed_frame.has_frame)
    {
        return;
    }

    auto video_frame = completed_frame.frame_data;
    uint8_t* video_frame_data = completed_frame.data;
    // Live frames reach the decoder part by part while they arrive (comms thread), not
    // here as completed frames.
#if defined(GS_ENABLE_DCT_CALIBRATION)
    gs::ov2640::observeJpegDctTables(video_frame_data, completed_frame.size, s_curr_quality);
#endif
    // With its number, so that the frame cannot get into a recording that starts just now.
    if (const uint32_t recording = s_recordingsStorage->runningRecording(); recording != 0)
    {
        s_recordingsStorage->writeVideoFrame(video_frame_data,
                                             video_frame->data.size(),
                                             completed_frame.frame_index,
                                             {},
                                             recording);
    }

    if (g_gsUDPBroadcast && g_gsUDPBroadcast->isOpen())
    {
        g_gsUDPBroadcast->sendVideoFrame(video_frame_data, completed_frame.size);
    }
}
