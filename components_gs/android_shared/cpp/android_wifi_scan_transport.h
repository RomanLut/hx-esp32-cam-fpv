#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
// Android implementation of the WiFi channel scan transport. AndroidSpectrumTransport and
// AndroidAnalogTransport use its adapter handling for other purposes.
//
// Uses the devourer userspace Wi-Fi driver (any chip it supports) to count raw
// 802.11 packets in monitor mode.  A packet callback is registered on the device; the callback
// adds the airtime to an atomic counter that consumeReceivedPacketCount() reads and
// resets after each dwell.  Channel switching uses SetMonitorChannel() on the device.
//
// The transport must be activated via startUsbAdapter() after init(), exactly
// like AndroidRawBroadcastTransport. Worker threads are owned and joined during
// teardown because Android USB hot-unplug can invalidate libusb/device state at
// any time; detached threads here would race freed state and crash the app.
class AndroidWifiScanTransport : public GSWifiScanTransport
{
public:
    ~AndroidWifiScanTransport() override;

    bool init(const gs::core::RXDescriptor& rx_descriptor,
              const gs::core::TXDescriptor& tx_descriptor) override;
    void activate() override;
    void deactivate() override;
    std::string getTransportMessage() const override;

    // Open the USB Wi-Fi adapter on the given USB file descriptor. `slot` is its number in the menu, 0 for a third one.
    bool startUsbAdapter(int fd, int slot);
    void stopUsbAdapter();
    bool isUsbAdapterRunning() const;
    // Number of the adapter that the user chose for the mode, 0 = the most suitable one. A chosen adapter that is missing or
    // cannot do it is replaced by the most suitable one too.
    int chosenAdapter() const { return followsAdapterChoice() ? m_chosen_adapter.load() : 0; }
    // The TX Adapter of the menu. It also receives.
    void setTxInterface(const std::string& interface) override;
    int  activeUsbFd() const;
    // Models of the adapters with a number, by it, empty = not connected. This transport opens only one of them, so whoever
    // opens it tells about the others.
    void setConnectedAdapters(std::vector<std::string> models);
    std::vector<std::string> copyInterfaceModels() const override;
    std::vector<std::string> copyInterfaceStatusLines() const override;
    bool supportsNetworkInterfaceStatus() const override { return !followsAdapterChoice(); }
    bool canUseInterface(const std::string& interface) const override;

protected:
    void setMonitorChannel(int channel) override;
    bool isListening() const override;

    // Driver settings for the adapter and the channel it starts on.
    virtual devourer::DeviceConfig deviceConfig() const;
    virtual SelectedChannel initialChannel() const;
    // False: the driver does not bring the radio up and receives nothing by itself, controlLoop()
    // does all that with openRadio().
    virtual bool receivesPackets() const { return true; }
    // Whether the mode has the TX Adapter menu. Such a mode needs the samples of the receiver.
    virtual bool followsAdapterChoice() const { return false; }
    // Every received frame, on the driver's receive thread.
    virtual void onFrame(const Packet& packet);
    // Called on the thread that handles the USB events before it begins.
    virtual void prepareEventThread() {}
    // The same after each time that it has handled some.
    virtual void afterEvents() {}
    // Runs on the control thread from the start of the adapter until controlStopRequested():
    // the only thread that may tune the radio. Overriding classes stop the adapter in their
    // destructor, before their part of the object is gone.
    virtual void controlLoop();

    bool controlStopRequested() const { return m_chSwitchStop.load(std::memory_order_relaxed); }
    int adapterSlot() const { return m_adapter_slot; }
    // The radio once its bring-up is over, nullptr before and after an unplug.
    std::shared_ptr<IRadio> readyRadio() const;
    // The radio also before that.
    std::shared_ptr<IRadio> openRadio() const;
    // Both valid on the control thread.
    libusb_context* usbContext() const { return m_libusb_context; }
    libusb_device_handle* usbHandle() const { return m_usb_handle; }
    // The radio stopped answering (unplugged): ends its receive loop.
    void abandonRadio(IRadio& radio, const char* reason);

private:
    // The caller holds m_lifecycle_mutex.
    void stopUsbAdapterLocked();

    std::atomic<bool>           m_active          = {false};
    Clock::time_point           m_activate_time   = Clock::time_point::min();
    mutable std::mutex          m_mutex;
    // Held while the adapter is started or stopped. The start runs on a Kotlin thread and a
    // mode switch on the render thread, which would free the USB context in the middle of it.
    std::mutex                  m_lifecycle_mutex;
    std::shared_ptr<IRadio> m_device;
    std::vector<std::string>    m_adapter_models  = std::vector<std::string>(2);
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
    std::atomic<int>            m_adapter_slot    = {0};
    std::atomic<int>            m_chosen_adapter  = {0};
    std::atomic<int>            m_nextChannel     = {0};
    // Counts the requests, so that asking for the same channel again is answered too.
    std::atomic<uint32_t>       m_channelRequest  = {0};
    std::atomic<bool>           m_chSwitchStop    = {false};
    std::thread                 m_chSwitchThread;
};
