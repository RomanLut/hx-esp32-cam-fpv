#include "android_serial_telemetry.h"

#include <jni.h>
#include <algorithm>
#include <atomic>
#include <cstring>

#include "android_gs_jni_names.h"
#include "android_jni_shared.h"
#include "gs_runtime_config.h"
#include "gs_shared_state.h"
#include "Log.h"

AndroidSerialTelemetry g_androidSerialTelemetry;

namespace
{
std::mutex g_uart_list_mutex;
std::vector<std::string> g_uart_list;

// Snapshot of the telemetry link settings for the Kotlin controller; see
// publishTelemetryLinkConfig().
std::mutex g_link_config_mutex;
std::string g_link_config_uart = "auto";
int g_link_config_hxrc_key = 0;
int g_link_config_share_mode = static_cast<int>(BleTelemetryShareMode::Off);
}  // namespace

void publishAndroidTelemetryUartList(const std::vector<std::string>& uarts)
{
    std::lock_guard<std::mutex> lock(g_uart_list_mutex);
    g_uart_list = uarts;
}

std::vector<std::string> copyAndroidTelemetryUartList()
{
    std::lock_guard<std::mutex> lock(g_uart_list_mutex);
    return g_uart_list;
}

namespace
{

// JNI handles for calling NativeCore.serialTelemetryWrite([B) and
// NativeCore.bleTelemetryShareWrite([B) from C++. Resolved once during JNI_OnLoad.
// Cannot be resolved lazily from an AttachCurrentThread'ed thread: that env uses the
// system class loader and FindClass(ANDROID_GS_NATIVE_CORE_CLASS) returns null.
jclass g_native_core_class = nullptr;
jmethodID g_write_method = nullptr;
jmethodID g_share_write_method = nullptr;

// BLE support published by BleTelemetryShare (Kotlin) on every sync.
std::atomic<bool> g_share_supported{false};
// True while the share client subscribed to notifications; gates the JNI call made for
// every air-to-GS telemetry payload.
std::atomic<bool> g_share_notifying{false};

//===================================================================================
//===================================================================================
// Calls a static NativeCore method taking one byte[] from any native thread, attaching
// the thread to the JVM for the duration of the call when needed.
void callNativeCoreBytesMethod(jmethodID method, const uint8_t* data, size_t size)
{
    if (g_native_core_class == nullptr || method == nullptr)
    {
        return;
    }
    JavaVM* vm = androidGetJavaVm();
    if (vm == nullptr)
    {
        return;
    }

    JNIEnv* env = nullptr;
    bool didAttach = false;
    const jint envResult = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envResult == JNI_EDETACHED)
    {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK)
        {
            return;
        }
        didAttach = true;
    }
    else if (envResult != JNI_OK || env == nullptr)
    {
        return;
    }

    jbyteArray arr = env->NewByteArray(static_cast<jsize>(size));
    if (arr != nullptr)
    {
        env->SetByteArrayRegion(arr, 0, static_cast<jsize>(size), reinterpret_cast<const jbyte*>(data));
        env->CallStaticVoidMethod(g_native_core_class, method, arr);
        env->DeleteLocalRef(arr);
    }
    if (env->ExceptionCheck())
    {
        env->ExceptionClear();
    }

    if (didAttach)
    {
        vm->DetachCurrentThread();
    }
}

}  // namespace

//===================================================================================
//===================================================================================
// Resolves the NativeCore class and its byte-sink methods; called from JNI_OnLoad.
void initSerialTelemetryJniRefs(JNIEnv* env)
{
    if (env == nullptr || g_native_core_class != nullptr)
    {
        return;
    }
    jclass local = env->FindClass(ANDROID_GS_NATIVE_CORE_CLASS);
    if (local == nullptr)
    {
        if (env->ExceptionCheck())
        {
            env->ExceptionClear();
        }
        return;
    }
    g_native_core_class = static_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    g_write_method = env->GetStaticMethodID(g_native_core_class, "serialTelemetryWrite", "([B)V");
    g_share_write_method = env->GetStaticMethodID(g_native_core_class, "bleTelemetryShareWrite", "([B)V");
    if (env->ExceptionCheck())
    {
        env->ExceptionClear();
    }
}

//===================================================================================
//===================================================================================
// The Java controller is the source of truth for whether the port is open.
bool AndroidSerialTelemetry::init(const std::string& /*port_name*/)
{
    // Consumers only check isOpen() before reading/writing.
    return true;
}

//===================================================================================
//===================================================================================
// True while the Java side has a USB UART or the HXRC BLE link open.
bool AndroidSerialTelemetry::isOpen() const
{
    return m_open.load(std::memory_order_acquire);
}

//===================================================================================
//===================================================================================
// Uplink bytes can come from the telemetry UART and from the BLE share client.
bool AndroidSerialTelemetry::hasInput() const
{
    return m_open.load(std::memory_order_acquire) || m_share_open.load(std::memory_order_acquire) ||
           m_test_input.load(std::memory_order_acquire);
}

//===================================================================================
//===================================================================================
// Drains merged uplink bytes. Queued share packets are released here too, so they go
// out when the UART stream stalls inside a packet or no UART is open at all.
int AndroidSerialTelemetry::read(uint8_t* buf, size_t max_bytes)
{
    if (buf == nullptr || max_bytes == 0)
    {
        return 0;
    }
    std::lock_guard<std::mutex> lock(m_rx_mutex);
    m_merger.flush(m_rx_buffer, MavlinkStreamMerger::Clock::now());
    if (m_rx_buffer.empty())
    {
        m_test_input.store(false, std::memory_order_release);
        return 0;
    }
    const size_t n = std::min(max_bytes, m_rx_buffer.size());
    std::memcpy(buf, m_rx_buffer.data(), n);
    m_rx_buffer.erase(m_rx_buffer.begin(), m_rx_buffer.begin() + n);
    return static_cast<int>(n);
}

//===================================================================================
//===================================================================================
// Forwards outbound telemetry bytes to the open Java port.
void AndroidSerialTelemetry::write(const uint8_t* data, size_t size)
{
    if (data == nullptr || size == 0 || !isOpen())
    {
        return;
    }
    callNativeCoreBytesMethod(g_write_method, data, size);
}

//===================================================================================
//===================================================================================
// The Java side opened a telemetry UART.
void AndroidSerialTelemetry::onJavaOpened()
{
    {
        std::lock_guard<std::mutex> lock(m_rx_mutex);
        // Leftover bytes are stale only when nobody was reading; while the share client
        // is connected the buffer is drained continuously and may hold its packets.
        if (!m_share_open.load(std::memory_order_acquire))
        {
            m_rx_buffer.clear();
        }
        m_rx_buffer.reserve(kRxRingCapacity);
        m_merger.resetPrimary();
    }
    m_open.store(true, std::memory_order_release);
    LOGI("AndroidSerialTelemetry: port opened");
}

//===================================================================================
//===================================================================================
// The Java side closed the telemetry UART.
void AndroidSerialTelemetry::onJavaClosed()
{
    m_open.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(m_rx_mutex);
    if (!m_share_open.load(std::memory_order_acquire))
    {
        m_rx_buffer.clear();
    }
    m_merger.resetPrimary();
    LOGI("AndroidSerialTelemetry: port closed");
}

//===================================================================================
//===================================================================================
// Bytes from the telemetry UART: passed through at once, share packets inserted at
// the packet borders found in them.
void AndroidSerialTelemetry::onJavaBytesReceived(const uint8_t* data, size_t size)
{
    if (data == nullptr || size == 0)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_rx_mutex);
    m_merger.pushPrimary(data, size, m_rx_buffer, MavlinkStreamMerger::Clock::now());
    trimRxOverflowLocked();
}

//===================================================================================
//===================================================================================
// MCP test hook: queues bytes as UART input; hasInput() reports them until read.
void AndroidSerialTelemetry::onTestBytesReceived(const uint8_t* data, size_t size)
{
    if (data == nullptr || size == 0)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_rx_mutex);
    m_merger.pushPrimary(data, size, m_rx_buffer, MavlinkStreamMerger::Clock::now());
    trimRxOverflowLocked();
    m_test_input.store(true, std::memory_order_release);
}

//===================================================================================
//===================================================================================
// A phone connected to the BLE telemetry share.
void AndroidSerialTelemetry::onShareClientOpened()
{
    std::lock_guard<std::mutex> lock(m_rx_mutex);
    m_merger.resetSecondary();
    if (!m_open.load(std::memory_order_acquire))
    {
        m_rx_buffer.clear();
    }
    m_share_open.store(true, std::memory_order_release);
    LOGI("AndroidSerialTelemetry: BLE share client uplink open");
}

//===================================================================================
//===================================================================================
// The phone disconnected from the BLE telemetry share, or the share became read-only;
// its partial packet is dropped.
void AndroidSerialTelemetry::onShareClientClosed()
{
    std::lock_guard<std::mutex> lock(m_rx_mutex);
    m_share_open.store(false, std::memory_order_release);
    m_merger.resetSecondary();
    LOGI("AndroidSerialTelemetry: BLE share client uplink closed");
}

//===================================================================================
//===================================================================================
// Bytes the phone wrote: reassembled into MAVLink packets and merged into the uplink.
// m_share_open is set and cleared under m_rx_mutex, so bytes of a client whose close was
// already reported can never reach the merger.
void AndroidSerialTelemetry::onShareBytesReceived(const uint8_t* data, size_t size)
{
    if (data == nullptr || size == 0)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_rx_mutex);
    if (!m_share_open.load(std::memory_order_acquire))
    {
        return;
    }
    m_merger.pushSecondary(data, size, m_rx_buffer, MavlinkStreamMerger::Clock::now());
    trimRxOverflowLocked();
}

//===================================================================================
//===================================================================================
// Drops the oldest bytes if the consumer can't keep up; telemetry is best-effort.
void AndroidSerialTelemetry::trimRxOverflowLocked()
{
    if (m_rx_buffer.size() > kRxRingCapacity)
    {
        const size_t overflow = m_rx_buffer.size() - kRxRingCapacity;
        m_rx_buffer.erase(m_rx_buffer.begin(), m_rx_buffer.begin() + overflow);
    }
}

//===================================================================================
//===================================================================================
// gs_runtime_config.h implementations for Android. Listing comes from the Java
// controller's published snapshot. Apply is a no-op since the Kotlin side polls
// every 3 s and reacts to attach/detach broadcasts on its own.
std::vector<std::string> listAvailableTelemetryUarts()
{
    return copyAndroidTelemetryUartList();
}

std::string getTelemetryUartDisplayLabel(const std::string& identifier)
{
    return identifier;
}

void applySelectedTelemetryUart()
{
    // The Kotlin SerialTelemetryUsbController re-reads s_groundstation_config
    // .telemetryUart on each sync (every 3 s + on USB broadcasts). It will
    // close a non-matching open port and open a matching one without any
    // explicit call from C++.
}

//===================================================================================
//===================================================================================
// JNI bindings shared by both Android apps. Both resolve to the same exported
// symbol names because NativeCore lives in the neutral com.esp32camfpv.gscommon
// package; see android_gs_jni_names.h.
extern "C" JNIEXPORT void JNICALL
ANDROID_GS_JNI(publishTelemetryUarts)(JNIEnv* env, jclass /* clazz */, jobjectArray uarts)
{
    std::vector<std::string> out;
    if (uarts != nullptr)
    {
        const jsize n = env->GetArrayLength(uarts);
        out.reserve(static_cast<size_t>(n));
        for (jsize i = 0; i < n; i++)
        {
            jstring js = static_cast<jstring>(env->GetObjectArrayElement(uarts, i));
            if (js == nullptr) continue;
            const char* cs = env->GetStringUTFChars(js, nullptr);
            if (cs != nullptr)
            {
                out.emplace_back(cs);
                env->ReleaseStringUTFChars(js, cs);
            }
            env->DeleteLocalRef(js);
        }
    }
    publishAndroidTelemetryUartList(out);
}

//===================================================================================
//===================================================================================
// Copies the telemetry link settings into the snapshot getTelemetryLinkConfig() returns.
// Called after settings load and from the menu (render thread, menu mutex held) after
// each change.
void publishTelemetryLinkConfig()
{
    std::lock_guard<std::mutex> lock(g_link_config_mutex);
    g_link_config_uart = s_groundstation_config.telemetryUart;
    g_link_config_hxrc_key = static_cast<int>(s_groundstation_config.hxrcBleKey);
    g_link_config_share_mode = static_cast<int>(s_groundstation_config.bleTelemetryShare);
}

//===================================================================================
//===================================================================================
// Returns { telemetry UART selection, HXRC BLE key, BLE telemetry share mode } as one
// consistent snapshot; see NativeCore.getTelemetryLinkConfig().
extern "C" JNIEXPORT jobjectArray JNICALL
ANDROID_GS_JNI(getTelemetryLinkConfig)(JNIEnv* env, jclass /* clazz */)
{
    std::string uart;
    int key = 0;
    int share_mode = 0;
    {
        std::lock_guard<std::mutex> lock(g_link_config_mutex);
        uart = g_link_config_uart;
        key = g_link_config_hxrc_key;
        share_mode = g_link_config_share_mode;
    }
    jclass string_class = env->FindClass("java/lang/String");
    if (string_class == nullptr)
    {
        return nullptr;
    }
    jobjectArray result = env->NewObjectArray(3, string_class, nullptr);
    env->DeleteLocalRef(string_class);
    if (result == nullptr)
    {
        return nullptr;
    }
    const std::string values[3] = { uart, std::to_string(key), std::to_string(share_mode) };
    for (jsize i = 0; i < 3; i++)
    {
        jstring s = env->NewStringUTF(values[i].c_str());
        if (s == nullptr)
        {
            return nullptr;
        }
        env->SetObjectArrayElement(result, i, s);
        env->DeleteLocalRef(s);
    }
    return result;
}

//===================================================================================
//===================================================================================
// Offered in the menu when Kotlin reported a BLE adapter (published on every sync).
bool isBleTelemetryShareSupported()
{
    return g_share_supported.load(std::memory_order_acquire);
}

//===================================================================================
//===================================================================================
// MCP test hook: queues bytes as if the telemetry UART received them.
bool injectTelemetryInputForTest(const uint8_t* data, size_t size)
{
    g_androidSerialTelemetry.onTestBytesReceived(data, size);
    return true;
}

//===================================================================================
//===================================================================================
// Hands air-to-GS telemetry to BleTelemetryShare while the phone is subscribed.
void shareOutboundTelemetry(const uint8_t* data, size_t size)
{
    if (data == nullptr || size == 0 || !g_share_notifying.load(std::memory_order_acquire))
    {
        return;
    }
    callNativeCoreBytesMethod(g_share_write_method, data, size);
}

extern "C" JNIEXPORT void JNICALL
ANDROID_GS_JNI(bleTelemetryShareOnSupported)(JNIEnv* /* env */, jclass /* clazz */, jboolean supported)
{
    g_share_supported.store(supported == JNI_TRUE, std::memory_order_release);
}

extern "C" JNIEXPORT void JNICALL
ANDROID_GS_JNI(bleTelemetryShareOnNotifying)(JNIEnv* /* env */, jclass /* clazz */, jboolean notifying)
{
    g_share_notifying.store(notifying == JNI_TRUE, std::memory_order_release);
}

extern "C" JNIEXPORT void JNICALL
ANDROID_GS_JNI(bleTelemetryShareOnClientOpen)(JNIEnv* /* env */, jclass /* clazz */)
{
    g_androidSerialTelemetry.onShareClientOpened();
}

extern "C" JNIEXPORT void JNICALL
ANDROID_GS_JNI(bleTelemetryShareOnClientClose)(JNIEnv* /* env */, jclass /* clazz */)
{
    g_androidSerialTelemetry.onShareClientClosed();
}

extern "C" JNIEXPORT void JNICALL
ANDROID_GS_JNI(bleTelemetryShareOnBytes)(JNIEnv* env, jclass /* clazz */, jbyteArray data, jint length)
{
    if (data == nullptr || length <= 0)
    {
        return;
    }
    const jsize n = std::min<jsize>(env->GetArrayLength(data), length);
    jbyte* ptr = env->GetByteArrayElements(data, nullptr);
    if (ptr == nullptr)
    {
        return;
    }
    g_androidSerialTelemetry.onShareBytesReceived(reinterpret_cast<const uint8_t*>(ptr), static_cast<size_t>(n));
    env->ReleaseByteArrayElements(data, ptr, JNI_ABORT);
}
