#pragma once

#include <atomic>
#include <chrono>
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
// Implements the Android and Linux raw-broadcast transport using up to two USB Wi-Fi adapters.
// Devourer's IRadio interface is chip-family-agnostic: the same code below drives
// Realtek Jaguar1 (RTL8812AU/8811AU/8821AU/8814AU), Jaguar2 (RTL8822BU/8812BU/8811CU/
// 8821CU), Jaguar3 (RTL8812CU/8822CU/8812EU/8822EU), RTL8731BU/8733BU, Kestrel
// (RTL8852BU/8832BU/8852CU/8832CU) and MediaTek MT7612U/MT7662U adapters; the chip
// family is detected from the hardware at WiFiDriver::CreateRadio() time.
class AndroidRawBroadcastTransport : public gs::core::TransportBase
{
public:
    using TransportPacketSink =
        std::function<void(const uint8_t*, size_t, int, size_t)>;

    //===================================================================================
    //===================================================================================
    // What the adapters receive for: esp32-cam-fpv air units, OpenIPC wfb-ng cameras, or
    // an OpenIPC apfpv camera's access point joined as a station (StationRunner).
    enum class FrameMode
    {
        Esp32Raw,
        OpenIpcWfb,
        OpenIpcStation,
    };

    //===================================================================================
    //===================================================================================
    // One raw 802.11 frame of a wfb-ng sender, as devourer delivered it.
    struct WfbFrame
    {
        const uint8_t* data = nullptr;
        size_t size = 0;
        bool fcs_present = true;
        uint8_t rssi_raw[2] = {0, 0};
        int8_t snr[2] = {0, 0};
        int input_dbm = 0;
        size_t adapter_index = 0;
        // Channel the adapter was tuned to when it received the frame; 0 while a
        // retune is in progress (the frame may belong to either channel).
        int channel = 0;
    };
    // Called on the libusb RX thread: must only copy the frame and return.
    using WfbFrameSink = std::function<void(const WfbFrame&)>;
    // FrameMode::OpenIpcStation: runs the station on one adapter, on the adapter's RX
    // thread instead of the monitor-mode bring-up. It brings the radio up, tunes it
    // itself and blocks in the RX loop until StopRxLoop() (should_stop is set first).
    // The channel worker leaves such an adapter alone. Returns false when the radio failed.
    using StationRunner = std::function<bool(int slot,
                                             IRadio& device,
                                             devourer::ChipGeneration generation,
                                             const std::atomic<bool>& should_stop)>;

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
    std::vector<std::string> copyInterfaceModels() const override;
    void process() override;
    void reset_rx_state() override;
    void send(const void* data, size_t size, bool flush) override;
    bool receive(void* data, size_t& size, bool& restoredByFEC) override;
    void setChannel(int ch) override;
    void setTxPower(const gs::core::TxPowers& powers) override;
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

    UsbAdapterStartResult startUsbAdapter(int fd, bool reset_before_init, int slot);
    static void setUsbLockDirectory(const std::string& directory);
    static void setMt7612uFirmwareDirectory(const std::string& directory);
    // Builds the devourer construction-time config shared by every Android transport
    // that opens a USB Wi-Fi adapter (lock files and MT7612U firmware location).
    static devourer::DeviceConfig makeDeviceConfig();
    // Converts one devourer RX RSSI byte (Packet::RxAtrib.rssi[]) to dBm for the chip family.
    static int rssiDbm(devourer::ChipGeneration generation, uint8_t raw);
    void requestUsbAdapterStop();
    void stopUsbAdapter();
    // Stops only the adapter started with this descriptor; the other one keeps receiving.
    // False when a dead adapter still holds its descriptor, which must then stay open.
    bool stopUsbAdapter(int fd);
    bool isUsbAdapterRunning() const;
    // What became of the adapter started with this descriptor.
    enum class UsbAdapterState
    {
        Running,
        // requestUsbAdapterStop(): its owner shall stop it and start it again.
        StopRequested,
        // The radio stopped answering, or its bring-up failed.
        Failed,
    };
    UsbAdapterState usbAdapterState(int fd) const;
    size_t activeUsbAdapterCount() const;
    // True when a running adapter is past its bring-up and has finished retuning to
    // channel with the requested width.
    bool isOnChannel(int channel) const;
    int activeUsbFd() const;
    void setTransportPacketSink(TransportPacketSink sink);

    // OpenIPC support. The frame mode applies to adapters started afterwards and to
    // frames received from now on; a channel width change retunes the current channel.
    void setFrameMode(FrameMode mode);
    FrameMode frameMode() const
    {
        return m_frame_mode.load();
    }
    void setWfbFrameSink(WfbFrameSink sink);
    void setStationRunner(StationRunner runner);
    void setChannelWidthMhz(int width_mhz);
    void setInitialChannelOverride(int channel);
    int initialChannel() const;
    // Sends one complete radio frame (radiotap + 802.11 header + payload), failing over
    // to the second adapter.
    bool sendRawFrame(const uint8_t* frame, size_t size);

private:
    //===================================================================================
    //===================================================================================
    // Owns the shared control-plane lock used by every adapter on one Android USB hub.
    // Timed, so that a waiting worker notices when the adapter that holds it was given up.
    struct ChannelChangeCoordinator
    {
        std::timed_mutex mutex;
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
        std::atomic<bool> stop_requested = {false};
        std::unique_ptr<std::thread> rx_thread;
        std::mutex device_io_mutex;
        std::atomic<bool> channel_worker_stop = {false};
        std::atomic<bool> channel_worker_running = {false};
        std::atomic<bool> channel_change_in_progress = {false};
        std::atomic<int> requested_channel = {0};
        std::atomic<int> applied_channel = {0};
        // Channel width (MHz) the channel worker applies. Per adapter because the worker
        // is a detached thread that may outlive the transport (see stopUsbAdapterLocked).
        std::atomic<int> channel_width_mhz = {20};
        // Width the adapter is tuned with; a channel and a width are applied together, so
        // a width change made during a retune is not lost.
        std::atomic<int> applied_width_mhz = {0};
        std::atomic<int> requested_tx_power = {-1};
        std::atomic<int> applied_tx_power = {-1};
        struct libusb_context* libusb_context = nullptr;
        libusb_device_handle* usb_handle = nullptr;
        // Devourer's exclusive per-adapter lock file, held from claim until teardown.
        std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
        int usb_interface_number = 0;
        int fd = -1;
        size_t index = 0;
        // "RTL8812AU 0bda:881a", set before the adapter is published.
        std::string model;
        Clock::time_point channel_change_ready_time = Clock::time_point::min();
        bool split_init = false;
        std::atomic<bool> phy_ready = false;

        bool ready(Clock::time_point now) const
        {
            return split_init ? phy_ready.load() : now >= channel_change_ready_time;
        }
        // Replaced in a running adapter when another one is given up while it holds the lock:
        // use std::atomic_load() and std::atomic_store().
        std::shared_ptr<ChannelChangeCoordinator> channel_change_coordinator;
        std::atomic<uint32_t> all_frame_count = {0};
        std::atomic<uint32_t> filtered_frame_count = {0};
        std::atomic<uint64_t> filtered_frame_lifetime_count = {0};
        std::atomic<int> best_input_dbm = {std::numeric_limits<int>::lowest()};
    };

    //===================================================================================
    //===================================================================================
    // The right to run a control sequence on the hub, held as long as this object lives.
    struct ControlTurn
    {
        std::shared_ptr<ChannelChangeCoordinator> coordinator;
        std::unique_lock<std::timed_mutex> lock;
    };
    static ControlTurn waitForControlTurn(const UsbAdapter& adapter);

    void buildRadiotapHeaderLocked();
    void resetTxAssemblerLocked();
    void dropPartialTxBlockLocked();
    void receiveLoopEnded(UsbAdapter& adapter);
    bool sendRawPacket(const std::shared_ptr<UsbAdapter>& adapter, const std::vector<uint8_t>& packet);
    bool sendRawPacketWithFailover(const std::vector<uint8_t>& packet);
    void queueWfbFrame(const std::shared_ptr<UsbAdapter>& adapter, const WfbFrame& frame);
    void queueReceivedPacket(const std::shared_ptr<UsbAdapter>& adapter,
                             const uint8_t* data,
                             size_t size,
                             bool fcs_present,
                             int input_dbm);
    // False when a trapped worker keeps the adapter's native resources.
    bool stopUsbAdapterLocked(const std::shared_ptr<UsbAdapter>& adapter);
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
    gs::core::TxPowers m_tx_powers;
    // Steady-clock epoch, not time_point::min(): now - min() overflows.
    std::atomic<Clock::time_point::rep> m_last_rx_packet_tp {0};
    size_t m_packet_header_offset = 0;
    size_t m_payload_offset = 0;
    size_t m_transport_packet_size = 0;
    // Air discards the previous 100 block numbers as duplicates. Start each process
    // at a fresh point in the 24-bit sequence and keep it across USB mode changes.
    uint32_t m_next_block_index = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()) & 0x00ffffffu;
    std::atomic<int> m_best_input_dbm = {0};
    std::atomic<int> m_latched_input_dbm = {0};
    Clock::time_point m_input_dbm_tp = {};  // when it was taken; by process() only
    std::atomic<size_t> m_data_stats_rate = {0};
    std::atomic<size_t> m_data_stats_data_accumulated = {0};
    Clock::time_point m_data_stats_last_tp = Clock::now();
    TransportPacketSink m_transport_packet_sink;
    std::atomic<FrameMode> m_frame_mode = {FrameMode::Esp32Raw};
    WfbFrameSink m_wfb_frame_sink;
    StationRunner m_station_runner;
    std::atomic<int> m_channel_width_mhz = {20};
    std::atomic<int> m_initial_channel_override = {0};
};
