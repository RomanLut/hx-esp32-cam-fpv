#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "ISerialTelemetry.h"
#include "mavlink_stream_merger.h"

// Telemetry UART bridge for the Android-family GS apps.
//
// The actual port is owned by the Java side: a USB UART (SerialTelemetryUsbController +
// usb-serial-for-android) or an HXRC transmitter over BLE (BleTelemetryLink). This C++
// class is the shim consumed by gs_session_core: incoming bytes pushed by JNI land in a
// buffer that read() drains, and write() forwards bytes back to Java.
//
// The BLE telemetry share client (BleTelemetryShare, a phone app) is a second uplink
// source. MavlinkStreamMerger joins its MAVLink packets with the UART stream at packet
// borders, so RC frames from the transmitter and the phone's commands both reach the
// air unit intact.
class AndroidSerialTelemetry : public ISerialTelemetry
{
public:
    bool init(const std::string& /*port_name*/) override;
    bool isOpen() const override;
    bool hasInput() const override;
    int read(uint8_t* buf, size_t max_bytes) override;
    void write(const uint8_t* data, size_t size) override;

    // Called from JNI bindings driven by SerialTelemetryUsbController.
    void onJavaOpened();
    void onJavaClosed();
    void onJavaBytesReceived(const uint8_t* data, size_t size);

    // Called from JNI bindings driven by BleTelemetryShare.
    void onShareClientOpened();
    void onShareClientClosed();
    void onShareBytesReceived(const uint8_t* data, size_t size);

    // MCP test hook: bytes handled as UART input, also with no UART open.
    void onTestBytesReceived(const uint8_t* data, size_t size);

private:
    static constexpr size_t kRxRingCapacity = 64 * 1024;

    void trimRxOverflowLocked();

    std::atomic<bool> m_open{false};
    std::atomic<bool> m_share_open{false};
    // Injected test bytes wait in m_rx_buffer (hasInput() must report them).
    std::atomic<bool> m_test_input{false};
    std::mutex m_rx_mutex;
    std::vector<uint8_t> m_rx_buffer;
    MavlinkStreamMerger m_merger;
};

extern AndroidSerialTelemetry g_androidSerialTelemetry;

// Snapshot of UART identifiers most-recently published by the Kotlin
// SerialTelemetryUsbController. Read by the menu via listAvailableTelemetryUarts.
void publishAndroidTelemetryUartList(const std::vector<std::string>& uarts);
std::vector<std::string> copyAndroidTelemetryUartList();

// Caches the NativeCore.serialTelemetryWrite and bleTelemetryShareWrite refs. Must run on a thread with the
// app class loader (i.e. from JNI_OnLoad), because FindClass on a thread
// attached via AttachCurrentThread uses the system class loader and cannot
// find application classes.
struct _JNIEnv;
void initSerialTelemetryJniRefs(_JNIEnv* env);
