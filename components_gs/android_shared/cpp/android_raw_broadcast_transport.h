#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/transport_base.h"
#include "core/tx_fec_block_encoder.h"
#include "devourer/src/DeviceConfig.h"
#include "devourer/src/IRadio.h"
#include "devourer/src/UsbDeviceLock.h"
#include "devourer/src/WiFiDriver.h"
#include "devourer/src/logger.h"

struct libusb_context;
struct libusb_device_handle;

//===================================================================================
//===================================================================================
// Implements the Android raw-broadcast transport using up to two USB Wi-Fi adapters.
// Devourer's IRadio interface is chip-family-agnostic: the same code below drives
// Realtek Jaguar1 (RTL8812AU/8811AU/8821AU/8814AU), Jaguar2 (RTL8822BU/8812BU/8811CU/
// 8821CU), Jaguar3 (RTL8812CU/8822CU/8812EU/8822EU), RTL8731BU/8733BU, Kestrel
// (RTL8852BU/8832BU/8852CU/8832CU) and MediaTek MT7612U/MT7662U adapters; the chip
// family is detected from the hardware at WiFiDriver::CreateRadio() time.
class AndroidRawBroadcastTransport final : public gs::core::TransportBase
{
public:
    using TransportPacketSink =
        std::function<void(const uint8_t*, size_t, int, size_t)>;

    ~AndroidRawBroadcastTransport() override;
    bool init(const gs::core::RXDescriptor& rx_descriptor,
              const gs::core::TXDescriptor& tx_descriptor) override;
    void activate() override;
    void deactivate() override;
    bool requestImmediateReconnect() override;
    bool usesChannelSearch() const override;
    bool supportsMenuSearchOrConnect() const override;
    bool supportsNetworkInterfaceStatus() const override { return false; }
    std::vector<std::string> copyInterfaceStatusLines() const override;
    void process() override;
    void reset_rx_state() override;
    void send(const void* data, size_t size, bool flush) override;
    bool receive(void* data, size_t& size, bool& restoredByFEC) override;
    void setChannel(int ch) override;
    void setTxPower(int txPower) override;
    void setTxInterface(const std::string& interface) override;
    size_t get_data_rate() const override;
    int get_input_dBm() const override;
    void contributeGroundStats(GSStats& stats) override;

    std::string getTransportMessage() const override;

    // Outcome of startUsbAdapter(). Values are mirrored by NativeCore.RAW_USB_START_* in
    // Kotlin; keep them in sync.
    enum class UsbAdapterStartResult : int
    {
        Failed = 0,
        Started = 1,
        // The pre-init USB reset made the adapter drop off the bus and enumerate again
        // under a new device node; the passed fd is dead. The caller must open the new
        // node and start it without another reset (that would re-enumerate it again).
        ReEnumerating = 2,
    };

    UsbAdapterStartResult startUsbAdapter(int fd, bool reset_before_init);
    static void setUsbLockDirectory(const std::string& directory);
    static void setMt7612uFirmwareDirectory(const std::string& directory);
    // Builds the devourer construction-time config shared by every Android transport
    // that opens a USB Wi-Fi adapter (lock files and MT7612U firmware location).
    static devourer::DeviceConfig makeDeviceConfig();
    void stopUsbAdapter();
    bool isUsbAdapterRunning() const;
    size_t activeUsbAdapterCount() const;
    int activeUsbFd() const;
    void setTransportPacketSink(TransportPacketSink sink);

private:
    //===================================================================================
    //===================================================================================
    // Owns the shared control-plane lock used by every adapter on one Android USB hub.
    struct ChannelChangeCoordinator
    {
        std::mutex mutex;
    };

    //===================================================================================
    //===================================================================================
    // Owns the driver, libusb handles, and receive counters for one Android RTL adapter.
    struct UsbAdapter
    {
        std::shared_ptr<IRadio> device;
        // Chip family reported by the device, read once before its RX loop starts;
        // it selects the RX RSSI-to-dBm conversion.
        devourer::ChipGeneration generation = devourer::ChipGeneration::Unknown;
        // IRadio has no should_stop getter (only the StopRxLoop() setter), so
        // the adapter tracks its own stop flag alongside calling StopRxLoop(). Once set,
        // this lifecycle flag must never be cleared; recovery creates a new UsbAdapter.
        std::atomic<bool> should_stop = {false};
        std::unique_ptr<std::thread> rx_thread;
        std::mutex device_io_mutex;
        std::atomic<bool> channel_worker_stop = {false};
        std::atomic<bool> channel_worker_running = {false};
        std::atomic<bool> channel_change_in_progress = {false};
        std::atomic<int> requested_channel = {0};
        std::atomic<int> applied_channel = {0};
        std::atomic<int> requested_tx_power = {-1};
        std::atomic<int> applied_tx_power = {-1};
        libusb_context* libusb_context = nullptr;
        libusb_device_handle* usb_handle = nullptr;
        // Devourer's exclusive per-adapter lock file, held from claim until teardown.
        std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
        int usb_interface_number = 0;
        int fd = -1;
        size_t index = 0;
        Clock::time_point channel_change_ready_time = Clock::time_point::min();
        std::shared_ptr<ChannelChangeCoordinator> channel_change_coordinator;
        std::atomic<uint32_t> all_frame_count = {0};
        std::atomic<uint32_t> filtered_frame_count = {0};
        std::atomic<uint64_t> filtered_frame_lifetime_count = {0};
        std::atomic<int> best_input_dbm = {std::numeric_limits<int>::lowest()};
    };

    void buildRadiotapHeaderLocked();
    void resetTxAssemblerLocked();
    bool sendRawPacket(const std::shared_ptr<UsbAdapter>& adapter, const std::vector<uint8_t>& packet);
    bool sendRawPacketWithFailover(const std::vector<uint8_t>& packet);
    void queueReceivedPacket(const std::shared_ptr<UsbAdapter>& adapter,
                             const uint8_t* data,
                             size_t size,
                             bool fcs_present,
                             int input_dbm);
    void stopUsbAdapterLocked(const std::shared_ptr<UsbAdapter>& adapter);
    std::shared_ptr<UsbAdapter> txAdapterLocked(const UsbAdapter* excluded_adapter = nullptr) const;

    mutable std::mutex m_mutex;
    std::shared_ptr<ChannelChangeCoordinator> m_channel_change_coordinator =
        std::make_shared<ChannelChangeCoordinator>();
    mutable std::mutex m_stop_mutex;
    std::atomic<bool> m_active = {false};
    Clock::time_point m_activate_time = Clock::time_point::min();
    std::vector<uint8_t> m_radiotap_header;
    std::vector<uint8_t> m_tx_current_packet;
    std::vector<std::vector<uint8_t>> m_tx_block_packets;
    std::unique_ptr<WiFiDriver> m_wifi_driver;
    Logger_t m_devourer_logger;
    std::vector<std::shared_ptr<UsbAdapter>> m_usb_adapters;
    Clock::time_point m_last_adapter_transition_time = Clock::time_point::min();
    gs::core::TxFecBlockEncoder m_tx_fec_encoder;
    uint8_t m_tx_power = 0;
    std::atomic<Clock::time_point::rep> m_last_rx_packet_tp {Clock::time_point::min().time_since_epoch().count()};
    size_t m_packet_header_offset = 0;
    size_t m_payload_offset = 0;
    size_t m_transport_packet_size = 0;
    uint32_t m_next_block_index = 1;
    std::atomic<int> m_best_input_dbm = {0};
    std::atomic<int> m_latched_input_dbm = {0};
    std::atomic<size_t> m_data_stats_rate = {0};
    std::atomic<size_t> m_data_stats_data_accumulated = {0};
    Clock::time_point m_data_stats_last_tp = Clock::now();
    TransportPacketSink m_transport_packet_sink;
};
