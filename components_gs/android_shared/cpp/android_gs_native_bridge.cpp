#include <jni.h>
#include <android/asset_manager_jni.h>
#include <android/keycodes.h>
#include <android/native_window_jni.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <net/if.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <cmath>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <sys/statvfs.h>
#include <unistd.h>

#include "android_bitmap_jpeg_decoder.h"
#include "android_gs_jni_names.h"
#include "android_jni_shared.h"
#include "android_osd_font_storage.h"
#include "android_playback_manager.h"
#include "android_recordings_storage.h"
#include "avi.h"
#include "android_runtime_platform_services.h"
#include "android_transport_manager.h"
#include "gs_analog_search.h"
#include "gs_video_renderer.h"
#include "gs_latency_trace.h"
#include "fec.h"
#include "fec_block_decoder.h"
#include "Log.h"
#include "crc.h"
#include "lodepng.h"
#include "core/gs_session_core.h"
#include "frame_packets_debug.h"
#include "core/osd_menu_common.h"
#include "core/osd_menu_controller.h"
#include "core/osd_menu_imgui_shared.h"
#include "flight_osd.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_runtime_event_pipeline.h"
#include "gs_runtime_event_flow.h"
#include "gs_runtime_protocol.h"
#include "gs_runtime_sync.h"
#include "gs_runtime_video_flow.h"
#include "gs_runtime_osd_font_storage.h"
#include "gs_shared_runtime.h"
#include "gs_shared_state.h"
#include "gs_runtime_state.h"
#include "gs_stats.h"
#include "gs_camera_calibration_shared.h"
#include "core/video_frame_assembler.h"
#include "packet_filter.h"
#include "settings_storage.h"
#include "ISerialTelemetry.h"
#include "android_serial_telemetry.h"
#include "gs_runtime_core.h"
#include "gs_udp_broadcast.h"
#include "android_udp_broadcast.h"
#include "mcp/gs_mcp_server.h"
#if defined(GS_ENABLE_OPENIPC)
#include "android_h265_encoder.h"
#include "openipc_picture_recorder.h"
#include "openipc_mp4_playback.h"
#include "openipc_wfb_transport.h"
#endif

static jclass s_nativeCoreClass = nullptr;
static jmethodID s_createRecordingFdMethod = nullptr;
static jmethodID s_finalizeRecordingFdMethod = nullptr;

void initRecordingJniRefs(JNIEnv* env)
{
    jclass localClass = env->FindClass(ANDROID_GS_NATIVE_CORE_CLASS);
    if (localClass == nullptr)
    {
        return;
    }
    s_nativeCoreClass = static_cast<jclass>(env->NewGlobalRef(localClass));
    env->DeleteLocalRef(localClass);
    s_createRecordingFdMethod = env->GetStaticMethodID(
        s_nativeCoreClass, "createRecordingFd", "(Ljava/lang/String;)I");
    s_finalizeRecordingFdMethod = env->GetStaticMethodID(
        s_nativeCoreClass, "finalizeRecordingFd", "(Z)Z");
}

//===================================================================================
//===================================================================================
// Asks NativeCore.createRecordingFd (MediaStore) for a recording FD; returns -1 on failure.
// A Java exception left pending here would be raised when the thread detaches and kill
// the GS process ("FATAL EXCEPTION: Thread-N"), so it is logged and cleared instead.
int createRecordingFdFromNative(const std::string& path)
{
    JavaVM* javaVm = androidGetJavaVm();
    if (javaVm == nullptr || s_nativeCoreClass == nullptr || s_createRecordingFdMethod == nullptr)
    {
        return -1;
    }

    JNIEnv* env = nullptr;
    bool didAttach = false;
    const jint getEnvResult = javaVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (getEnvResult == JNI_EDETACHED)
    {
        if (javaVm->AttachCurrentThread(&env, nullptr) != JNI_OK)
        {
            return -1;
        }
        didAttach = true;
    }
    else if (getEnvResult != JNI_OK || env == nullptr)
    {
        return -1;
    }

    const size_t sep = path.find_last_of("/\\");
    const std::string filename = (sep == std::string::npos) ? path : path.substr(sep + 1);

    jstring jFilename = env->NewStringUTF(filename.c_str());
    jint fd = env->CallStaticIntMethod(s_nativeCoreClass, s_createRecordingFdMethod, jFilename);
    if (env->ExceptionCheck())
    {
        env->ExceptionDescribe();
        env->ExceptionClear();
        LOGW("createRecordingFd threw for {}", filename);
        fd = -1;
    }
    env->DeleteLocalRef(jFilename);

    if (didAttach)
    {
        javaVm->DetachCurrentThread();
    }

    return static_cast<int>(fd);
}

//===================================================================================
//===================================================================================
// Publishes or deletes the last recording (MediaStore) after its file was closed; false when that failed. A pending Java
// exception is cleared as in createRecordingFdFromNative().
bool finalizeRecordingFdFromNative(bool keep)
{
    JavaVM* javaVm = androidGetJavaVm();
    if (javaVm == nullptr || s_nativeCoreClass == nullptr || s_finalizeRecordingFdMethod == nullptr)
    {
        return false;
    }

    JNIEnv* env = nullptr;
    bool didAttach = false;
    const jint getEnvResult = javaVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (getEnvResult == JNI_EDETACHED)
    {
        if (javaVm->AttachCurrentThread(&env, nullptr) != JNI_OK)
        {
            return false;
        }
        didAttach = true;
    }
    else if (getEnvResult != JNI_OK || env == nullptr)
    {
        return false;
    }

    bool finished = env->CallStaticBooleanMethod(s_nativeCoreClass, s_finalizeRecordingFdMethod, static_cast<jboolean>(keep)) == JNI_TRUE;
    if (env->ExceptionCheck())
    {
        env->ExceptionDescribe();
        env->ExceptionClear();
        LOGW("finalizeRecordingFd threw");
        finished = false;
    }

    if (didAttach)
    {
        javaVm->DetachCurrentThread();
    }
    return finished;
}

ISerialTelemetry* g_serialTelemetry = &g_androidSerialTelemetry;

static AndroidGSUDPBroadcast s_androidGSUDPBroadcast;
IGSUDPBroadcast* g_gsUDPBroadcast = &s_androidGSUDPBroadcast;

IRuntimePlatformServices* s_RuntimePlatformServices = nullptr;
IOSDFontStorage* s_OSDFontStorage = nullptr;
RecordingsStorage* s_recordingsStorage = nullptr;
FlightOSD s_flightOSD;

namespace
{

constexpr uint64_t kGsSdMinFreeSpaceBytes = 20ull * 1024ull * 1024ull;
constexpr size_t kMaxQueuedRawTransportPackets = 256;

struct NativeHandle;

//===================================================================================
//===================================================================================
// Carries one raw-radio packet from the libusb completion thread to the runtime thread.
struct QueuedRawTransportPacket
{
    std::vector<uint8_t> data;
    int input_dbm = 0;
    size_t interface_index = 0;
    // When the libusb completion callback queued the packet (latency trace).
    Clock::time_point rx_tp{};
};

//===================================================================================
//===================================================================================
// Owns the Android ground station and connects platform codecs before transport startup.
struct NativeHandle
{
    NativeHandle(uint16_t gs_device_id_value, const std::string& encoder, bool planar)
        : renderer(),
          jpeg_decoder(renderer),
          playback_manager(jpeg_decoder)
    {
#if defined(GS_ENABLE_OPENIPC)
        playback_manager.setMp4Backend(&mp4_playback);
        if (!encoder.empty())
        {
            transport_manager.analogTransport().setRecorder(std::make_unique<gs::openipc::PictureMp4Recorder>(
                gs::createAndroidH265Encoder(encoder, planar)));
        }
#endif
        s_RuntimePlatformServices = &getAndroidRuntimePlatformServices();
        bindAndroidRuntimeRenderer(&renderer);
        s_OSDFontStorage = &getAndroidOsdFontStorage();
        s_recordingsStorage = &getAndroidRecordingsStorage();
        s_playbackManager = &playback_manager;
        s_runtimeCore.resetState(gs_device_id_value);
        loadSharedSettings(gs_device_id_value);
#if defined(GS_HEADSET)
        // The headset compositor samples an RGB888 texture and shows it to both eyes
        // itself: VR mode (two eyes side by side) belongs to the phone/tablet path only
        // and must stay off here regardless of what the persisted settings contain.
        s_postprocessingState.pipeline_mode = PostprocessingState::PipelineMode::RGB888;
        s_groundstation_config.vrMode = false;
#endif
        if (!prepAviBuffers())
        {
            LOGE("No memory for the index of recordings, ESP32 recording is off");
        }
        s_recordingsStorage->refreshGroundStorageStatus();
        s_ground2air_config_packet = s_runtimeCore.session.copyConfigPacket();
        s_runtimeCore.gs_device_id = s_groundstation_config.deviceId;
        // Android can restart the Activity in the same process after Exit To Shell.
        // The menu controller is a process-global singleton, so reset it for each
        // fresh native handle instead of inheriting the old Exit/Back stack state.
        gs::menu::g_osdMenuController.close();
        s_transportManager = &transport_manager;
        {
            gs::core::RXDescriptor rx_descriptor;
            rx_descriptor.coding_k = FEC_K;
            rx_descriptor.coding_n = FEC_N;
            rx_descriptor.mtu = AIR2GROUND_MAX_MTU;

            gs::core::TXDescriptor tx_descriptor;
            tx_descriptor.coding_k = 2;
            tx_descriptor.coding_n = 3;
            tx_descriptor.mtu = GROUND2AIR_MAX_MTU;

            transport_manager.analogTransport().setFrameSink(
                [this](const AndroidAnalogTransport::Pixels& pixels, int width, int height, uint32_t number)
                {
                    // The playback of a recording has the screen for itself.
                    if (playback_manager.status().active)
                    {
                        return;
                    }
                    renderer.offerFrame(pixels, width, height, gs::analog::shownWidth(width, height, gs::analog::widePicture()), number);
                });
            // The calibration of a lens calculates with square pixels.
            transport_manager.analogTransport().setStretchedByDisplay([]() { return !gs::calibration::isActive(); });
            transport_manager.init(s_groundstation_config.transportKind, rx_descriptor, tx_descriptor);
        }
        s_runtimeCore.resetTransportRuntime(*s_transport, Clock::now());
        last_control_packet_tp = Clock::now();
        renderer.setMenuBinding(&gs::menu::g_osdMenuController, &s_runtimeCore.config_packet, &mutex);
        gs::mcp::GsMcpServer::instance().start();
    }

    ~NativeHandle()
    {
        // First: MCP snapshots read the playback manager, the transports and the
        // runtime state that the steps below take down.
        gs::mcp::GsMcpServer::instance().stop();
        {
            // Under the queue mutex so the runtime thread cannot miss the wakeup between
            // checking its wait predicate and blocking.
            std::lock_guard<std::mutex> queue_lock(raw_transport_packet_queue_mutex);
            stop_background.store(true);
        }
        raw_transport_packet_cv.notify_all();
        if (background_runtime_thread && background_runtime_thread->joinable())
        {
            background_runtime_thread->join();
        }
        // No more frames come. The storage outlives this object, and nobody else would end an AVI recording. The MP4 ones
        // end with their transport.
        if (s_recordingsStorage != nullptr)
        {
            s_recordingsStorage->stopRecording("app closes");
        }
        playback_manager.stopPlayback();
        if (s_playbackManager == &playback_manager)
        {
            s_playbackManager = nullptr;
        }
        bindAndroidRuntimeRenderer(nullptr);
        stopUdpClient();
        transport_manager.rawBroadcastTransport().stopUsbAdapter();
        transport_manager.rawBroadcastTransport().setTransportPacketSink({});
        // The analog transport draws on the renderer, which is destroyed before it.
        transport_manager.stopMeasurementUsbAdapter();
    }

    void stopUdpClient()
    {
        transport_manager.apfpvTransport().stopUdpClient();
        std::lock_guard<std::mutex> lock(mutex);
        transport_manager.apfpvTransport().setUdpRunning(false);
    }

    mutable std::mutex mutex;
    AndroidTransportManager transport_manager;
    GsVideoRenderer renderer;
    AndroidBitmapJpegDecoder jpeg_decoder;
#if defined(GS_ENABLE_OPENIPC)
    // Before playback_manager, which plays MP4 files through it.
    gs::openipc::OpenIpcMp4Playback mp4_playback;
#endif
    AndroidPlaybackManager playback_manager;
    // Whether the last overlay update found a playback.
    bool playback_was_active = false;
    Clock::time_point last_control_packet_tp = Clock::now();
    int gs_thermal_status = 0;
    int gs_battery_percent = -1;
    std::atomic<bool> stop_background = false;
    std::unique_ptr<std::thread> background_runtime_thread;
    std::mutex raw_transport_packet_queue_mutex;
    std::deque<QueuedRawTransportPacket> raw_transport_packet_queue;
    // Signalled by the libusb completion callback for every queued packet (and on
    // shutdown) so the runtime thread processes video as soon as it arrives instead of on
    // its next periodic tick.
    std::condition_variable raw_transport_packet_cv;
    // USB arrival / dequeue time of the raw packet currently being processed by the drain
    // loop, so the latency trace measures from the radio handover and can separate the RX
    // queue wait. Default (epoch) when the packet came from another path (APFPV UDP,
    // polled transport).
    Clock::time_point current_packet_rx_tp{};
    Clock::time_point current_packet_dequeue_tp{};
};

//===================================================================================
//===================================================================================
// Feeds one already-decoded session packet through the shared Android runtime pipeline.
void processSessionPacketLocked(NativeHandle& handle,
                                const uint8_t* packet_data,
                                size_t packet_size,
                                bool restored_by_fec);

//===================================================================================
//===================================================================================
// Polls the active transport directly for session packets used by shared in-process transports.
void pollActiveTransportPacketsLocked(NativeHandle& handle);

//===================================================================================
//===================================================================================
// Periodically sends the shared connect/config control packet on in-process transports.
void pumpSharedControlPacketLocked(NativeHandle& handle, Clock::time_point now);

//===================================================================================
//===================================================================================
// Builds the outgoing APFPV control transport packets for the active session state.
std::vector<std::vector<uint8_t>> buildControlTransportPacketsLocked(NativeHandle& handle);

//===================================================================================
//===================================================================================
// Injects one encoded transport packet into the sole Android runtime decoder pipeline.
int processTransportPacket(NativeHandle& handle,
                           const uint8_t* data,
                           size_t size,
                           bool restored_by_fec,
                           int input_dbm,
                           size_t interface_index = 0);

//===================================================================================
//===================================================================================
// Processes a bounded batch of packets after libusb has returned its receive transfer.
void drainQueuedRawTransportPacketsLocked(NativeHandle& handle, size_t maximum_packet_count);

//===================================================================================
//===================================================================================
// Starts or stops the APFPV UDP backend to match the currently active transport.
void syncApfpvUdpClient(NativeHandle& handle);

//===================================================================================
//===================================================================================
// Shows what was received last after a playback, until new video comes. False if there is nothing.
bool showLastReceivedPictureLocked(NativeHandle& handle)
{
    switch (handle.transport_manager.activeKind())
    {
    case gs::core::TransportKind::Analog:
        return handle.transport_manager.analogTransport().showLastPicture();
    case gs::core::TransportKind::RawBroadcast:
    case gs::core::TransportKind::APFPV:
    case gs::core::TransportKind::TestTransport:
    {
        uint32_t frame_id = 0;
        const gs::core::VideoFrameAssembler::FrameBufferPtr jpeg = s_runtimeCore.last_picture.get(frame_id);
        if (!jpeg)
        {
            return false;
        }
        handle.jpeg_decoder.submitJpeg(jpeg, frame_id);
        return true;
    }
    default:
        // The decoder of an OpenIPC camera or an Avatar VTX lost its surface to the playback and has nothing to show before its next
        // picture. That comes only after the reception was started again, and until then the last picture of the file would look
        // like one of the camera. The measuring modes draw their own screen.
        return false;
    }
}

//===================================================================================
//===================================================================================
// Applies any deferred Android renderer invalidation requested by shared runtime code.
void applyPendingRendererInvalidation(NativeHandle& handle);

jlong toJLong(NativeHandle* handle)
{
    return reinterpret_cast<jlong>(handle);
}

NativeHandle* fromJLong(jlong handle)
{
    return reinterpret_cast<NativeHandle*>(handle);
}

jstring newJavaString(JNIEnv* env, const std::string& value)
{
    return env->NewStringUTF(value.c_str());
}

std::string fromJString(JNIEnv* env, jstring value)
{
    if (env == nullptr || value == nullptr)
    {
        return {};
    }

    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (chars == nullptr)
    {
        return {};
    }

    std::string result(chars);
    env->ReleaseStringUTFChars(value, chars);
    return result;
}

jbyteArray toJByteArray(JNIEnv* env, const std::vector<uint8_t>& bytes)
{
    jbyteArray array = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (array == nullptr || bytes.empty())
    {
        return array;
    }

    env->SetByteArrayRegion(
        array,
        0,
        static_cast<jsize>(bytes.size()),
        reinterpret_cast<const jbyte*>(bytes.data()));
    return array;
}

std::vector<uint8_t> fromJByteArray(JNIEnv* env, jbyteArray data)
{
    std::vector<uint8_t> bytes;
    if (data == nullptr)
    {
        return bytes;
    }

    const jsize size = env->GetArrayLength(data);
    if (size <= 0)
    {
        return bytes;
    }

    bytes.resize(static_cast<size_t>(size));
    env->GetByteArrayRegion(data, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
    return bytes;
}

jobjectArray toJByteArrayArray(JNIEnv* env, const std::vector<std::vector<uint8_t>>& packets)
{
    jclass byte_array_class = env->FindClass("[B");
    if (byte_array_class == nullptr)
    {
        return nullptr;
    }

    jobjectArray result = env->NewObjectArray(static_cast<jsize>(packets.size()), byte_array_class, nullptr);
    if (result == nullptr)
    {
        return nullptr;
    }

    for (size_t i = 0; i < packets.size(); ++i)
    {
        jbyteArray packet_array = toJByteArray(env, packets[i]);
        env->SetObjectArrayElement(result, static_cast<jsize>(i), packet_array);
        env->DeleteLocalRef(packet_array);
    }

    return result;
}

std::string buildInfoString()
{
    std::ostringstream out;
    out << "Native core loaded"
        << " | cfg=" << sizeof(Ground2Air_Config_Packet)
        << " | video=" << sizeof(Air2Ground_Video_Packet)
        << " | telemetry_max=" << GROUND2AIR_DATA_MAX_PAYLOAD_SIZE;
    return out.str();
}

//===================================================================================
//===================================================================================
// Appends one debug field, printing unknown when the air stats snapshot is stale.
template<typename Value>
void appendAirDebugField(std::ostringstream& out,
                         const char* name,
                         bool air_stats_valid,
                         const Value& value)
{
    out << " | " << name << "=";
    if (!air_stats_valid)
    {
        out << "?";
        return;
    }
    out << value;
}

//===================================================================================
//===================================================================================
// Builds a transport-agnostic runtime status summary for the JNI debug surface.
std::string describeHandleString(const NativeHandle& handle)
{
    const bool air_stats_valid = isAirStatsFresh(Clock::now());
    const AirStats air_stats = s_runtimeCore.session.copyLastAirStats();
    std::ostringstream out;
    out << "Session ready"
        << " | gs_id=" << s_runtimeCore.gs_device_id
        << " | transport=" << static_cast<int>(handle.transport_manager.activeKind())
        << " | connected_air=" << s_runtimeCore.session.connectedAirDeviceId()
        << " | frame_index=" << s_runtimeCore.assembler.currentFrameIndex()
        << " | got_config=" << (s_runtimeCore.session.gotConfigPacket() ? "yes" : "no")
        << " | last_event=" << static_cast<int>(s_runtimeCore.last_event_kind)
        << " | buffered_frame=" << s_runtimeCore.last_completed_frame.size()
        << " | rx_transport=" << s_runtimeCore.transport_packets_seen
        << " | rx_pass=" << s_runtimeCore.transport_packets_passed_filter
        << " | rx_drop=" << s_runtimeCore.transport_packets_filtered
        << " | rx_decoded=" << s_runtimeCore.decoded_packets_seen
        << " | dec_type=" << s_runtimeCore.last_decoded_type
        << " | dec_size=" << s_runtimeCore.last_decoded_size
        << " | dec_air=" << s_runtimeCore.last_decoded_air
        << " | dec_gs=" << s_runtimeCore.last_decoded_gs
        << " | last_block=" << s_runtimeCore.last_transport_block
        << " | last_pkt=" << s_runtimeCore.last_transport_packet_index
        << " | last_payload=" << s_runtimeCore.last_transport_payload_size
        << " | last_from=" << s_runtimeCore.last_transport_from
        << " | last_to=" << s_runtimeCore.last_transport_to
        << " | vid_frame=" << s_runtimeCore.last_video_frame_index
        << " | vid_part=" << s_runtimeCore.last_video_part_index
        << " | vid_last=" << s_runtimeCore.last_video_last_part
        << " | vid_payload=" << s_runtimeCore.last_video_payload_size;
    appendAirDebugField(out, "air_rssi", air_stats_valid, -static_cast<int>(air_stats.rssiDbm));
    appendAirDebugField(out, "queue_max", air_stats_valid, static_cast<int>(air_stats.wifi_queue_max));
    appendAirDebugField(out, "wifi_ovf", air_stats_valid, static_cast<int>(air_stats.wifi_ovf));
    appendAirDebugField(out, "air_record", air_stats_valid, static_cast<int>(air_stats.air_record_state));
    appendAirDebugField(out,
                        "resolution",
                        air_stats_valid,
                        gs::menu::getResolutionSummary(
                            s_runtimeCore.config_packet,
                            air_stats.isOV5640 != 0,
                            air_stats.isOV3660 != 0,
                            air_stats.isEsp32 != 0));
    return out.str();
}

bool tryParseVideoPacketWire(const uint8_t* packet_data,
                             size_t packet_size,
                             Air2Ground_Video_Packet& out_packet,
                             const uint8_t*& out_payload,
                             size_t& out_payload_size)
{
    out_packet = {};
    out_payload = nullptr;
    out_payload_size = 0;

    if (packet_data == nullptr || packet_size < sizeof(Air2Ground_Video_Packet))
    {
        return false;
    }

    const uint32_t declared_size = readAviLe32(packet_data + 1);
    if (declared_size < sizeof(Air2Ground_Video_Packet))
    {
        return false;
    }

    const size_t bounded_size = std::min<size_t>(declared_size, packet_size);
    if (bounded_size < sizeof(Air2Ground_Video_Packet))
    {
        return false;
    }

    out_packet.type = static_cast<Air2Ground_Header::Type>(packet_data[0]);
    out_packet.size = declared_size;
    out_packet.pong = packet_data[5];
    out_packet.version = packet_data[6];
    out_packet.crc = packet_data[7];
    out_packet.airDeviceId = readAviLe16(packet_data + 8);
    out_packet.gsDeviceId = readAviLe16(packet_data + 10);
    out_packet.resolution = static_cast<Resolution>(packet_data[12]);
    out_packet.part_index = packet_data[13] & 0x7Fu;
    out_packet.last_part = (packet_data[13] >> 7) & 0x01u;
    out_packet.frame_index = readAviLe32(packet_data + 14);

    out_payload = packet_data + sizeof(Air2Ground_Video_Packet);
    out_payload_size = bounded_size - sizeof(Air2Ground_Video_Packet);
    return true;
}

std::vector<uint8_t> makeTransportPacket(uint16_t from_device_id,
                                         uint16_t to_device_id,
                                         uint32_t block_index,
                                         uint8_t packet_index,
                                         const uint8_t* payload,
                                         size_t payload_size)
{
    constexpr size_t transport_payload_size = GROUND2AIR_MAX_MTU;
    std::vector<uint8_t> packet(sizeof(Packet_Header) + transport_payload_size, 0);
    auto* header = reinterpret_cast<Packet_Header*>(packet.data());
    header->packet_version = PACKET_VERSION;
    header->packet_signature = PACKET_SIGNATURE;
    header->fromDeviceId = from_device_id;
    header->toDeviceId = to_device_id;
    header->size = transport_payload_size;
    header->block_index = block_index;
    header->packet_index = packet_index;

    const size_t copy_size = std::min(payload_size, transport_payload_size);
    std::memcpy(packet.data() + sizeof(Packet_Header), payload, copy_size);
    return packet;
}

std::vector<std::vector<uint8_t>> buildTransportPacketsForControl(NativeHandle& handle,
                                                                  const uint8_t* payload,
                                                                  size_t payload_size)
{
    constexpr size_t transport_payload_size = GROUND2AIR_MAX_MTU;
    std::array<uint8_t, transport_payload_size> current_payload = {};
    const size_t copy_size = std::min(payload_size, transport_payload_size);
    std::memcpy(current_payload.data(), payload, copy_size);

    const uint16_t to_device_id = s_runtimeCore.session.connectedAirDeviceId();
    std::vector<std::vector<uint8_t>> packets;

    if (!s_runtimeCore.tx_block_has_first_packet)
    {
        s_runtimeCore.tx_first_packet_payload = current_payload;
        s_runtimeCore.tx_block_has_first_packet = true;
        packets.push_back(makeTransportPacket(s_runtimeCore.gs_device_id,
                                              to_device_id,
                                              s_runtimeCore.next_tx_block_index,
                                              0,
                                              current_payload.data(),
                                              transport_payload_size));
        return packets;
    }

    packets.push_back(makeTransportPacket(s_runtimeCore.gs_device_id,
                                          to_device_id,
                                          s_runtimeCore.next_tx_block_index,
                                          1,
                                          current_payload.data(),
                                          transport_payload_size));

    if (s_runtimeCore.tx_fec)
    {
        std::array<uint8_t, transport_payload_size> fec_payload = {};
        const gf* src_ptrs[2] = {
            s_runtimeCore.tx_first_packet_payload.data(),
            current_payload.data()
        };
        gf* fec_ptrs[1] = { fec_payload.data() };
        fec_encode(s_runtimeCore.tx_fec, src_ptrs, fec_ptrs, fec_block_nums() + 2, 1, transport_payload_size);

        packets.push_back(makeTransportPacket(s_runtimeCore.gs_device_id,
                                              to_device_id,
                                              s_runtimeCore.next_tx_block_index,
                                              2,
                                              fec_payload.data(),
                                              transport_payload_size));
    }

    s_runtimeCore.tx_block_has_first_packet = false;
    s_runtimeCore.next_tx_block_index++;
    return packets;
}

void syncRxDecoderStatsLocked(NativeHandle& handle)
{
    const FecBlockDecoder::Stats stats = s_runtimeCore.rx_decoder.getStats();
    s_runtimeCore.gs_stats.lastPacketIndex = stats.last_packet_index;
    s_runtimeCore.gs_stats.inUniquePacketCounter = static_cast<uint16_t>(stats.unique_packet_count);
    s_runtimeCore.gs_stats.inDublicatedPacketCounter = static_cast<uint16_t>(stats.duplicate_packet_count);
    s_runtimeCore.gs_stats.FECBlocksCounter = stats.fec_blocks_count;
    s_runtimeCore.gs_stats.FECSuccPacketIndexCounter = stats.fec_success_packet_index_sum;
}

//===================================================================================
//===================================================================================
// Applies negotiated FEC coding parameters
void ensureRxDecoderConfigLocked(NativeHandle& handle)
{
    const uint8_t config_k = s_runtimeCore.config_packet.dataChannel.fec_codec_k;
    const uint8_t config_n = s_runtimeCore.config_packet.dataChannel.fec_codec_n;

    const uint8_t effective_k = config_k > 0 ? config_k : FEC_K;
    const uint8_t effective_n = config_n > 0 ? config_n : static_cast<uint8_t>(8);
    const uint16_t effective_mtu =
        handle.transport_manager.activeKind() == gs::core::TransportKind::APFPV
            ? APFPV_AIR2GROUND_MAX_MTU
            : AIR2GROUND_MAX_MTU;

    if (s_runtimeCore.rx_decoder_k == effective_k &&
        s_runtimeCore.rx_decoder_n == effective_n &&
        s_runtimeCore.rx_decoder_mtu == effective_mtu)
    {
        return;
    }

    FecBlockDecoder::Descriptor decoder_descriptor = {};
    decoder_descriptor.coding_k = effective_k;
    decoder_descriptor.coding_n = effective_n;
    decoder_descriptor.mtu = effective_mtu;
    decoder_descriptor.reset_duration = std::chrono::milliseconds(0);
    decoder_descriptor.restart_backjump_blocks = 64;
    decoder_descriptor.max_block_queue_size = 3;
    decoder_descriptor.duplicate_window = 100;
    decoder_descriptor.interface_count = 2;

    s_runtimeCore.rx_decoder_k = effective_k;
    s_runtimeCore.rx_decoder_n = effective_n;
    s_runtimeCore.rx_decoder_mtu = effective_mtu;
    s_runtimeCore.rx_decoder.init(decoder_descriptor);
    syncRxDecoderStatsLocked(handle);
}

void processDecodedTransportPacketsLocked(NativeHandle& handle)
{
    s_runtimeCore.rx_decoder.process(Clock::now());
    syncRxDecoderStatsLocked(handle);

    std::array<uint8_t, sizeof(Packet_Header) + AIR2GROUND_MAX_MTU> decoded_buffer = {};
    size_t decoded_size = 0;
    bool decoded_restored_by_fec = false;
    while (s_runtimeCore.rx_decoder.receive(decoded_buffer.data(), decoded_size, decoded_restored_by_fec))
    {
        s_runtimeCore.decoded_packets_seen++;
        if (decoded_restored_by_fec)
        {
            s_runtimeCore.restored_transport_packets++;
        }
        processSessionPacketLocked(handle, decoded_buffer.data(), decoded_size, decoded_restored_by_fec);
    }
}

//===================================================================================
//===================================================================================
// Feeds one already-decoded session packet through the shared Android runtime pipeline.
void processSessionPacketLocked(NativeHandle& handle,
                                const uint8_t* packet_data,
                                size_t packet_size,
                                bool restored_by_fec)
{
    static gs::core::SessionEventKind s_last_logged_event_kind = gs::core::SessionEventKind::Ignore;
    static uint16_t s_last_logged_connected_air = 0;
    static bool s_last_logged_got_config = false;

    if (packet_size >= sizeof(Air2Ground_Header))
    {
        const auto* header = reinterpret_cast<const Air2Ground_Header*>(packet_data);
        s_runtimeCore.last_decoded_type = static_cast<uint32_t>(header->type);
        s_runtimeCore.last_decoded_size = header->size;
        s_runtimeCore.last_decoded_air = header->airDeviceId;
        s_runtimeCore.last_decoded_gs = header->gsDeviceId;
    }

    ProcessedSessionPacket processed_packet = {};
    processed_packet.processed_tp = Clock::now();
    processed_packet.event =
        s_runtimeCore.session.processReceivedPacket(packet_data,
                                                   packet_size,
                                                   s_runtimeCore.gs_device_id,
                                                   processed_packet.processed_tp,
                                                   handle.transport_manager.activeTransport());
    const gs::core::SessionEvent& session_event = processed_packet.event;

    s_runtimeCore.last_event_kind = session_event.kind;
    s_runtimeCore.last_packet_tp = processed_packet.processed_tp;
    s_last_packet_tp = processed_packet.processed_tp;

    const uint16_t connected_air = s_runtimeCore.session.connectedAirDeviceId();
    const bool got_config = s_runtimeCore.session.gotConfigPacket();
    if (session_event.kind != s_last_logged_event_kind ||
        connected_air != s_last_logged_connected_air ||
        got_config != s_last_logged_got_config)
    {
        LOGI("Session event={} connected_air=0x{:04x} got_config={} decoded_type={} decoded_size={} restored={}",
             static_cast<int>(session_event.kind),
             static_cast<unsigned int>(connected_air),
             got_config ? 1 : 0,
             static_cast<unsigned int>(s_runtimeCore.last_decoded_type),
             static_cast<unsigned int>(s_runtimeCore.last_decoded_size),
             restored_by_fec ? 1 : 0);
        s_last_logged_event_kind = session_event.kind;
        s_last_logged_connected_air = connected_air;
        s_last_logged_got_config = got_config;
    }

    const SessionEventPipelineDispatch dispatch = {
        {},
        {},
        {},
        {
            [&](const ProcessedVideoEvent& video_event, const VideoDispatchDecision& video_decision)
            {
                s_runtimeCore.last_video_frame_index = video_event.frame_index;
                s_runtimeCore.last_video_part_index = video_event.part_index;
                s_runtimeCore.last_video_last_part = video_event.last_part;
                s_runtimeCore.last_video_payload_size = static_cast<uint32_t>(video_event.payload_size);

                if (video_decision.restored_video_part)
                {
                    s_runtimeCore.restored_video_parts++;
                }

                const bool from_raw_queue = handle.current_packet_rx_tp != Clock::time_point{};
                gs::latency::markVideoPart(
                    video_event.frame_index,
                    from_raw_queue ? handle.current_packet_rx_tp : processed_packet.processed_tp,
                    from_raw_queue ? handle.current_packet_dequeue_tp : processed_packet.processed_tp);

                const bool playback_active = s_playbackManager != nullptr && s_playbackManager->status().active;
                const CompletedVideoFrameView& completed_frame = video_decision.completed_frame;
                if (completed_frame.has_frame)
                {
                    if (!playback_active)
                    {
                        gs::latency::markFrameComplete(completed_frame.frame_index, Clock::now());
                    }
                    // With its number, so that the frame cannot get into a recording that starts just now.
                    if (const uint32_t recording = s_recordingsStorage != nullptr ? s_recordingsStorage->runningRecording() : 0; recording != 0)
                    {
                        s_recordingsStorage->writeVideoFrame(completed_frame.data,
                                                             completed_frame.size,
                                                             completed_frame.frame_index,
                                                             {},
                                                             recording);
                    }
                    if (g_gsUDPBroadcast && g_gsUDPBroadcast->isOpen())
                    {
                        g_gsUDPBroadcast->sendVideoFrame(completed_frame.data,
                                                         completed_frame.size);
                    }
                }

                // Live video is decoded while it arrives: every part the assembler appended
                // goes to the decoder. This runs after markFrameComplete() so the latency
                // trace already knows the frame is complete when the decoder finishes it.
                const gs::core::VideoFrameAssembler::Result& frame_result = video_event.frame_result;
                if (frame_result.appendedPart && !playback_active)
                {
                    handle.jpeg_decoder.appendStreamPart(frame_result.appendedFrameIndex,
                                                         frame_result.appendedPartIndex,
                                                         frame_result.appendedData,
                                                         frame_result.appendedSize,
                                                         frame_result.appendedLastPart);
                }
            },
        }
    };
    processAndDispatchSessionEvent(processed_packet,
                                   s_runtimeCore.assembler,
                                   s_runtimeCore.session,
                                   restored_by_fec,
                                   dispatch);
    if (s_runtimeCore.session.syncConfigPacket(s_runtimeCore.config_packet))
    {
        pendingOsdFontReload();
    }
    ensureRxDecoderConfigLocked(handle);
}

//===================================================================================
//===================================================================================
// Polls the active transport directly for session packets used by shared in-process transports.
void pollActiveTransportPacketsLocked(NativeHandle& handle)
{
    gs::core::ITransport& transport = handle.transport_manager.activeTransport();
    transport.process();

    std::array<uint8_t, AIR2GROUND_MAX_MTU> packet_buffer = {};
    while (true)
    {
        size_t packet_size = packet_buffer.size();
        bool restored_by_fec = false;
        if (!transport.receive(packet_buffer.data(), packet_size, restored_by_fec))
        {
            break;
        }

        processSessionPacketLocked(handle, packet_buffer.data(), packet_size, restored_by_fec);
    }
    transport.contributeGroundStats(s_runtimeCore.gs_stats);
}

//===================================================================================
//===================================================================================
// OpenIPC modes: passes the GS UART / HXRC / BLE share input to the active OpenIPC
// transport, which sends it to the camera (or counts it as dropped where the mode has no
// uplink). Draining also keeps the input from piling up.
void forwardSerialTelemetryToOpenIpcLocked(NativeHandle& handle)
{
#if defined(GS_ENABLE_OPENIPC)
    gs::openipc::OpenIpcTransportBase* transport = handle.transport_manager.activeOpenIpcTransport();
    uint8_t buffer[gs::openipc::OpenIpcWfbLink::kMaxTelemetryPayload];
    // A few chunks per tick at most; the loop runs again within 16 ms.
    for (int chunk = 0; chunk < 8 && g_serialTelemetry->hasInput(); chunk++)
    {
        const int n = g_serialTelemetry->read(buffer, sizeof(buffer));
        if (n <= 0)
        {
            break;
        }
        if (transport != nullptr)
        {
            transport->sendTelemetryUplink(buffer, static_cast<size_t>(n));
        }
    }
#else
    (void)handle;
#endif
}

//===================================================================================
//===================================================================================
// Periodically sends the shared connect/config control packet on in-process transports.
void pumpSharedControlPacketLocked(NativeHandle& handle, Clock::time_point now)
{
    static uint32_t s_control_send_count = 0;

    // APFPV sends its own control packets; an OpenIPC camera has no esp32 session.
    if (handle.transport_manager.activeKind() == gs::core::TransportKind::APFPV ||
        gs::core::isOpenIpcTransportKind(handle.transport_manager.activeKind()))
    {
        return;
    }

    const Clock::duration control_packet_period =
        rawBroadcastControlBurstActive(now)
            ? std::chrono::milliseconds(100)
            : std::chrono::milliseconds(500);
    if (now - handle.last_control_packet_tp < control_packet_period)
    {
        return;
    }

    std::vector<uint8_t> control_payload;
    if (!tryBuildControlPacketPayload(s_runtimeCore.gs_device_id, control_payload))
    {
        handle.last_control_packet_tp = now;
        return;
    }

    handle.transport_manager.activeTransport().send(control_payload.data(), control_payload.size(), true);
    s_runtimeCore.session.addSentPackets(1);
    s_runtimeCore.session.onPingSent(now);
    handle.last_control_packet_tp = now;
    s_control_send_count++;
    if ((s_control_send_count % 4U) == 1U)
    {
        LOGI("Sent control packet count={} size={} connected_air=0x{:04x} got_config={}",
             static_cast<unsigned int>(s_control_send_count),
             control_payload.size(),
             static_cast<unsigned int>(s_runtimeCore.session.connectedAirDeviceId()),
             s_runtimeCore.session.gotConfigPacket() ? 1 : 0);
    }
}

//===================================================================================
//===================================================================================
// Starts or stops the APFPV UDP backend to match the currently active transport.
void syncApfpvUdpClient(NativeHandle& handle)
{
    bool should_stop = false;
    bool should_start = false;
    bool apfpv_active = false;
    bool udp_running = false;
    bool has_joinable_thread = false;

    {
        std::lock_guard<std::mutex> lock(handle.mutex);
        AndroidAPFPVTransport& apfpv_transport = handle.transport_manager.apfpvTransport();
        // Only the video stops during a pause, the Wi-Fi connection to the camera stays.
        apfpv_active = handle.transport_manager.activeKind() == gs::core::TransportKind::APFPV && !isReceptionPaused();
        udp_running = apfpv_transport.isUdpRunning();
        has_joinable_thread = apfpv_transport.hasJoinableUdpThread();

        should_stop = (!apfpv_active && (udp_running || has_joinable_thread)) ||
                      (apfpv_active && !udp_running && has_joinable_thread);
        should_start = apfpv_active && !udp_running && !has_joinable_thread;
    }

    if (should_stop)
    {
        LOGI("syncApfpvUdpClient stop active={} running={} joinable={}",
             apfpv_active ? 1 : 0,
             udp_running ? 1 : 0,
             has_joinable_thread ? 1 : 0);
        handle.stopUdpClient();
        return;
    }

    if (!should_start)
    {
        return;
    }

    const bool started = handle.transport_manager.apfpvTransport().startUdpClient({
        [&handle]()
        {
            std::lock_guard<std::mutex> lock(handle.mutex);
            return buildControlTransportPacketsLocked(handle);
        },
        [&handle](const uint8_t* data, size_t size)
        {
            std::lock_guard<std::mutex> lock(handle.mutex);
            processTransportPacket(handle, data, size, false, 0);
        },
        [&handle]()
        {
            std::lock_guard<std::mutex> lock(handle.mutex);
            return handle.jpeg_decoder.submittedFrameCount();
        }
    });

    if (started)
    {
        LOGI("APFPV UDP backend auto-started active={} running={} joinable={}",
             apfpv_active ? 1 : 0,
             udp_running ? 1 : 0,
             has_joinable_thread ? 1 : 0);
    }
    else
    {
        LOGW("APFPV UDP backend auto-start failed active={} running={} joinable={}",
             apfpv_active ? 1 : 0,
             udp_running ? 1 : 0,
             has_joinable_thread ? 1 : 0);
    }
}

//===================================================================================
//===================================================================================
// Applies any deferred Android renderer invalidation requested by shared runtime code.
void applyPendingRendererInvalidation(NativeHandle& handle)
{
    if (!consumeAndroidRendererInvalidateRequest())
    {
        return;
    }

    handle.renderer.invalidateDisplayedFrame();
}

int processTransportPacket(NativeHandle& handle,
                           const uint8_t* data,
                           size_t size,
                           bool /* restored_by_fec */,
                           int input_dbm,
                           size_t interface_index)
{
    static uint32_t s_transport_process_log_count = 0;

    if (data == nullptr || size == 0)
    {
        s_runtimeCore.last_event_kind = gs::core::SessionEventKind::Ignore;
        return static_cast<int>(s_runtimeCore.last_event_kind);
    }

    handle.transport_manager.apfpvTransport().setInputDbm(input_dbm);
    s_runtimeCore.last_event_kind = gs::core::SessionEventKind::Ignore;

    if (size >= sizeof(Packet_Header))
    {
        const auto* header = reinterpret_cast<const Packet_Header*>(data);
        s_runtimeCore.transport_packets_seen++;
        const size_t stats_index = std::min(interface_index, static_cast<size_t>(1));
        s_runtimeCore.gs_stats.inPacketCounterAll[stats_index]++;
        s_runtimeCore.gs_stats.inPacketCounter[stats_index]++;
        s_runtimeCore.last_transport_block = header->block_index;
        s_runtimeCore.last_transport_packet_index = header->packet_index;
        s_runtimeCore.last_transport_payload_size = header->size;
        s_runtimeCore.last_transport_from = header->fromDeviceId;
        s_runtimeCore.last_transport_to = header->toDeviceId;
    }

    s_runtimeCore.transport_packets_passed_filter++;
    s_runtimeCore.rx_decoder.pushPacket(data, size, interface_index, Clock::now());
    // Android APFPV uses a dedicated UDP RX thread. Drain the decoder and dispatch the
    // resulting session/video events here so completed frames reach the renderer queue
    // immediately instead of waiting for the next render/UI sync tick.
    processDecodedTransportPacketsLocked(handle);
    s_transport_process_log_count++;
    if ((s_transport_process_log_count % 200U) == 1U)
    {
        const FecBlockDecoder::Stats stats = s_runtimeCore.rx_decoder.getStats();
        LOGI("Transport packets={} decoded={} unique={} duplicate={} fec_blocks={} runtime_last_block={} last_packet={}",
             static_cast<unsigned int>(s_transport_process_log_count),
             static_cast<unsigned int>(s_runtimeCore.decoded_packets_seen),
             static_cast<unsigned int>(stats.unique_packet_count),
             static_cast<unsigned int>(stats.duplicate_packet_count),
             static_cast<unsigned int>(stats.fec_blocks_count),
             static_cast<unsigned int>(s_runtimeCore.last_transport_block),
             static_cast<unsigned int>(stats.last_packet_index));
    }
    return static_cast<int>(s_runtimeCore.last_event_kind);
}

//===================================================================================
//===================================================================================
// Moves queued USB receive packets into the session decoder without blocking libusb events.
void drainQueuedRawTransportPacketsLocked(NativeHandle& handle, size_t maximum_packet_count)
{
    std::deque<QueuedRawTransportPacket> queued_packets;
    {
        std::lock_guard<std::mutex> queue_lock(handle.raw_transport_packet_queue_mutex);
        handle.current_packet_dequeue_tp = Clock::now();
        const size_t packet_count = std::min(maximum_packet_count, handle.raw_transport_packet_queue.size());
        for (size_t index = 0; index < packet_count; ++index)
        {
            queued_packets.emplace_back(std::move(handle.raw_transport_packet_queue.front()));
            handle.raw_transport_packet_queue.pop_front();
        }
    }

    for (const QueuedRawTransportPacket& packet : queued_packets)
    {
        handle.current_packet_rx_tp = packet.rx_tp;
        processTransportPacket(handle,
                               packet.data.data(),
                               packet.data.size(),
                               false,
                               packet.input_dbm,
                               packet.interface_index);
    }
    handle.current_packet_rx_tp = Clock::time_point{};
    handle.current_packet_dequeue_tp = Clock::time_point{};
}

std::vector<std::vector<uint8_t>> buildControlTransportPacketsLocked(NativeHandle& handle)
{
    static uint8_t s_last_logged_config_channel = 0;
    static bool s_last_logged_config_channel_valid = false;

    std::vector<uint8_t> payload;
    if (!tryBuildControlPacketPayload(s_runtimeCore.gs_device_id, payload))
    {
        return {};
    }

    if (payload.size() == sizeof(Ground2Air_Config_Packet))
    {
        const auto* config_packet = reinterpret_cast<const Ground2Air_Config_Packet*>(payload.data());
        const uint8_t channel = config_packet->dataChannel.wifi_channel;
        if (!s_last_logged_config_channel_valid || s_last_logged_config_channel != channel)
        {
            s_last_logged_config_channel = channel;
            s_last_logged_config_channel_valid = true;
            LOGI("APFPV control config channel={} air={} gs={} apfpv={}",
                 static_cast<unsigned int>(channel),
                 static_cast<unsigned int>(config_packet->airDeviceId),
                 static_cast<unsigned int>(config_packet->gsDeviceId),
                 static_cast<int>(config_packet->misc.apfpv));
        }
    }

    auto packets = buildTransportPacketsForControl(handle, payload.data(), payload.size());
    s_runtimeCore.session.addSentPackets(packets.size());
    return packets;
}

//===================================================================================
//===================================================================================
// Converts a renderer touch action into the same ImGui key used by physical navigation.
ImGuiKey touchActionToImGuiKey(GsVideoRenderer::MenuActionKind action_kind)
{
    switch (action_kind)
    {
    case GsVideoRenderer::MenuActionKind::Up:
        return ImGuiKey_UpArrow;
    case GsVideoRenderer::MenuActionKind::Down:
        return ImGuiKey_DownArrow;
    case GsVideoRenderer::MenuActionKind::Back:
        return ImGuiKey_LeftArrow;
    case GsVideoRenderer::MenuActionKind::Right:
    case GsVideoRenderer::MenuActionKind::SelectItem:
        return ImGuiKey_RightArrow;
    case GsVideoRenderer::MenuActionKind::Activate:
        return ImGuiKey_Enter;
    case GsVideoRenderer::MenuActionKind::GsRec:
        return ImGuiKey_G;
    case GsVideoRenderer::MenuActionKind::AirRec:
        return ImGuiKey_R;
    default:
        return ImGuiKey_None;
    }
}

//===================================================================================
//===================================================================================
// Returns true when a rendered touch action is one of the repeatable D-pad controls.
bool isRepeatableRenderedTouchAction(GsVideoRenderer::MenuActionKind action_kind)
{
    switch (action_kind)
    {
    case GsVideoRenderer::MenuActionKind::Up:
    case GsVideoRenderer::MenuActionKind::Down:
    case GsVideoRenderer::MenuActionKind::Back:
    case GsVideoRenderer::MenuActionKind::Right:
        return true;

    default:
        return false;
    }
}

//===================================================================================
//===================================================================================
// Returns true when taps should be routed through rendered ImGui touch controls.
bool areRenderedTouchControlsActive(NativeHandle& handle)
{
    return handle.renderer.isMenuVisible() ||
           gs::calibration::isActive() ||
           (s_playbackManager != nullptr && s_playbackManager->status().active);
}

//===================================================================================
//===================================================================================
// Queues the ImGui key represented by a tap on rendered touch controls or menu rows.
GsVideoRenderer::MenuActionKind queueRenderedTapAsImGuiKey(NativeHandle& handle,
                                                           float tap_x,
                                                           float tap_y,
                                                           float view_width,
                                                           float view_height)
{
    if (view_width <= 0.0f || view_height <= 0.0f)
    {
        return GsVideoRenderer::MenuActionKind::None;
    }

    const GsVideoRenderer::MenuAction action = handle.renderer.dispatchTap(tap_x, tap_y);
    LOGI("queueRenderedTapAsImGuiKey tap=({:.1f},{:.1f}) action={} item={} view=({:.1f},{:.1f})",
         tap_x,
         tap_y,
         static_cast<int>(action.kind),
         action.item_index,
         view_width,
         view_height);

    const ImGuiKey tap_key = touchActionToImGuiKey(action.kind);
    if (tap_key != ImGuiKey_None)
    {
        handle.renderer.queueKeyPress(tap_key);
    }

    return action.kind;
}

//===================================================================================
//===================================================================================
// Converts Android native key codes into Dear ImGui key identifiers.
ImGuiKey androidKeyCodeToImGuiKey(int key_code)
{
    switch (key_code)
    {
    case AKEYCODE_DPAD_UP:
        return ImGuiKey_UpArrow;
    case AKEYCODE_DPAD_DOWN:
        return ImGuiKey_DownArrow;
    case AKEYCODE_DPAD_LEFT:
    case AKEYCODE_BACK:
        return ImGuiKey_LeftArrow;
    case AKEYCODE_DPAD_RIGHT:
        return ImGuiKey_RightArrow;
    case AKEYCODE_DPAD_CENTER:
    case AKEYCODE_ENTER:
        return ImGuiKey_Enter;
    case AKEYCODE_SPACE:
        return ImGuiKey_Space;
    case AKEYCODE_MENU:
        return ImGuiKey_Menu;
    case AKEYCODE_G:
        return ImGuiKey_G;
    case AKEYCODE_R:
        return ImGuiKey_R;
    default:
        return ImGuiKey_None;
    }
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_getBuildInfo(JNIEnv* env, jobject /* thiz */)
{
    return newJavaString(env, buildInfoString());
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setAssetManager(JNIEnv* env,
                                                          jobject /* thiz */,
                                                          jobject asset_manager)
{
    androidSetAssetManager(asset_manager == nullptr ? nullptr : AAssetManager_fromJava(env, asset_manager));
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setSettingsPath(JNIEnv* env,
                                                          jobject /* thiz */,
                                                          jstring path)
{
    const std::string settings_path = fromJString(env, path);
    if (settings_path.empty())
    {
        return;
    }

    s_settingsStorage.setPath(settings_path);
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setRecordingsPath(JNIEnv* env,
                                                             jobject /* thiz */,
                                                             jstring path)
{
    const std::string directory = fromJString(env, path);
    if (!directory.empty())
    {
        setAndroidRecordingsDirectory(directory);
    }
}

//===================================================================================
//===================================================================================
// Start GS with the hardware encoder selected from Android's MediaCodec list.
extern "C" JNIEXPORT jlong JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_createNativeHandle(JNIEnv* env,
                                                           jobject /* thiz */,
                                                           jint gsDeviceId,
                                                           jstring encoder,
                                                           jboolean planar)
{
    auto* handle = new NativeHandle(static_cast<uint16_t>(gsDeviceId), fromJString(env, encoder), planar == JNI_TRUE);
    handle->transport_manager.rawBroadcastTransport().setTransportPacketSink(
        [handle](const uint8_t* data, size_t size, int input_dbm, size_t interface_index)
        {
            if (handle == nullptr || data == nullptr || size == 0)
            {
                return;
            }

            QueuedRawTransportPacket packet;
            packet.data.assign(data, data + size);
            packet.input_dbm = input_dbm;
            packet.interface_index = interface_index;
            packet.rx_tp = Clock::now();

            // This callback runs from devourer's libusb completion thread. Never
            // take handle->mutex here: decoding JPEG/FEC while holding it delays
            // resubmitting the USB RX transfer and makes RTL8812EU reception stall.
            {
                std::lock_guard<std::mutex> queue_lock(handle->raw_transport_packet_queue_mutex);
                if (handle->raw_transport_packet_queue.size() >= kMaxQueuedRawTransportPackets)
                {
                    handle->raw_transport_packet_queue.pop_front();
                }
                handle->raw_transport_packet_queue.emplace_back(std::move(packet));
            }
            handle->raw_transport_packet_cv.notify_one();
        });
    handle->background_runtime_thread = std::make_unique<std::thread>(
        [handle]()
        {
            // Stats mutex used solely by processIncomingTelemetry to update
            // gs_stats.RCPeriodMax. Kept distinct from handle->mutex which is
            // already held when the call runs.
            static std::mutex s_telemetry_stats_mutex;
            while (!handle->stop_background.load())
            {
                {
                    std::lock_guard<std::mutex> lock(handle->mutex);
                    if (handle->transport_manager.activeKind() == gs::core::TransportKind::RawBroadcast &&
                        handle->transport_manager.rawBroadcastTransport().isUsbAdapterRunning())
                    {
                        pumpSharedControlPacketLocked(*handle, Clock::now());
                        processPendingRawBroadcastChannelChange(
                            handle->transport_manager.rawBroadcastTransport());
                        drainQueuedRawTransportPacketsLocked(*handle, 64);
                    }
                    else
                    {
                        // Packets captured before RAW deactivation belong to the old
                        // runtime decoder epoch and must not be replayed after returning
                        // from APFPV or channel scan mode.
                        std::lock_guard<std::mutex> queue_lock(
                            handle->raw_transport_packet_queue_mutex);
                        handle->raw_transport_packet_queue.clear();
                    }
                    // The app polls this mode only four times a second. A scan dwell of 0.3 s
                    // would last 0.75 s then, and a sweep of both bands half a minute.
                    if (gs::core::isMeasurementTransportKind(handle->transport_manager.activeKind()))
                    {
                        handle->transport_manager.activeTransport().process();
                    }
                    // Drain incoming serial telemetry (USB-UART or HXRC BLE, merged with
                    // the BLE telemetry share client's packets) and forward it to the air
                    // side. Mirrors the Linux GS runtime loop. OpenIPC cameras have no
                    // esp32 session packets: their bytes go to the camera's telemetry port.
                    if (gs::core::isOpenIpcTransportKind(handle->transport_manager.activeKind()))
                    {
                        forwardSerialTelemetryToOpenIpcLocked(*handle);
                    }
                    else if (g_serialTelemetry->hasInput())
                    {
                        s_runtimeCore.session.processIncomingTelemetry(
                            s_runtimeCore.gs_device_id,
                            handle->transport_manager.activeTransport(),
                            s_telemetry_stats_mutex,
                            s_runtimeCore.gs_stats);
                    }
                }
                // Wake as soon as the libusb callback queues a packet. A fixed 16 ms sleep
                // here used to hold the last packet of every frame for 0-16 ms (median
                // ~10 ms measured on the Oculus Go) before FEC, assembly and decode saw it.
                // The 16 ms timeout keeps the periodic work above (control packets,
                // deferred channel change, serial telemetry) running without video.
                {
                    std::unique_lock<std::mutex> queue_lock(handle->raw_transport_packet_queue_mutex);
                    handle->raw_transport_packet_cv.wait_for(
                        queue_lock,
                        std::chrono::milliseconds(16),
                        [handle]
                        {
                            return handle->stop_background.load() ||
                                   !handle->raw_transport_packet_queue.empty();
                        });
                }
            }
        });
    return toJLong(handle);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_describeHandle(JNIEnv* env,
                                                         jobject /* thiz */,
                                                         jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return newJavaString(env, "Session handle is null");
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return newJavaString(env, describeHandleString(*native_handle));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_getActiveTransportKind(JNIEnv* /* env */,
                                                                 jobject /* thiz */,
                                                                 jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return static_cast<jint>(gs::core::TransportKind::RawBroadcast);
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return static_cast<jint>(native_handle->transport_manager.activeKind());
}

//===================================================================================
//===================================================================================
// Whether the USB controllers have to keep the adapters closed.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_isReceptionPaused(JNIEnv* /* env */, jobject /* thiz */)
{
    return isReceptionPaused() ? JNI_TRUE : JNI_FALSE;
}

//===================================================================================
//===================================================================================
// The volume buttons of the Oculus Go have their own functions while a recording plays.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_isPlaybackActive(JNIEnv* /* env */, jobject /* thiz */, jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    return native_handle && native_handle->playback_manager.status().active ? JNI_TRUE : JNI_FALSE;
}

//===================================================================================
//===================================================================================
// Whether the picture stands still: paused, at the end of the file, or after an error.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_isPlaybackStopped(JNIEnv* /* env */, jobject /* thiz */, jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }
    const PlaybackStatus status = native_handle->playback_manager.status();
    return status.active && (status.broken || status.speed_multiplier == 0) ? JNI_TRUE : JNI_FALSE;
}

//===================================================================================
//===================================================================================
// Returns -1 before a live air config arrives, otherwise the config's APFPV mode as 0 or 1.
extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_getAirApfpvModeState(JNIEnv* /* env */,
                                                               jobject /* thiz */,
                                                               jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return -1;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    if (!s_runtimeCore.session.gotConfigPacket())
    {
        return -1;
    }

    return s_runtimeCore.session.copyConfigPacket().misc.apfpv != 0 ? 1 : 0;
}

//===================================================================================
//===================================================================================
// Returns the persisted APFPV preferred camera id used by shared camera selection logic.
extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_getPreferredApfpvCameraId(JNIEnv* /* env */,
                                                                    jobject /* thiz */,
                                                                    jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return 0;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return static_cast<jint>(s_groundstation_config.apfpvPreferredCameraId);
}

//===================================================================================
//===================================================================================
// Stores the selected APFPV preferred camera id used by shared menu and reconnect logic.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setPreferredApfpvCameraId(JNIEnv* /* env */,
                                                                    jobject /* thiz */,
                                                                    jlong handle,
                                                                    jint device_id)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    s_groundstation_config.apfpvPreferredCameraId = static_cast<uint16_t>(device_id);
    setApfpvPreferredCameraId(s_groundstation_config.apfpvPreferredCameraId);
    s_settingsStorage.saveGroundStationConfig();
}

//===================================================================================
//===================================================================================
// Returns whether the shared Android APFPV menu search flow is currently active.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_isApfpvMenuSearchActive(JNIEnv* /* env */,
                                                                  jobject /* thiz */,
                                                                  jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return native_handle->transport_manager.apfpvTransport().isMenuSearchActive() ? JNI_TRUE : JNI_FALSE;
}

//===================================================================================
//===================================================================================
// Returns and clears one queued Android APFPV reconnect request for the Wi-Fi controller.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_consumeApfpvReconnectRequest(JNIEnv* /* env */,
                                                                       jobject /* thiz */,
                                                                       jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return native_handle->transport_manager.apfpvTransport().consumeReconnectRequest() ? JNI_TRUE : JNI_FALSE;
}

//===================================================================================
//===================================================================================
// Returns and clears one user-requested APFPV Wi-Fi permission prompt.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_consumeApfpvWifiScanPermissionPromptRequest(JNIEnv* /* env */,
                                                                                      jobject /* thiz */,
                                                                                      jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return consumeApfpvWifiScanPermissionPromptRequest() ? JNI_TRUE : JNI_FALSE;
}

//===================================================================================
//===================================================================================
// Publishes whether APFPV discovery is blocked by missing Android permissions.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setApfpvWifiScanPermissionError(JNIEnv* /* env */,
                                                                          jobject /* thiz */,
                                                                          jlong handle,
                                                                          jboolean enabled)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    setApfpvWifiScanPermissionError(enabled == JNI_TRUE);
}

//===================================================================================
//===================================================================================
// Returns whether Android APFPV has already received any UDP packets from the camera.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_hasSeenApfpvUdpPackets(JNIEnv* /* env */,
                                                                 jobject /* thiz */,
                                                                 jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return native_handle->transport_manager.apfpvTransport().hasSeenUdpPackets() ? JNI_TRUE : JNI_FALSE;
}

//===================================================================================
//===================================================================================
// Synchronizes discovered and active APFPV camera SSIDs from the Android Wi-Fi controller.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_syncApfpvCameraState(JNIEnv* env,
                                                               jobject /* thiz */,
                                                               jlong handle,
                                                               jobjectArray discovered_ssids,
                                                               jstring active_ssid,
                                                               jint gs_rssi_dbm,
                                                               jstring connecting_ssid)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    std::vector<ApfpvCameraDescriptor> discovered_cameras;
    if (discovered_ssids != nullptr)
    {
        const jsize count = env->GetArrayLength(discovered_ssids);
        for (jsize i = 0; i < count; ++i)
        {
            auto* ssid_value = static_cast<jstring>(env->GetObjectArrayElement(discovered_ssids, i));
            const std::string ssid = fromJString(env, ssid_value);
            if (ssid_value != nullptr)
            {
                env->DeleteLocalRef(ssid_value);
            }

            const uint16_t device_id = parseApfpvCameraIdFromSsid(ssid);
            if (device_id == 0)
            {
                continue;
            }
            discovered_cameras.push_back({device_id, ssid});
        }
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    updateApfpvDiscoveredCameras(discovered_cameras);

    const std::string active_ssid_value = fromJString(env, active_ssid);
    if (!active_ssid_value.empty())
    {
        setApfpvActiveCamera(active_ssid_value);
        s_runtimeCore.gs_stats.rssiDbm[0] = static_cast<int8_t>(std::clamp(static_cast<int>(gs_rssi_dbm), -127, 0));
    }
    else
    {
        clearApfpvActiveCamera();
        s_runtimeCore.gs_stats.rssiDbm[0] = 0;
    }
    s_runtimeCore.gs_stats.rssiDbm[1] = 0;
    s_runtimeCore.gs_stats.noiseFloorDbm = 0;

    const std::string connecting_ssid_value = fromJString(env, connecting_ssid);
    native_handle->transport_manager.apfpvTransport().syncCameraState(
        discovered_cameras.size(),
        !active_ssid_value.empty(),
        connecting_ssid_value);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_pushPacket(JNIEnv* env,
                                                     jobject /* thiz */,
                                                     jlong handle,
                                                     jbyteArray data,
                                                     jboolean restoredByFec,
                                                     jint inputDbm)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return static_cast<jint>(gs::core::SessionEventKind::Ignore);
    }

    std::vector<uint8_t> bytes = fromJByteArray(env, data);
    if (bytes.empty())
    {
        std::lock_guard<std::mutex> lock(native_handle->mutex);
        s_runtimeCore.last_event_kind = gs::core::SessionEventKind::Ignore;
        return static_cast<jint>(s_runtimeCore.last_event_kind);
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return static_cast<jint>(processTransportPacket(
        *native_handle,
        bytes.data(),
        bytes.size(),
        restoredByFec == JNI_TRUE,
        static_cast<int>(inputDbm)));
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_buildControlTransportPackets(JNIEnv* env,
                                                                       jobject /* thiz */,
                                                                       jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    auto packets = buildControlTransportPacketsLocked(*native_handle);
    if (packets.empty())
    {
        return nullptr;
    }
    return toJByteArrayArray(env, packets);
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_takeCompletedFrame(JNIEnv* env,
                                                             jobject /* thiz */,
                                                             jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    if (s_runtimeCore.last_completed_frame.empty())
    {
        return nullptr;
    }

    std::vector<uint8_t> frame = std::move(s_runtimeCore.last_completed_frame);
    s_runtimeCore.last_completed_frame.clear();
    return toJByteArray(env, frame);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_startUdpClient(JNIEnv* env,
                                                         jobject /* thiz */,
                                                         jlong handle,
                                                         jstring peer_host,
                                                         jint peer_port,
                                                         jint local_port)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    const std::string peer = fromJString(env, peer_host);
    if (peer.empty())
    {
        return JNI_FALSE;
    }

    bool join_stale_thread = false;
    {
        std::lock_guard<std::mutex> lock(native_handle->mutex);
        if (native_handle->transport_manager.activeKind() != gs::core::TransportKind::APFPV)
        {
            return JNI_FALSE;
        }
        if (native_handle->transport_manager.apfpvTransport().isUdpRunning())
        {
            return JNI_FALSE;
        }
        join_stale_thread = native_handle->transport_manager.apfpvTransport().hasJoinableUdpThread();
    }

    if (join_stale_thread)
    {
        native_handle->stopUdpClient();
    }

    {
        std::lock_guard<std::mutex> lock(native_handle->mutex);
        AndroidAPFPVTransport& apfpv_transport = native_handle->transport_manager.apfpvTransport();
        if (apfpv_transport.isUdpRunning() || apfpv_transport.hasJoinableUdpThread())
        {
            return JNI_FALSE;
        }
        apfpv_transport.configureUdpEndpoint(peer, static_cast<int>(peer_port), static_cast<int>(local_port));
        apfpv_transport.clearUdpError();
    }

    const bool started = native_handle->transport_manager.apfpvTransport().startUdpClient({
        [native_handle]()
        {
            std::lock_guard<std::mutex> lock(native_handle->mutex);
            return buildControlTransportPacketsLocked(*native_handle);
        },
        [native_handle](const uint8_t* data, size_t size)
        {
            std::lock_guard<std::mutex> lock(native_handle->mutex);
            processTransportPacket(*native_handle, data, size, false, 0);
        },
        [native_handle]()
        {
            std::lock_guard<std::mutex> lock(native_handle->mutex);
            return native_handle->jpeg_decoder.submittedFrameCount();
        }
    });
    if (!started)
    {
        return JNI_FALSE;
    }
    LOGI("startUdpClient requested peer={}:{} local={}",
         peer,
         static_cast<int>(peer_port),
         static_cast<int>(local_port));
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_stopUdpClient(JNIEnv* /* env */,
                                                        jobject /* thiz */,
                                                        jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    native_handle->stopUdpClient();
}

// Starts one RTL adapter; returns AndroidRawBroadcastTransport::UsbAdapterStartResult
// (mirrored by NativeCore.RAW_USB_START_* in Kotlin).
extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_startRawBroadcastUsb(JNIEnv* /* env */,
                                                               jobject /* thiz */,
                                                               jlong handle,
                                                               jint fd,
                                                               jboolean resetBeforeInit,
                                                               jint stationSlot)
{
    using StartResult = AndroidRawBroadcastTransport::UsbAdapterStartResult;
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return static_cast<jint>(StartResult::Failed);
    }

    bool should_start = false;
    {
        std::lock_guard<std::mutex> lock(native_handle->mutex);
        // The OpenIPC modes share the RAW transport's adapters (in wfb-ng frame mode, or
        // as the APFPV station).
        should_start =
            native_handle->transport_manager.activeKind() == gs::core::TransportKind::RawBroadcast ||
            gs::core::isOpenIpcTransportKind(native_handle->transport_manager.activeKind());
    }

    if (!should_start)
    {
        return static_cast<jint>(StartResult::Failed);
    }

    return static_cast<jint>(native_handle->transport_manager.rawBroadcastTransport().startUsbAdapter(
        fd,
        resetBeforeInit == JNI_TRUE,
        stationSlot));
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setUsbLockDirectory(JNIEnv* env,
                                                              jobject /* thiz */,
                                                              jstring path)
{
    AndroidRawBroadcastTransport::setUsbLockDirectory(fromJString(env, path));
}

//===================================================================================
//===================================================================================
// Sets the directory holding the MT7612U firmware files copied out of the APK assets.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setMt7612uFirmwareDirectory(JNIEnv* env,
                                                                      jobject /* thiz */,
                                                                      jstring path)
{
    AndroidRawBroadcastTransport::setMt7612uFirmwareDirectory(fromJString(env, path));
}

//===================================================================================
//===================================================================================
// Set the writable WFB key path and the separate default copied from APK assets.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setOpenIpcKeyPaths(JNIEnv* env, jobject, jstring custom, jstring bundled)
{
#if defined(GS_ENABLE_OPENIPC)
    gs::openipc::OpenIpcWfbTransport::setKeyPaths({fromJString(env, custom), fromJString(env, bundled)});
#endif
}

//===================================================================================
//===================================================================================
// Deliver a pending native import to Android's activity poll loop.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_consumeWfbKeyRequest(JNIEnv*, jobject)
{
#if defined(GS_ENABLE_OPENIPC)
    return gs::openipc::consumeWfbKeyRequest();
#else
    return JNI_FALSE;
#endif
}

//===================================================================================
//===================================================================================
// Copy the bounded binary selection before returning from the Android callback.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_finishWfbKeyRequest(JNIEnv* env, jobject, jbyteArray bytes, jstring error)
{
#if defined(GS_ENABLE_OPENIPC)
    gs::openipc::WfbKeyInput input;
    input.error = fromJString(env, error);
    if (bytes != nullptr && env->GetArrayLength(bytes) == 64)
    {
        input.bytes.resize(64);
        env->GetByteArrayRegion(bytes, 0, 64, reinterpret_cast<jbyte*>(input.bytes.data()));
    }
    gs::openipc::finishWfbKeyRequest(std::move(input));
#endif
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_stopRawBroadcastUsb(JNIEnv* /* env */,
                                                              jobject /* thiz */,
                                                              jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    native_handle->transport_manager.rawBroadcastTransport().stopUsbAdapter();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_isRawBroadcastUsbRunning(JNIEnv* /* env */,
                                                                   jobject /* thiz */,
                                                                   jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    return native_handle->transport_manager.rawBroadcastTransport().isUsbAdapterRunning() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_getRawBroadcastUsbAdapterCount(JNIEnv* /* env */,
                                                                         jobject /* thiz */,
                                                                         jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return 0;
    }

    return static_cast<jint>(
        native_handle->transport_manager.rawBroadcastTransport().activeUsbAdapterCount());
}

//===================================================================================
//===================================================================================
// Number of the adapter that the user chose for the active mode that opens only one, 0 = the most suitable one.
extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_getChosenAdapter(JNIEnv* /* env */, jobject /* thiz */, jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return 0;
    }
    std::lock_guard<std::mutex> lock(native_handle->mutex);
    const AndroidWifiScanTransport* transport = native_handle->transport_manager.activeMeasurementTransport();
    return transport != nullptr ? transport->chosenAdapter() : 0;
}

//===================================================================================
//===================================================================================
// Models of the connected adapters for the menu of the active mode that opens only one, empty = not connected.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setConnectedAdapters(JNIEnv* env,
                                                               jobject /* thiz */,
                                                               jlong handle,
                                                               jstring model1,
                                                               jstring model2)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }
    std::vector<std::string> models = {fromJString(env, model1), fromJString(env, model2)};
    std::lock_guard<std::mutex> lock(native_handle->mutex);
    if (AndroidWifiScanTransport* transport = native_handle->transport_manager.activeMeasurementTransport())
    {
        transport->setConnectedAdapters(std::move(models));
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_startWifiScanUsb(JNIEnv* /* env */,
                                                           jobject /* thiz */,
                                                           jlong handle,
                                                           jint fd,
                                                           jint slot)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    AndroidWifiScanTransport* transport = nullptr;
    {
        std::lock_guard<std::mutex> lock(native_handle->mutex);
        transport = native_handle->transport_manager.activeMeasurementTransport();
    }

    return transport != nullptr && transport->startUsbAdapter(fd, slot) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_stopWifiScanUsb(JNIEnv* /* env */,
                                                          jobject /* thiz */,
                                                          jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    native_handle->transport_manager.stopMeasurementUsbAdapter();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_isWifiScanUsbRunning(JNIEnv* /* env */,
                                                               jobject /* thiz */,
                                                               jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    const AndroidWifiScanTransport* transport = native_handle->transport_manager.activeMeasurementTransport();
    return transport != nullptr && transport->isUsbAdapterRunning() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setVideoUdpOutput(JNIEnv* env,
                                                            jobject /* thiz */,
                                                            jlong /* handle */,
                                                            jstring addr,
                                                            jint port)
{
    const std::string addr_str = fromJString(env, addr);
    if (addr_str.empty() || port <= 0)
    {
        return JNI_FALSE;
    }

    const bool ok = g_gsUDPBroadcast->init(addr_str, static_cast<int>(port));
    LOGI("setVideoUdpOutput addr={} port={} ok={}",
         addr_str,
         static_cast<int>(port),
         ok ? 1 : 0);
    return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_isUdpClientRunning(JNIEnv* /* env */,
                                                             jobject /* thiz */,
                                                             jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return native_handle->transport_manager.apfpvTransport().isUdpRunning() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_getLastEventKind(JNIEnv* /* env */,
                                                           jobject /* thiz */,
                                                           jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return static_cast<jint>(gs::core::SessionEventKind::Ignore);
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return static_cast<jint>(s_runtimeCore.last_event_kind);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_getScreenAspectRatio(JNIEnv* /* env */,
                                                               jobject /* thiz */,
                                                               jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return 0;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    return s_runtimeCore.groundstation_config.screenAspectRatio == ScreenAspectRatio::STRETCH ? 0 : 1;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_isVrModeEnabled(JNIEnv* /* env */,
                                                          jobject /* thiz */,
                                                          jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    return s_runtimeCore.groundstation_config.vrMode ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setRendererScreenMode(JNIEnv* /* env */,
                                                                jobject /* thiz */,
                                                                jlong handle,
                                                                jint screen_mode)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    native_handle->renderer.setScreenMode(std::clamp(static_cast<int>(screen_mode), 0, 2));
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setRendererVrMode(JNIEnv* /* env */,
                                                            jobject /* thiz */,
                                                            jlong handle,
                                                            jboolean enabled)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    native_handle->renderer.setVrMode(enabled == JNI_TRUE);
}

//===================================================================================
//===================================================================================
// Per UI poll: runs the transport and session work under the native-handle lock and
// hands the resulting overlay, frame UI state and OSD font to the renderer.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_syncRendererOverlay(JNIEnv* env,
                                                              jobject /* thiz */,
                                                              jlong handle,
                                                              jstring build_info)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    const std::string info = fromJString(env, build_info);
    RuntimeSyncState sync_state;
    gs::imgui::TopOverlayData overlay_input = {};
    std::optional<std::string> reloaded_font;
    syncApfpvUdpClient(*native_handle);
    applyPendingRendererInvalidation(*native_handle);
    bool clear_playback_picture = false;
    {
        std::lock_guard<std::mutex> lock(native_handle->mutex);
        const bool playback_active = native_handle->playback_manager.status().active;
        pumpSharedControlPacketLocked(*native_handle, Clock::now());
        if (native_handle->transport_manager.activeKind() != gs::core::TransportKind::APFPV)
        {
            pollActiveTransportPacketsLocked(*native_handle);
        }
        const AndroidBitmapJpegDecoder::DecodeStats decode_stats = native_handle->jpeg_decoder.consumeStats();
        RuntimeSyncParams sync_params = {};
        sync_params.decode_stats.input_submitted_count = decode_stats.input_submitted_count;
        sync_params.decode_stats.decoded_count = decode_stats.decoded_count;
        sync_params.decode_stats.overwritten_pending_count = decode_stats.overwritten_pending_count;
        sync_params.decode_stats.broken_frames = decode_stats.broken_frames;
        sync_params.decode_stats.decoded_total_ms = decode_stats.decoded_total_ms;
        sync_params.decode_stats.decoded_min_ms = decode_stats.decoded_min_ms;
        sync_params.decode_stats.decoded_max_ms = decode_stats.decoded_max_ms;
        const GsVideoRenderer::RendererStats renderer_stats = native_handle->renderer.consumeStats();
        sync_params.renderer_stats.upload_count = renderer_stats.upload_count;
        sync_params.renderer_stats.upload_total_ms = renderer_stats.upload_total_ms;
        sync_params.renderer_stats.upload_min_ms = renderer_stats.upload_min_ms;
        sync_params.renderer_stats.upload_max_ms = renderer_stats.upload_max_ms;
        sync_params.renderer_stats.swap_count = renderer_stats.swap_count;
        sync_params.renderer_stats.swap_total_ms = renderer_stats.swap_total_ms;
        sync_params.renderer_stats.swap_min_ms = renderer_stats.swap_min_ms;
        sync_params.renderer_stats.swap_max_ms = renderer_stats.swap_max_ms;
        sync_params.renderer_stats.gpu_wait_last_ms = renderer_stats.gpu_wait_last_ms;
        sync_params.renderer_stats.gpu_wait_max_ms = renderer_stats.gpu_wait_max_ms;
        sync_params.renderer_stats.discarded_pending_count = renderer_stats.discarded_pending_count;
        sync_params.build_info = info;
        sync_params.osd_font_name = s_flightOSD.currentFontName();
        const AndroidAPFPVTransport& apfpv_transport = native_handle->transport_manager.apfpvTransport();
        if (native_handle->transport_manager.activeKind() == gs::core::TransportKind::APFPV)
        {
            s_runtimeCore.session.setCompletedFrameCounts(
                apfpv_transport.receivedCompletedFrames(),
                apfpv_transport.restoredCompletedFrames());
        }
        sync_params.is_dual =
            native_handle->transport_manager.activeKind() == gs::core::TransportKind::RawBroadcast &&
            native_handle->transport_manager.rawBroadcastTransport().activeUsbAdapterCount() > 1;
        sync_params.osd_font_error = s_flightOSD.isFontError();
        sync_state = collectRuntimeSyncState(s_runtimeCore, sync_params, overlay_input);
#if defined(GS_ENABLE_OPENIPC)
        if (const gs::openipc::OpenIpcTransportBase* openipc =
                native_handle->transport_manager.activeOpenIpcTransport())
        {
            overlay_input.external_link_chips = openipc->overlayChips();
            overlay_input.external_video_quality = openipc->videoQuality();
        }
#endif
        if (native_handle->transport_manager.activeKind() == gs::core::TransportKind::Analog)
        {
            AndroidAnalogTransport& analog = native_handle->transport_manager.analogTransport();
            overlay_input.external_link_chips = analog.overlayChips();
            overlay_input.external_video_quality = analog.videoQuality();
            if (gs::analog::takeChannelFound())
            {
                s_settingsStorage.saveGroundStationConfig();
            }
        }
#if defined(GS_ENABLE_AVATAR)
        if (native_handle->transport_manager.activeKind() == gs::core::TransportKind::Avatar)
        {
            const AndroidAvatarTransport& avatar = native_handle->transport_manager.avatarTransport();
            overlay_input.external_link_chips = avatar.overlayChips();
            overlay_input.external_video_quality = avatar.videoQuality();
            overlay_input.air_record = gs::avatar::vtxReport().recording;
            if (gs::avatar::takeUnsaved())
            {
                s_settingsStorage.saveGroundStationConfig();
            }
        }
#endif
        if (native_handle->playback_was_active && !playback_active)
        {
            // Without a reception nothing else would take the place of the playback's last picture.
            clear_playback_picture = !showLastReceivedPictureLocked(*native_handle);
        }
        native_handle->playback_was_active = playback_active;
        processPendingSelectedTransportReconnect();
        // Resolved under the lock that guards the settings, the configuration and the
        // transport mode (the menu changes them under it); applied below, outside it.
        reloaded_font = processPendingOsdFontReload(s_runtimeCore.config_packet);
        // Under the lock: the message reads transport state (search, channel) that the
        // menu changes under it.
        // There is nothing to say about radios that are closed on purpose.
        overlay_input.transport_message = isReceptionPaused() ? std::string{} :
            native_handle->transport_manager.activeTransport().getTransportMessage();
        overlay_input.no_ping = overlay_input.no_ping && !isReceptionPaused();
    }
    if (clear_playback_picture)
    {
        native_handle->renderer.invalidateDisplayedFrame();
        // Without the last received picture its flight OSD goes too, until the camera sends a new one.
        native_handle->renderer.clearFlightOsd();
    }
    overlay_input.gs_thermal_status = native_handle->gs_thermal_status;
    overlay_input.battery_percent = native_handle->gs_battery_percent;
    native_handle->renderer.setFlightOsdFont(sync_state.osd_font_name);
    if (reloaded_font.has_value())
    {
        native_handle->renderer.setFlightOsdFont(*reloaded_font);
    }
    native_handle->renderer.setOverlayInput(overlay_input);
    native_handle->renderer.setFrameUiState(sync_state.frame_ui_state);
    native_handle->renderer.setOverlayStatsSnapshot(sync_state.overlay_stats_snapshot);
}

//===================================================================================
//===================================================================================
// Stores the latest Android thermal status enum for overlay rendering and legacy stats.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setThermalStatus(JNIEnv* /* env */,
                                                           jobject /* thiz */,
                                                           jlong handle,
                                                           jint thermal_status)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    native_handle->gs_thermal_status = std::max(0, static_cast<int>(thermal_status));
    setAndroidThermalStatus(native_handle->gs_thermal_status);
}

//===================================================================================
//===================================================================================
// Stores the latest Android battery level for overlay rendering.
extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setBatteryPercent(JNIEnv* /* env */,
                                                            jobject /* thiz */,
                                                            jlong handle,
                                                            jint battery_percent)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    native_handle->gs_battery_percent = battery_percent;
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_handleTap(JNIEnv* /* env */,
                                                    jobject /* thiz */,
                                                    jlong handle,
                                                    jfloat x,
                                                    jfloat y,
                                                    jfloat view_width,
                                                    jfloat view_height)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    const float tap_x = static_cast<float>(x);
    const float tap_y = static_cast<float>(y);
    if (static_cast<float>(view_width) <= 0.0f || static_cast<float>(view_height) <= 0.0f)
    {
        return;
    }
    if (!areRenderedTouchControlsActive(*native_handle))
    {
        native_handle->renderer.queueKeyPress(ImGuiKey_Enter);
        return;
    }

    queueRenderedTapAsImGuiKey(*native_handle,
                               tap_x,
                               tap_y,
                               static_cast<float>(view_width),
                               static_cast<float>(view_height));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_handleTouchDown(JNIEnv* /* env */,
                                                          jobject /* thiz */,
                                                          jlong handle,
                                                          jfloat x,
                                                          jfloat y,
                                                          jfloat view_width,
                                                          jfloat view_height)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    if (static_cast<float>(view_width) <= 0.0f || static_cast<float>(view_height) <= 0.0f)
    {
        return JNI_FALSE;
    }

    if (!areRenderedTouchControlsActive(*native_handle))
    {
        native_handle->renderer.queueKeyPress(ImGuiKey_Enter);
        return JNI_FALSE;
    }

    const GsVideoRenderer::MenuActionKind action_kind =
        queueRenderedTapAsImGuiKey(*native_handle,
                                   static_cast<float>(x),
                                   static_cast<float>(y),
                                   static_cast<float>(view_width),
                                   static_cast<float>(view_height));
    return isRepeatableRenderedTouchAction(action_kind) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_handleKey(JNIEnv* /* env */,
                                                    jobject /* thiz */,
                                                    jlong handle,
                                                    jint key_code)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    const ImGuiKey imgui_key = androidKeyCodeToImGuiKey(static_cast<int>(key_code));
    if (imgui_key == ImGuiKey_None)
    {
        return JNI_FALSE;
    }

    native_handle->renderer.queueKeyPress(imgui_key);
    return JNI_TRUE;
}

//===================================================================================
//===================================================================================
// True while left and right have no use and may open the menu instead: the menu is closed and
// neither a playback nor a lens calibration nor the spectrum nor the analog channels take them.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_canOpenMenu(JNIEnv* /* env */,
                                                     jobject /* thiz */,
                                                     jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }
    const bool taken = areRenderedTouchControlsActive(*native_handle) ||
                       currentTransportKind() == gs::core::TransportKind::Spectrum ||
                       currentTransportKind() == gs::core::TransportKind::Analog;
    return taken ? JNI_FALSE : JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_setRenderSurface(JNIEnv* env,
                                                           jobject /* thiz */,
                                                           jlong handle,
                                                           jobject surface)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

#if defined(GS_HEADSET)
    // In headset builds the renderer's GL backend (android_surface_backend_offscreen)
    // is pbuffer-only — it ignores the window pointer. A null Surface from Kotlin
    // maps to a non-null sentinel here so the surface backend treats it as
    // "(re-)init EGL"; the matching clearRenderSurface
    // JNI calls renderer.clearSurface() which sends null and tears EGL down.
    ANativeWindow* window = (surface != nullptr)
        ? ANativeWindow_fromSurface(env, surface)
        : reinterpret_cast<ANativeWindow*>(0x1);
#else
    // The window backend dereferences the ANativeWindow, so a null Surface is a
    // no-op rather than a teardown request; teardown goes through clearRenderSurface.
    if (surface == nullptr)
    {
        return;
    }
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
#endif
    native_handle->renderer.setSurface(window);
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_clearRenderSurface(JNIEnv* /* env */,
                                                             jobject /* thiz */,
                                                             jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    native_handle->renderer.clearSurface();
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_submitVideoFrame(JNIEnv* env,
                                                           jobject /* thiz */,
                                                           jlong handle,
                                                           jobject rgba,
                                                           jint width,
                                                           jint height,
                                                           jint stride)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr || rgba == nullptr)
    {
        return;
    }

    auto* data = static_cast<uint8_t*>(env->GetDirectBufferAddress(rgba));
    const jlong capacity = env->GetDirectBufferCapacity(rgba);
    if (data == nullptr || capacity <= 0)
    {
        return;
    }

    native_handle->renderer.submitFrame(
        data,
        static_cast<size_t>(capacity),
        static_cast<int>(width),
        static_cast<int>(height),
        static_cast<int>(stride),
        0);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_consumeExitRequested(JNIEnv* /* env */,
                                                               jobject /* thiz */,
                                                               jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    const bool requested = s_runtimeCore.exit_requested;
    s_runtimeCore.exit_requested = false;
    return requested ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_resetSession(JNIEnv* /* env */,
                                                       jobject /* thiz */,
                                                       jlong handle)
{
    NativeHandle* native_handle = fromJLong(handle);
    if (native_handle == nullptr)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(native_handle->mutex);
    s_runtimeCore.resetTransportRuntime(native_handle->transport_manager.activeTransport(), Clock::now());
    native_handle->last_control_packet_tp = Clock::now();
    gs::menu::g_osdMenuController.close();
}


extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_destroyHandle(JNIEnv* /* env */,
                                                        jobject /* thiz */,
                                                        jlong handle)
{
    delete fromJLong(handle);
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_serialTelemetryOnOpen(JNIEnv* /* env */,
                                                                jclass /* clazz */)
{
    g_androidSerialTelemetry.onJavaOpened();
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_serialTelemetryOnClose(JNIEnv* /* env */,
                                                                 jclass /* clazz */)
{
    g_androidSerialTelemetry.onJavaClosed();
}

extern "C" JNIEXPORT void JNICALL
Java_com_esp32camfpv_gscommon_NativeCore_serialTelemetryOnBytes(JNIEnv* env,
                                                                 jclass /* clazz */,
                                                                 jbyteArray data,
                                                                 jint length)
{
    if (data == nullptr || length <= 0)
    {
        return;
    }
    const jsize jlen = env->GetArrayLength(data);
    const jsize n = std::min<jsize>(jlen, length);
    jbyte* ptr = env->GetByteArrayElements(data, nullptr);
    if (ptr == nullptr)
    {
        return;
    }
    g_androidSerialTelemetry.onJavaBytesReceived(reinterpret_cast<const uint8_t*>(ptr),
                                                 static_cast<size_t>(n));
    env->ReleaseByteArrayElements(data, ptr, JNI_ABORT);
}
