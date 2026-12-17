#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include "gs_wifi_scan_transport.h"
#include "devourer/src/IRadio.h"
#include "devourer/src/RxPacket.h"
#include "devourer/src/UsbDeviceLock.h"
#include "devourer/src/WiFiDriver.h"
#include "devourer/src/logger.h"

struct libusb_context;
struct libusb_device_handle;

//===================================================================================
//===================================================================================
// Android implementation of the WiFi channel scan transport.
//
// Uses the devourer userspace Wi-Fi driver (any chip it supports) to count raw
// 802.11 packets in monitor mode.  A packet callback is registered on the device; the callback
// simply increments an atomic counter that consumeReceivedPacketCount() reads and
// resets each second.  Channel switching uses SetMonitorChannel() on the device.
//
// The transport must be activated via startUsbAdapter(fd) after init(), exactly
// like AndroidRawBroadcastTransport. Worker threads are owned and joined during
// teardown because Android USB hot-unplug can invalidate libusb/device state at
// any time; detached threads here would race freed state and crash the app.
class AndroidWifiScanTransport final : public GSWifiScanTransport
{
public:
    ~AndroidWifiScanTransport() override;

    bool init(const gs::core::RXDescriptor& rx_descriptor,
              const gs::core::TXDescriptor& tx_descriptor) override;
    void activate() override;
    void deactivate() override;
    std::string getTransportMessage() const override;

    // Open the USB Wi-Fi adapter on the given USB file descriptor.
    bool startUsbAdapter(int fd);
    void stopUsbAdapter();
    bool isUsbAdapterRunning() const;
    int  activeUsbFd() const;

protected:
    void setMonitorChannel(int channel) override;

    void channelSwitchLoop();

private:
    std::atomic<bool>           m_active          = {false};
    Clock::time_point           m_activate_time   = Clock::time_point::min();
    mutable std::mutex          m_mutex;
    std::mutex                  m_stop_mutex;
    std::shared_ptr<IRadio> m_device;
    // IRadio has no should_stop getter (only StopRxLoop()), so this transport
    // tracks its own stop flag alongside calling StopRxLoop() on the device.
    std::atomic<bool>           m_device_should_stop = {false};
    std::unique_ptr<WiFiDriver> m_wifi_driver;
    Logger_t                    m_devourer_logger;
    Clock::time_point           m_last_adapter_transition_time = Clock::time_point::min();
    std::unique_ptr<std::thread> m_usb_event_thread;
    std::unique_ptr<std::thread> m_rx_thread;
    libusb_context*             m_libusb_context  = nullptr;
    libusb_device_handle*       m_usb_handle      = nullptr;
    int                         m_usb_interface_number = 0;
    // Devourer's exclusive per-adapter lock file, held from claim until teardown.
    std::shared_ptr<devourer::UsbDeviceLock> m_usb_lock;
    int                         m_active_usb_fd   = -1;
    std::atomic<int>            m_nextChannel     = {0};
    Clock::time_point           m_channel_switch_ready_time = Clock::time_point::max();
    std::atomic<bool>           m_chSwitchStop    = {false};
    std::thread                 m_chSwitchThread;
};
