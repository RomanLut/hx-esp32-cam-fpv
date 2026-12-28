#include "android_raw_broadcast_transport.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>

#include <libusb.h>

#include "fec.h"
#include "Log.h"
#include "gs_runtime_config.h"
#include "gs_runtime_core.h"
#include "gs_runtime_state.h"
#include "gs_shared_state.h"
#include "structures.h"
#include "wifi_channels.h"
#include "devourer/src/AdapterCaps.h"
#include "devourer/src/RxPacket.h"
#include "devourer/src/SelectedChannel.h"
#include "devourer/src/UsbDeviceLock.h"
#include "devourer/src/UsbOpen.h"
#include "devourer/src/ieee80211_radiotap.h"

namespace
{

constexpr size_t kAndroidRawAdapterCount = 2;

// Directory for devourer's per-adapter lock files: the app's own files dir, set from
// Kotlin (Context.filesDir). Each GS app (phone, Quest, Go) has a different package,
// so this must not be a hardcoded /data/user/0/<package>/files path.
std::mutex s_usbLockDirectoryMutex;
std::string s_usbLockDirectory;
// Directory holding mt7662.bin and mt7662_rom_patch.bin. Unlike the Realtek firmware,
// which devourer compiles in, the MT7612U firmware is loaded from files at bring-up;
// Kotlin copies it from the APK assets into the app files dir and sets this path.
std::string s_mt7612uFirmwareDirectory;

//===================================================================================
//===================================================================================
// Converts one devourer RX RSSI byte to dBm for the given chip family.
// Jaguar1 reports the 11AC PHY-status gain_trsw byte {TRSW bit 7, gain[6:0]}; the
// vendor 11AC parser (phydm jaguar series) converts it as (gain_trsw & 0x7F) - 110.
// The (gain & 0x3F) * 2 - 110 formula the GS used before is the 11N path_agc one:
// on RTL8812AU it showed ~-84 dBm where the same C5 link read ~-33 dBm on RTL8812BU
// (Quest, Dec 2026). Every other family reports a PWDB-style byte devourer biases by
// 110 (dBm = raw - 110; the MediaTek backends add the bias to true dBm). Masking bit 7
// only matters for Jaguar1, where it is the TRSW flag rather than signal level.
int rxRssiDbm(devourer::ChipGeneration generation, uint8_t raw)
{
    if (generation == devourer::ChipGeneration::Jaguar1)
    {
        return static_cast<int>(raw & 0x7F) - 110;
    }
    return static_cast<int>(raw) - 110;
}

//===================================================================================
//===================================================================================
// Returns the stable menu label for one Android RTL USB adapter slot.
std::string rawUsbAdapterLabel(size_t index)
{
    return "RTL USB Adapter " + std::to_string(index + 1);
}

//===================================================================================
//===================================================================================
// Names an adapter for the menu: the chip's sales name and the USB id. The id is always
// there because different adapters often have the same chip (0bda:8812 and 0bda:881a are
// both RTL8812AU). Devourer lists several sales names per chip; the first is the usual one.
std::string usbAdapterModel(const devourer::AdapterCaps& caps, libusb_device_handle* handle)
{
    std::string model = caps.marketing_names != nullptr ? caps.marketing_names : "";
    model = model.substr(0, model.find('/'));

    libusb_device_descriptor descriptor = {};
    if (libusb_get_device_descriptor(libusb_get_device(handle), &descriptor) == LIBUSB_SUCCESS)
    {
        char id[16];
        std::snprintf(id, sizeof(id), "%04x:%04x", descriptor.idVendor, descriptor.idProduct);
        model += (model.empty() ? "" : " ") + std::string(id);
    }
    return model.empty() ? "unknown model" : model;
}

//===================================================================================
//===================================================================================
// Appends one byte to the radiotap builder buffer while tracking logical alignment.
void radiotapAddU8(uint8_t*& dst, size_t& idx, uint8_t data)
{
    *dst++ = data;
    idx++;
}

//===================================================================================
//===================================================================================
// Appends one little-endian u16 to the radiotap builder buffer with alignment padding.
void radiotapAddU16(uint8_t*& dst, size_t& idx, uint16_t data)
{
    if ((idx & 1U) == 1U)
    {
        radiotapAddU8(dst, idx, 0);
    }

    *reinterpret_cast<uint16_t*>(dst) = data;
    dst += 2;
    idx += 2;
}

//===================================================================================
//===================================================================================
// Returns whether one 802.11 header matches the legacy raw-broadcast MAC signature.
bool matchesLegacyAir2GroundMacSignature(const uint8_t* ieee_header, size_t ieee_header_size)
{
    if (ieee_header == nullptr || ieee_header_size < 16)
    {
        return false;
    }

    return ieee_header[10] == 0x11 &&
           ieee_header[11] == 0x22 &&
           ieee_header[12] == 0x33 &&
           ieee_header[13] == 0x44 &&
           ieee_header[14] == 0x55 &&
           ieee_header[15] == 0x66;
}

//===================================================================================
//===================================================================================
// Converts one GS channel number into the RTL driver channel selection descriptor.
SelectedChannel makeSelectedChannel(int channel, int width_mhz)
{
    SelectedChannel selected_channel = {};
    selected_channel.Channel = static_cast<uint8_t>(std::clamp(channel, 1, 165));
    // OpenIPC 40 MHz links use the channel as primary with the secondary above (HT40+),
    // the same offset-0 selection PixelPilot passes to devourer.
    selected_channel.ChannelOffset = 0;
    selected_channel.ChannelWidth = width_mhz >= 40 ? CHANNEL_WIDTH_40 : CHANNEL_WIDTH_20;
    return selected_channel;
}

//===================================================================================
//===================================================================================
// Fills the transport header fields for one fixed-size raw-broadcast packet.
void sealPacket(PacketFilter& packet_filter,
                std::vector<uint8_t>& packet,
                size_t packet_header_offset,
                uint32_t block_index,
                uint8_t packet_index)
{
    gs::core::sealTransportPacket(packet_filter,
                                  packet.data(),
                                  packet.size(),
                                  packet_header_offset,
                                  block_index,
                                  packet_index);
}

}

//===================================================================================
//===================================================================================
// Releases Android raw-broadcast driver resources and the local FEC encoder state.
AndroidRawBroadcastTransport::~AndroidRawBroadcastTransport()
{
    stopUsbAdapter();
    m_tx_fec_encoder.release();
}

//===================================================================================
//===================================================================================
// Stores descriptors and initializes the devourer Wi-Fi driver wrapper.
bool AndroidRawBroadcastTransport::init(const gs::core::RXDescriptor& rx_descriptor,
                                        const gs::core::TXDescriptor& tx_descriptor)
{
    // init() runs again on every switch between RAW and OpenIPC WFB. The descriptors,
    // TX encoder, radiotap header and packet assembler are shared with send() and with
    // the USB adapter start (resetTxAssemblerLocked), which use them under m_mutex.
    std::lock_guard<std::mutex> lock(m_mutex);
    storeDescriptors(rx_descriptor, tx_descriptor);
    m_rx_descriptor.interfaces.clear();
    for (size_t index = 0; index < kAndroidRawAdapterCount; index++)
    {
        m_rx_descriptor.interfaces.push_back(rawUsbAdapterLabel(index));
    }
    // The driver wrapper lives as long as the transport: init() runs again on every mode
    // switch (RAW and OpenIPC WFB share this transport), while a USB adapter start on a
    // Java thread may be inside m_wifi_driver->CreateRadio() without m_mutex.
    if (!m_wifi_driver)
    {
        m_devourer_logger = std::make_shared<Logger>();
        // Devourer's logger defaults to Debug, which floods logcat from the RX/DIG threads.
        m_devourer_logger->set_level(Logger::Level::Info);
        m_wifi_driver = std::make_unique<WiFiDriver>(m_devourer_logger);
    }
    //Validates and reports the coding parameters itself.
    if (!m_tx_fec_encoder.init(m_tx_descriptor.coding_k, m_tx_descriptor.coding_n))
    {
        return false;
    }

    buildRadiotapHeaderLocked();
    m_packet_header_offset = m_radiotap_header.size() + WLAN_IEEE_HEADER_SIZE;
    m_payload_offset = m_packet_header_offset + sizeof(Packet_Header);
    m_transport_packet_size = m_payload_offset + m_tx_descriptor.mtu;
    resetTxAssemblerLocked();

    LOGI("Initialized raw transport channel={} mtu={} tx_k={} tx_n={} rx_k={} rx_n={}",
         s_groundstation_config.wifi_channel,
         m_tx_descriptor.mtu,
         static_cast<unsigned int>(m_tx_descriptor.coding_k),
         static_cast<unsigned int>(m_tx_descriptor.coding_n),
         static_cast<unsigned int>(m_rx_descriptor.coding_k),
         static_cast<unsigned int>(m_rx_descriptor.coding_n));

    return true;
}

//===================================================================================
//===================================================================================
// Returns Android raw USB adapter status lines for the GS Wi-Fi settings menu.
std::vector<std::string> AndroidRawBroadcastTransport::copyInterfaceStatusLines() const
{
    std::vector<std::string> lines;
    std::lock_guard<std::mutex> lock(m_mutex);
    lines.reserve(m_usb_adapters.size());
    const UsbAdapter* tx_adapter = txAdapterLocked().get();

    for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
    {
        if (!adapter->device || adapter->should_stop.load())
        {
            continue;
        }

        const std::string label = adapterDisplayName(rawUsbAdapterLabel(adapter->index));
        const bool is_selected_tx = adapter.get() == tx_adapter;
        lines.push_back(label + ": available" + (is_selected_tx ? " (TX)" : ""));
    }

    return lines;
}

//===================================================================================
//===================================================================================
// Returns the model of the adapter in each menu slot, empty for a slot without one.
std::vector<std::string> AndroidRawBroadcastTransport::copyInterfaceModels() const
{
    std::vector<std::string> models(kAndroidRawAdapterCount);
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
    {
        if (adapter->device && !adapter->should_stop.load() && adapter->index < models.size())
        {
            models[adapter->index] = adapter->model;
        }
    }
    return models;
}

//===================================================================================
//===================================================================================
// Activates Android raw-broadcast mode and updates the shared link-state banner.
void AndroidRawBroadcastTransport::activate()
{
    m_activate_time = Clock::now();
    m_active = true;
    // Changing the mode does not call setTxPower(), and another mode may have changed the value. Without it the
    // adapters would keep the driver's own power.
    setTxPower(s_groundstation_config.txPower);
}

//===================================================================================
//===================================================================================
// Deactivates Android raw-broadcast mode and signals every USB adapter to stop.
// Does NOT join the rx thread — deactivate() is called from the OSD menu render path
// which holds handle->mutex, and the rx thread callback also acquires handle->mutex.
// Joining here would deadlock. The actual thread join and libusb teardown are deferred
// to stopUsbAdapter(), which is called from Java (without handle->mutex held) or the destructor.
// The packet sink is a lifetime binding to the sole runtime decoder and must survive
// transport switches; destruction clears it only after all USB RX threads have joined.
void AndroidRawBroadcastTransport::deactivate()
{
    m_active = false;
    requestUsbAdapterStop();
}

//===================================================================================
//===================================================================================
// Signals a USB handoff without joining RX threads under the render lock. The Android
// controller sees the stopped slots, joins them and opens the adapters in the active mode.
void AndroidRawBroadcastTransport::requestUsbAdapterStop()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
    {
        adapter->stop_requested = true;
        adapter->should_stop = true;
        if (adapter->device)
        {
            adapter->device->StopRxLoop();
        }
    }
}

//===================================================================================
//===================================================================================
// Reapplies the configured raw-broadcast channel on immediate reconnect requests.
bool AndroidRawBroadcastTransport::requestImmediateReconnect()
{
    setChannel(s_groundstation_config.wifi_channel);
    return true;
}

//===================================================================================
//===================================================================================
// Reports that Android raw-broadcast uses the shared Wi-Fi channel search flow.
bool AndroidRawBroadcastTransport::usesChannelSearch() const
{
    return true;
}

//===================================================================================
//===================================================================================
// Reports that Android raw-broadcast does not provide custom menu search hooks.
bool AndroidRawBroadcastTransport::supportsMenuSearchOrConnect() const
{
    return false;
}

//===================================================================================
//===================================================================================
// Updates transport data-rate and latched RSSI statistics from packets sent to the runtime.
void AndroidRawBroadcastTransport::process()
{
    const Clock::time_point now = Clock::now();
    // The strongest packet of a quarter second. With a value for every call the number in the bar flickers between
    // two neighbours at the frame rate, and every change means a new OSD for the display.
    if (now - m_input_dbm_tp >= std::chrono::milliseconds(250))
    {
        const int best_input_dbm = m_best_input_dbm.exchange(std::numeric_limits<int>::lowest());
        if (best_input_dbm != std::numeric_limits<int>::lowest())
        {
            m_latched_input_dbm.store(best_input_dbm);
            m_input_dbm_tp = now;
        }
    }

    const Clock::time_point last_rx = Clock::time_point(Clock::duration(m_last_rx_packet_tp.load()));
    if (now - last_rx > std::chrono::seconds(2))
    {
        m_latched_input_dbm.store(0);
    }

    if (now - m_data_stats_last_tp >= std::chrono::seconds(1))
    {
        const float elapsed_seconds = std::chrono::duration<float>(now - m_data_stats_last_tp).count();
        const size_t accumulated_bytes = m_data_stats_data_accumulated.exchange(0);
        m_data_stats_rate.store(elapsed_seconds > 0.0f
            ? static_cast<size_t>(static_cast<float>(accumulated_bytes) / elapsed_seconds)
            : 0);
        m_data_stats_last_tp = now;
    }
}

//===================================================================================
//===================================================================================
// Resets Android RAW transmit assembly and transport-local rate statistics.
void AndroidRawBroadcastTransport::reset_rx_state()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    resetTxAssemblerLocked();
    m_data_stats_rate.store(0);
    m_data_stats_data_accumulated.store(0);
    m_data_stats_last_tp = Clock::now();
}

//===================================================================================
//===================================================================================
// Sends one GS session payload as a single raw-broadcast transport packet.
void AndroidRawBroadcastTransport::send(const void* data, size_t size, bool /* flush */)
{
    std::vector<std::vector<uint8_t>> packets_to_send;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!txAdapterLocked() || data == nullptr || size == 0)
        {
            return;
        }

        const uint8_t* read_ptr = reinterpret_cast<const uint8_t*>(data);
        size_t remaining = size;
        while (remaining > 0)
        {
            const size_t chunk_size =
                std::min(remaining, m_transport_packet_size - m_tx_current_packet.size());
            const size_t old_size = m_tx_current_packet.size();
            m_tx_current_packet.resize(old_size + chunk_size);
            std::memcpy(m_tx_current_packet.data() + old_size, read_ptr, chunk_size);
            read_ptr += chunk_size;
            remaining -= chunk_size;

            if (m_tx_current_packet.size() < m_transport_packet_size)
            {
                m_tx_current_packet.resize(m_transport_packet_size);
            }

            sealPacket(m_packet_filter,
                       m_tx_current_packet,
                       m_packet_header_offset,
                       m_next_block_index,
                       static_cast<uint8_t>(m_tx_block_packets.size()));
            packets_to_send.push_back(m_tx_current_packet);
            m_tx_block_packets.push_back(m_tx_current_packet);
            resetTxAssemblerLocked();

            if (m_tx_block_packets.size() >= m_tx_descriptor.coding_k)
            {
                std::vector<const gf*> fec_src_packet_ptrs(m_tx_descriptor.coding_k);
                std::vector<gf*> fec_dst_packet_ptrs(m_tx_descriptor.coding_n - m_tx_descriptor.coding_k);
                for (size_t i = 0; i < m_tx_descriptor.coding_k; ++i)
                {
                    fec_src_packet_ptrs[i] =
                        reinterpret_cast<const gf*>(m_tx_block_packets[i].data() + m_payload_offset);
                }

                for (size_t i = 0; i < m_tx_descriptor.coding_n - m_tx_descriptor.coding_k; ++i)
                {
                    packets_to_send.emplace_back(m_transport_packet_size);
                    std::vector<uint8_t>& fec_packet = packets_to_send.back();
                    std::memcpy(fec_packet.data(), m_radiotap_header.data(), m_radiotap_header.size());
                    std::memcpy(fec_packet.data() + m_radiotap_header.size(),
                                WLAN_IEEE_HEADER_GROUND2AIR,
                                WLAN_IEEE_HEADER_SIZE);
                    fec_dst_packet_ptrs[i] =
                        reinterpret_cast<gf*>(fec_packet.data() + m_payload_offset);
                }

                m_tx_fec_encoder.encodeBlock(fec_src_packet_ptrs.data(),
                                             fec_dst_packet_ptrs.data(),
                                             m_tx_descriptor.mtu);

                const size_t fec_start_index = packets_to_send.size() -
                    (m_tx_descriptor.coding_n - m_tx_descriptor.coding_k);
                for (size_t i = 0; i < m_tx_descriptor.coding_n - m_tx_descriptor.coding_k; ++i)
                {
                    sealPacket(m_packet_filter,
                               packets_to_send[fec_start_index + i],
                               m_packet_header_offset,
                               m_next_block_index,
                               static_cast<uint8_t>(m_tx_descriptor.coding_k + i));
                }

                m_tx_block_packets.clear();
                m_next_block_index++;
            }
        }
    }

    for (const std::vector<uint8_t>& packet : packets_to_send)
    {
        sendRawPacketWithFailover(packet);
    }
}

//===================================================================================
//===================================================================================
// Reports no decoded payloads because GsRuntimeCore is the sole Android RAW FEC decoder.
bool AndroidRawBroadcastTransport::receive(void* /* data */,
                                           size_t& /* size */,
                                           bool& /* restoredByFEC */)
{
    return false;
}

//===================================================================================
//===================================================================================
// Queues a coalesced retune for every active RTL adapter without blocking the GS thread.
// Realtek register I/O can wedge after a USB fault; keeping it off the render/search
// thread lets the other adapter find the camera and keeps cancel/mode UI responsive.
void AndroidRawBroadcastTransport::setChannel(int ch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_usb_adapters.empty())
    {
        LOGI("Ignoring channel change to {} because no adapter is running", ch);
        return;
    }

    for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
    {
        if (adapter->device && !adapter->should_stop.load())
        {
            adapter->requested_channel.store(ch);
        }
    }
}

//===================================================================================
//===================================================================================
// Queues the TX power of each adapter on its control worker without blocking the GS menu thread.
void AndroidRawBroadcastTransport::setTxPower(const gs::core::TxPowers& powers)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_tx_powers = powers;
        for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
        {
            if (adapter->device && !adapter->should_stop.load())
            {
                // The menu update holds the native GS mutex. A synchronous libusb
                // control transfer here deadlocks when the libusb event thread is in
                // an RX callback waiting for that mutex. The adapter worker runs after
                // the menu update releases it and owns all live control-plane I/O.
                adapter->requested_tx_power.store(powers.of(static_cast<int>(adapter->index) + 1));
            }
        }
    }
}

//===================================================================================
//===================================================================================
// Selects which available Android RTL USB adapter should transmit ground packets.
void AndroidRawBroadcastTransport::setTxInterface(const std::string& interface)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_tx_descriptor.interface = interface;
    LOGI("Selected raw TX adapter {}", interface);
}

//===================================================================================
//===================================================================================
// Returns the current Android raw-broadcast receive throughput estimate in bytes/s.
size_t AndroidRawBroadcastTransport::get_data_rate() const
{
    return m_data_stats_rate.load();
}

//===================================================================================
//===================================================================================
// Returns the most recently latched input RSSI estimate from received packets.
int AndroidRawBroadcastTransport::get_input_dBm() const
{
    return m_latched_input_dbm.load();
}

//===================================================================================
//===================================================================================
// Contributes raw-broadcast RSSI and packet counters into the shared GS stats window.
void AndroidRawBroadcastTransport::contributeGroundStats(GSStats& stats)
{
    stats.noiseFloorDbm = 0;
    std::vector<std::shared_ptr<UsbAdapter>> adapters;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        adapters = m_usb_adapters;
    }
    for (const std::shared_ptr<UsbAdapter>& adapter : adapters)
    {
        const size_t stats_index = std::min(adapter->index, static_cast<size_t>(1));
        const uint32_t all_frames = adapter->all_frame_count.exchange(0);
        const uint32_t filtered_frames = adapter->filtered_frame_count.exchange(0);
        const int adapter_dbm =
            adapter->best_input_dbm.exchange(std::numeric_limits<int>::lowest());
        if (adapter_dbm != std::numeric_limits<int>::lowest())
        {
            stats.rssiDbm[stats_index] = static_cast<int8_t>(std::clamp(adapter_dbm, -127, 0));
        }
        // Filtered frames are already counted per-packet by processTransportPacket via
        // the callback. Only add unmatched frames so all-packet stats stay accurate.
        stats.inPacketCounterAll[stats_index] += static_cast<uint16_t>(all_frames - filtered_frames);
    }
}

//===================================================================================
//===================================================================================
// Returns a status message for the top overlay when the adapter is missing while active.
std::string AndroidRawBroadcastTransport::getTransportMessage() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_active && txAdapterLocked() == nullptr)
    {
        using namespace std::chrono_literals;
        const Clock::time_point now = Clock::now();
        const Clock::time_point graceStart = std::max({m_last_adapter_transition_time, m_activate_time, receptionResumedAt()});
        if (now - graceStart < 8s)
        {
            return "Initializing USB Wifi adapter...";
        }
        else
        {
            return "Compatible USB Wifi adapter not found!";
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// Sets the directory devourer uses for its per-adapter lock files (Context.filesDir).
void AndroidRawBroadcastTransport::setUsbLockDirectory(const std::string& directory)
{
    std::lock_guard<std::mutex> lock(s_usbLockDirectoryMutex);
    s_usbLockDirectory = directory;
}

//===================================================================================
//===================================================================================
// Sets the directory devourer loads the MT7612U firmware files from.
void AndroidRawBroadcastTransport::setMt7612uFirmwareDirectory(const std::string& directory)
{
    std::lock_guard<std::mutex> lock(s_usbLockDirectoryMutex);
    s_mt7612uFirmwareDirectory = directory;
}

//===================================================================================
//===================================================================================
// Builds the devourer config shared by the Android raw-broadcast and Wi-Fi scan transports.
devourer::DeviceConfig AndroidRawBroadcastTransport::makeDeviceConfig()
{
    devourer::DeviceConfig device_config = {};
    // RTL8812EU needs the TX-oriented bring-up to keep its RX path alive while
    // the GS also sends control packets.
    device_config.rx.enable_with_tx = true;
    std::lock_guard<std::mutex> lock(s_usbLockDirectoryMutex);
    // Devourer's default lock directory is /tmp, which an Android app cannot write.
    device_config.usb.lock_dir = s_usbLockDirectory;
    if (!s_mt7612uFirmwareDirectory.empty())
    {
        device_config.mt7612u.firmware_dir = s_mt7612uFirmwareDirectory;
    }
    return device_config;
}

//===================================================================================
//===================================================================================
// Converts one devourer RX RSSI byte to dBm for the chip family (see rxRssiDbm).
int AndroidRawBroadcastTransport::rssiDbm(devourer::ChipGeneration generation, uint8_t raw)
{
    return rxRssiDbm(generation, raw);
}

//===================================================================================
//===================================================================================
// Starts one Android USB Wi-Fi adapter from an already-open USB file descriptor.
// reset_before_init lets devourer reset the adapter to its power-on state first, on
// the chips where devourer allows a reset (see below); the caller passes false for a
// node that just re-enumerated because of that reset.
// slot (1-based) pins the adapter to "RTL USB Adapter <slot>"; 0 numbers it by open
// order. Android pins only APFPV station slots; Linux pins every adapter by USB port.
// Devourer reports USB I/O failures by throwing (std::ios_base::failure from rtw_read),
// so device creation is guarded here: this runs on a Kotlin coroutine thread through
// JNI and an escaping exception would abort the whole GS process.
AndroidRawBroadcastTransport::UsbAdapterStartResult AndroidRawBroadcastTransport::startUsbAdapter(
    int fd,
    bool reset_before_init,
    int slot)
{
    std::lock_guard<std::mutex> stop_lock(m_stop_mutex);
    if (fd < 0)
    {
        LOGE("Refusing to start adapter with invalid fd={}", fd);
        return UsbAdapterStartResult::Failed;
    }

    std::shared_ptr<UsbAdapter> adapter = std::make_shared<UsbAdapter>();
    adapter->channel_change_coordinator = m_channel_change_coordinator;
    int start_channel = 0;
    int start_width = 20;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const std::shared_ptr<UsbAdapter>& active_adapter : m_usb_adapters)
        {
            if (active_adapter->fd == fd)
            {
                LOGI("RTL adapter fd={} is already running", fd);
                return UsbAdapterStartResult::Started;
            }
        }
        if (m_usb_adapters.size() >= 2)
        {
            LOGW("Ignoring extra RTL adapter fd={} because Android raw transport supports two", fd);
            return UsbAdapterStartResult::Failed;
        }
        adapter->fd = fd;
        // A pinned slot keeps the adapter's menu number, and with it the TX power, when another adapter fails to
        // open or opens out of order (Android reserves slots before a USB reset, so
        // a replacement node may open late; Linux numbers adapters by USB port).
        adapter->index = slot >= 1 && slot <= static_cast<int>(kAndroidRawAdapterCount)
                             ? static_cast<size_t>(slot - 1)
                             : m_usb_adapters.size();
    }

    // Releases the libusb objects of an adapter that did not start. The fd itself is
    // owned by Kotlin's UsbDeviceConnection and closed there.
    const auto release_usb = [&adapter](bool interface_claimed)
    {
        if (interface_claimed && adapter->usb_handle != nullptr)
        {
            libusb_release_interface(adapter->usb_handle, adapter->usb_interface_number);
        }
        adapter->usb_lock.reset();
        if (adapter->libusb_context != nullptr)
        {
            libusb_exit(adapter->libusb_context);
        }
        adapter->libusb_context = nullptr;
        adapter->usb_handle = nullptr;
    };

    libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
    if (libusb_init(&adapter->libusb_context) < 0)
    {
        LOGE("libusb_init failed");
        adapter->libusb_context = nullptr;
        return UsbAdapterStartResult::Failed;
    }

    if (libusb_wrap_sys_device(adapter->libusb_context,
                               static_cast<intptr_t>(fd),
                               &adapter->usb_handle) < 0)
    {
        LOGE("libusb_wrap_sys_device failed fd={}", fd);
        release_usb(false);
        return UsbAdapterStartResult::Failed;
    }

    const devourer::DeviceConfig device_config = makeDeviceConfig();
    // Composite adapters (RTL8821AU, RTL8822BU) expose Bluetooth on the first
    // interfaces; devourer picks the vendor bulk IN+OUT interface.
    adapter->usb_interface_number = devourer::find_wifi_interface(adapter->usb_handle);
    LOGI("Using USB interface {}", adapter->usb_interface_number);

    // Devourer's open path: take the per-adapter lock file, detach a kernel driver,
    // claim, then reset the adapter to its power-on state before firmware download
    // and re-claim (the reset clears the claim). The reset rules are devourer's and
    // per chip: Kestrel (RTL8852BU/CU) and MT76x0U skip it, because a reset on running
    // Kestrel firmware drops the chip to ROM and can re-enumerate it as the dead ZeroCD
    // disk id 0bda:1a2b. Some Android USB stacks reject a userspace reset; devourer then
    // keeps the claimed handle, which still works with the adapter's power-on path.
    //
    // LIBUSB_ERROR_NOT_FOUND means the reset happened and the kernel re-enumerated the
    // device (a warm RTL8812AU on the Oculus Go comes back as a new /dev/bus/usb node).
    // The handle and fd now point at a gone device, and using them made devourer's
    // rtw_read throw and abort the app. The re-enumerated node is in power-on state, so
    // Kotlin opens it next with reset_before_init = false.
    if (!reset_before_init)
    {
        LOGI("Adapter fd={} opened without reset (fresh node after re-enumeration)", fd);
    }
    const int claim_result = devourer::claim_interface_then_reset(adapter->usb_handle,
                                                                  adapter->usb_interface_number,
                                                                  m_devourer_logger,
                                                                  reset_before_init,
                                                                  adapter->usb_lock,
                                                                  device_config.usb.lock_dir,
                                                                  adapter->libusb_context);
    if (claim_result == LIBUSB_ERROR_NOT_FOUND && reset_before_init)
    {
        LOGI("Adapter fd={} re-enumerated after reset; waiting for its new device node", fd);
        release_usb(false);
        return UsbAdapterStartResult::ReEnumerating;
    }
    if (claim_result != 0)
    {
        LOGE("Claiming USB interface {} failed rc={}", adapter->usb_interface_number, claim_result);
        release_usb(false);
        return UsbAdapterStartResult::Failed;
    }

    std::unique_ptr<IRadio> created_device;
    try
    {
        // The lock taken above is handed over, so CreateRadio does not re-acquire it.
        created_device = m_wifi_driver->CreateRadio(adapter->usb_handle,
                                                    adapter->libusb_context,
                                                    adapter->usb_lock,
                                                    device_config);
    }
    catch (const std::exception& e)
    {
        LOGE("CreateRadio threw on fd={}: {}", fd, e.what());
    }
    if (!created_device)
    {
        LOGE("CreateRadio failed");
        release_usb(true);
        return UsbAdapterStartResult::Failed;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        adapter->device = std::shared_ptr<IRadio>(created_device.release());
        // GetAdapterCaps is static (resolved at construction) and safe before Init.
        const devourer::AdapterCaps caps = adapter->device->GetAdapterCaps();
        adapter->generation = caps.generation;
        adapter->model = usbAdapterModel(caps, adapter->usb_handle);
        const int tx_power = m_tx_powers.of(static_cast<int>(adapter->index) + 1);
        LOGI("Starting adapter {} with TX power {}", adapter->index, tx_power);
        try
        {
            // Before the bring-up the driver only stores the value, so this needs no turn on the
            // hub. Waiting for one here, with m_mutex held, would hang the GS when the other
            // adapter is stuck in a control sequence.
            adapter->device->SetTxPower(static_cast<uint8_t>(tx_power));
        }
        catch (const std::exception& e)
        {
            LOGE("SetTxPower threw on fd={}: {}", fd, e.what());
            adapter->device.reset();
        }
        if (adapter->device)
        {
            if (m_usb_adapters.empty())
            {
                resetTxAssemblerLocked();
                m_tx_block_packets.clear();
            }
            adapter->requested_tx_power.store(tx_power);
            adapter->applied_tx_power.store(tx_power);
            // The channel and width Init() tunes to, set before the adapter is published:
            // a setChannel()/setChannelWidthMhz() from now on finds the adapter and its
            // request is applied by the channel worker after Init(), not overwritten here.
            // A station tunes itself: channel 0 keeps the channel worker from retuning it.
            start_channel = m_frame_mode.load() == FrameMode::OpenIpcStation ? 0 : initialChannel();
            start_width = m_channel_width_mhz.load();
            adapter->channel_width_mhz.store(start_width);
            adapter->requested_channel.store(start_channel);
            adapter->applied_channel.store(start_channel);
            adapter->applied_width_mhz.store(start_width);
            // On WSL USB/IP, Jaguar2 PHY programming takes several seconds. The
            // old one-second guard allowed TX and retunes during table loading.
            // Use Devourer's split TX+RX API to signal actual completion instead.
            adapter->split_init = adapter->generation == devourer::ChipGeneration::Jaguar3;
#ifndef __ANDROID__
            adapter->split_init |= adapter->generation == devourer::ChipGeneration::Jaguar2;
#endif
            // Station mode owns bring-up and channel changes through StaLink.
            adapter->split_init &= m_frame_mode.load() != FrameMode::OpenIpcStation;
            adapter->channel_change_ready_time = Clock::now() + std::chrono::seconds(1);
            // By number, not in the order they opened: "auto" transmits on the first one.
            const auto next = std::find_if(m_usb_adapters.begin(), m_usb_adapters.end(),
                                           [&adapter](const std::shared_ptr<UsbAdapter>& other) { return other->index > adapter->index; });
            m_usb_adapters.insert(next, adapter);
        }
    }
    if (!adapter->device)
    {
        release_usb(true);
        return UsbAdapterStartResult::Failed;
    }

    LOGI("Started adapter {} fd={} model={} chip={} channel={} width={}",
         adapter->index,
         fd,
         adapter->model,
         devourer::generation_name(adapter->generation),
         start_channel,
         start_width);

    adapter->rx_thread = std::make_unique<std::thread>([this, adapter, start_channel, start_width]()
    {
        try
        {
            if (!adapter->device)
            {
                return;
            }

            if (m_frame_mode.load() == FrameMode::OpenIpcStation)
            {
                StationRunner runner;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    runner = m_station_runner;
                }
                if (runner &&
                    !runner(static_cast<int>(adapter->index + 1), *adapter->device, adapter->generation, adapter->should_stop))
                {
                    receiveLoopEnded(*adapter);
                }
                return;
            }

            const auto receive_packet = [this, adapter](const Packet& packet)
            {
                // Match WiFi scan semantics: count every captured monitor frame
                // before MAC-signature and transport validation discard traffic.
                s_runtimeCore.raw_capture_packets_seen.fetch_add(1, std::memory_order_relaxed);

                // Best of the first two chains; an absent chain reads raw 0 (-110 dBm).
                const int dbm0 = rxRssiDbm(adapter->generation, packet.RxAtrib.rssi[0]);
                const int dbm1 = rxRssiDbm(adapter->generation, packet.RxAtrib.rssi[1]);
                const int input_dbm = std::max(dbm0, dbm1);
                if (m_frame_mode.load() == FrameMode::OpenIpcWfb)
                {
                    WfbFrame frame;
                    frame.data = packet.Data.data();
                    frame.size = packet.Data.size();
                    frame.fcs_present = packet.RxAtrib.fcs_present;
                    frame.rssi_raw[0] = packet.RxAtrib.rssi[0];
                    frame.rssi_raw[1] = packet.RxAtrib.rssi[1];
                    frame.snr[0] = packet.RxAtrib.snr[0];
                    frame.snr[1] = packet.RxAtrib.snr[1];
                    frame.input_dbm = input_dbm;
                    frame.adapter_index = adapter->index;
                    queueWfbFrame(adapter, frame);
                    return;
                }
                queueReceivedPacket(adapter,
                                    packet.Data.data(),
                                    packet.Data.size(),
                                    packet.RxAtrib.fcs_present,
                                    input_dbm);
            };

            const SelectedChannel initial_channel = makeSelectedChannel(start_channel, start_width);
            if (adapter->split_init)
            {
                // Both paths enable monitor RX with TX. Jaguar1 still needs the
                // RX-first Init path for bulk-IN to deliver frames.
                adapter->device->InitWrite(initial_channel);
                adapter->phy_ready.store(true);
                adapter->device->StartRxLoop(receive_packet);
            }
            else
            {
                adapter->device->Init(receive_packet, initial_channel);
            }
            receiveLoopEnded(*adapter);
        }
        catch (const std::exception& ex)
        {
            LOGE("raw-broadcast RX thread stopped on adapter {}: {}", adapter->index, ex.what());
            std::lock_guard<std::mutex> lock(m_mutex);
            m_last_adapter_transition_time = Clock::now();
            adapter->should_stop = true;
        }
        catch (...)
        {
            LOGE("raw-broadcast RX thread stopped on adapter {} with unknown exception", adapter->index);
            std::lock_guard<std::mutex> lock(m_mutex);
            m_last_adapter_transition_time = Clock::now();
            adapter->should_stop = true;
        }
    });

    adapter->channel_worker_running.store(true);
    std::thread([adapter]()
    {
        while (!adapter->channel_worker_stop.load())
        {
            if (!adapter->ready(Clock::now()))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            const int requested_channel = adapter->requested_channel.load();
            const int requested_width = adapter->channel_width_mhz.load();
            const int requested_tx_power = adapter->requested_tx_power.load();
            const bool channel_pending =
                requested_channel != 0 &&
                (requested_channel != adapter->applied_channel.load() ||
                 requested_width != adapter->applied_width_mhz.load());
            const bool tx_power_pending =
                requested_tx_power >= 0 && requested_tx_power != adapter->applied_tx_power.load();
            if (!channel_pending && !tx_power_pending)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            try
            {
                // A cross-band SetMonitorChannel performs a long RF/BB/IQK sequence. The
                // per-adapter locks do not protect the shared Android usbfs/xHCI control
                // plane, and running two such sequences concurrently resets the whole hub.
                // Serialize the operations without adding timing or channel-specific policy.
                const ControlTurn turn = waitForControlTurn(*adapter);
                if (!turn.lock.owns_lock())
                {
                    break;
                }
                std::lock_guard<std::mutex> io_lock(adapter->device_io_mutex);
                if (!adapter->device || adapter->should_stop.load())
                {
                    break;
                }

                if (channel_pending)
                {
                    adapter->channel_change_in_progress.store(true);
                    LOGI("Setting monitor channel to {} ({} MHz) on adapter {}", requested_channel, requested_width, adapter->index);
                    adapter->device->SetMonitorChannel(makeSelectedChannel(requested_channel, requested_width));
                    adapter->applied_channel.store(requested_channel);
                    adapter->applied_width_mhz.store(requested_width);
                    adapter->channel_change_in_progress.store(false);
                }
                else
                {
                    LOGI("Setting TX power to {} on adapter {}", requested_tx_power, adapter->index);
                    adapter->device->SetTxPower(static_cast<uint8_t>(requested_tx_power));
                    adapter->applied_tx_power.store(requested_tx_power);
                }
            }
            catch (const std::exception& e)
            {
                LOGW("RTL control operation failed after USB detach on adapter {}: {}", adapter->index, e.what());
                adapter->channel_change_in_progress.store(false);
                adapter->should_stop.store(true);
                break;
            }
            catch (...)
            {
                LOGW("RTL control operation failed after USB detach on adapter {} with unknown exception", adapter->index);
                adapter->channel_change_in_progress.store(false);
                adapter->should_stop.store(true);
                break;
            }
        }
        adapter->channel_worker_running.store(false);
    }).detach();

    return UsbAdapterStartResult::Started;
}

//===================================================================================
//===================================================================================
// Marks an adapter as failed when its receive loop ended without a request. Devourer returns from
// the loop without an exception when no USB transfer can be submitted any more.
void AndroidRawBroadcastTransport::receiveLoopEnded(UsbAdapter& adapter)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!adapter.should_stop.exchange(true))
    {
        LOGE("Adapter {} stopped receiving", adapter.index);
        m_last_adapter_transition_time = Clock::now();
    }
}

//===================================================================================
//===================================================================================
// Stops active Android RTL adapters and releases their USB/libusb resources.
void AndroidRawBroadcastTransport::stopUsbAdapter()
{
    std::lock_guard<std::mutex> stop_lock(m_stop_mutex);
    std::vector<std::shared_ptr<UsbAdapter>> adapters;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        adapters = std::move(m_usb_adapters);
        m_usb_adapters.clear();
        if (!adapters.empty())
        {
            m_last_adapter_transition_time = Clock::now();
        }
    }

    for (const std::shared_ptr<UsbAdapter>& adapter : adapters)
    {
        stopUsbAdapterLocked(adapter);
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dropPartialTxBlockLocked();
    }

    LOGI("Stopped {} RTL adapter(s)", adapters.size());
}

//===================================================================================
//===================================================================================
// Stops one adapter that was unplugged and releases its USB/libusb resources.
bool AndroidRawBroadcastTransport::stopUsbAdapter(int fd)
{
    std::lock_guard<std::mutex> stop_lock(m_stop_mutex);
    std::shared_ptr<UsbAdapter> adapter;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = std::find_if(m_usb_adapters.begin(), m_usb_adapters.end(),
                                     [fd](const std::shared_ptr<UsbAdapter>& candidate)
        {
            return candidate->fd == fd;
        });
        if (it == m_usb_adapters.end())
        {
            return true;
        }
        adapter = *it;
        m_usb_adapters.erase(it);
        m_last_adapter_transition_time = Clock::now();
        if (m_usb_adapters.empty())
        {
            dropPartialTxBlockLocked();
        }
    }
    const bool released = stopUsbAdapterLocked(adapter);
    LOGI("Stopped RTL adapter {} fd={}", adapter->index, fd);
    return released;
}

//===================================================================================
//===================================================================================
// Ends the current TX block when the last adapter is gone; the caller holds m_mutex.
void AndroidRawBroadcastTransport::dropPartialTxBlockLocked()
{
    resetTxAssemblerLocked();
    if (!m_tx_block_packets.empty())
    {
        // A partial block already sent its first data packet. Never reuse that
        // packet index for a different control command after a station handoff.
        ++m_next_block_index;
        m_tx_block_packets.clear();
    }
}

//===================================================================================
//===================================================================================
// Stops one Android RTL adapter after it has been removed from the active adapter list.
bool AndroidRawBroadcastTransport::stopUsbAdapterLocked(const std::shared_ptr<UsbAdapter>& adapter)
{
    adapter->should_stop = true;
    adapter->channel_worker_stop.store(true);
    if (adapter->device)
    {
        adapter->device->StopRxLoop();
    }
    if (adapter->rx_thread && adapter->rx_thread->joinable())
    {
        adapter->rx_thread->join();
    }
    adapter->rx_thread.reset();

    const Clock::time_point worker_deadline = Clock::now() + std::chrono::seconds(2);
    while (adapter->channel_worker_running.load() && Clock::now() < worker_deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (adapter->channel_worker_running.load())
    {
        // A dead USB device can trap devourer's synchronous register I/O indefinitely.
        // The detached worker owns this adapter object, so leave its stale native resources
        // quarantined instead of freezing mode changes or app shutdown while joining it.
        LOGW("Quarantining adapter {} after channel worker failed to stop", adapter->index);
        // The trapped worker holds the hub's control lock for good. The other adapter and the
        // ones started later get a new one, otherwise they would wait for it forever.
        const auto coordinator = std::make_shared<ChannelChangeCoordinator>();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_channel_change_coordinator = coordinator;
        for (const std::shared_ptr<UsbAdapter>& other : m_usb_adapters)
        {
            std::atomic_store(&other->channel_change_coordinator, coordinator);
        }
        return false;
    }

    std::lock_guard<std::mutex> io_lock(adapter->device_io_mutex);
    if (adapter->device)
    {
        adapter->device->Stop();
    }
    adapter->device.reset();
    if (adapter->usb_handle != nullptr)
    {
        libusb_release_interface(adapter->usb_handle, adapter->usb_interface_number);
        adapter->usb_handle = nullptr;
    }
    adapter->usb_lock.reset();
    if (adapter->libusb_context != nullptr)
    {
        libusb_exit(adapter->libusb_context);
        adapter->libusb_context = nullptr;
    }
    return true;
}

//===================================================================================
//===================================================================================
// Waits until no other adapter runs a control sequence. The lock is not owned when the worker
// shall stop.
AndroidRawBroadcastTransport::ControlTurn AndroidRawBroadcastTransport::waitForControlTurn(
    const UsbAdapter& adapter)
{
    while (!adapter.channel_worker_stop.load())
    {
        ControlTurn turn;
        turn.coordinator = std::atomic_load(&adapter.channel_change_coordinator);
        turn.lock = std::unique_lock<std::timed_mutex>(turn.coordinator->mutex, std::chrono::milliseconds(100));
        if (turn.lock.owns_lock() && turn.coordinator == std::atomic_load(&adapter.channel_change_coordinator))
        {
            return turn;
        }
    }
    return {};
}

//===================================================================================
//===================================================================================
// Tells the owner of the descriptor whether the adapter still works.
AndroidRawBroadcastTransport::UsbAdapterState AndroidRawBroadcastTransport::usbAdapterState(int fd) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
    {
        if (adapter->fd == fd)
        {
            return !adapter->should_stop.load() ? UsbAdapterState::Running :
                   adapter->stop_requested.load() ? UsbAdapterState::StopRequested : UsbAdapterState::Failed;
        }
    }
    return UsbAdapterState::Failed;
}

//===================================================================================
//===================================================================================
// Reports whether Android currently owns any running RTL adapter instance.
bool AndroidRawBroadcastTransport::isUsbAdapterRunning() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return txAdapterLocked() != nullptr;
}

//===================================================================================
//===================================================================================
// Returns how many Android RTL USB adapters are currently open for raw transport.
size_t AndroidRawBroadcastTransport::activeUsbAdapterCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return static_cast<size_t>(std::count_if(
        m_usb_adapters.begin(),
        m_usb_adapters.end(),
        [](const std::shared_ptr<UsbAdapter>& adapter)
        {
            return adapter && adapter->device && !adapter->should_stop.load();
        }));
}

//===================================================================================
//===================================================================================
// Reports whether a running adapter receives on channel: past its bring-up barrier (Init()
// programs the PHY), no retune in progress and the requested width applied.
bool AndroidRawBroadcastTransport::isOnChannel(int channel) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto now = Clock::now();
    return std::any_of(
        m_usb_adapters.begin(),
        m_usb_adapters.end(),
        [channel, now](const std::shared_ptr<UsbAdapter>& adapter)
        {
            return adapter && adapter->device && !adapter->should_stop.load() &&
                   adapter->ready(now) &&
                   !adapter->channel_change_in_progress.load() &&
                   adapter->applied_channel.load() == channel &&
                   adapter->applied_width_mhz.load() == adapter->channel_width_mhz.load();
        });
}

//===================================================================================
//===================================================================================
// Returns the primary Android USB file descriptor or -1 when no adapter runs.
int AndroidRawBroadcastTransport::activeUsbFd() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
    {
        if (adapter && adapter->device && !adapter->should_stop.load())
        {
            return adapter->fd;
        }
    }

    return -1;
}

//===================================================================================
//===================================================================================
// Binds filtered RAW packets to the sole application-level FEC decoder pipeline.
void AndroidRawBroadcastTransport::setTransportPacketSink(TransportPacketSink sink)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_transport_packet_sink = std::move(sink);
    LOGI("Transport packet sink installed={}", m_transport_packet_sink ? 1 : 0);
}

//===================================================================================
//===================================================================================
// Returns the selected active adapter used for ground-to-air TX.
std::shared_ptr<AndroidRawBroadcastTransport::UsbAdapter> AndroidRawBroadcastTransport::txAdapterLocked(
    const UsbAdapter* excluded_adapter) const
{
    const Clock::time_point now = Clock::now();
    const auto is_tx_ready = [excluded_adapter, now](const std::shared_ptr<UsbAdapter>& adapter)
    {
        // Devourer programs the RTL PHY asynchronously inside Init(). Sending while that
        // programming is still in progress can stop an otherwise healthy adapter after a
        // USB hot-plug. Use the same bring-up barrier that protects channel changes.
        return adapter->device &&
               !adapter->should_stop.load() &&
               adapter.get() != excluded_adapter &&
               adapter->ready(now);
    };

    const std::string selected_tx_interface =
        m_tx_descriptor.interface.empty() ? s_groundstation_config.txInterface
                                          : m_tx_descriptor.interface;
    if (!selected_tx_interface.empty() && selected_tx_interface != "auto")
    {
        for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
        {
            if (selected_tx_interface == rawUsbAdapterLabel(adapter->index) &&
                is_tx_ready(adapter))
            {
                return adapter;
            }
        }
    }

    // Hot-unplug can stop the selected adapter before Java restarts the native
    // adapter set. Keep the control link alive by transmitting on any remaining
    // active adapter during that window.
    for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
    {
        if (is_tx_ready(adapter))
        {
            return adapter;
        }
    }

    return nullptr;
}

//===================================================================================
//===================================================================================
// Resets the fixed-size TX packet assembler while the caller already holds the mutex.
void AndroidRawBroadcastTransport::resetTxAssemblerLocked()
{
    m_tx_current_packet.resize(m_payload_offset);
    if (!m_radiotap_header.empty())
    {
        std::memcpy(m_tx_current_packet.data(), m_radiotap_header.data(), m_radiotap_header.size());
        std::memcpy(m_tx_current_packet.data() + m_radiotap_header.size(),
                    WLAN_IEEE_HEADER_GROUND2AIR,
                    WLAN_IEEE_HEADER_SIZE);
    }
}

//===================================================================================
//===================================================================================
// Builds the fixed HT20 radiotap transmit header used by the Android RTL driver.
void AndroidRawBroadcastTransport::buildRadiotapHeaderLocked()
{
    m_radiotap_header.resize(1024);
    ieee80211_radiotap_header& hdr =
        reinterpret_cast<ieee80211_radiotap_header&>(*m_radiotap_header.data());
    hdr.it_version = 0;
    hdr.it_present =
        (1 << IEEE80211_RADIOTAP_TX_FLAGS) |
        (1 << IEEE80211_RADIOTAP_DATA_RETRIES) |
        (1 << IEEE80211_RADIOTAP_MCS);

    uint8_t* dst = m_radiotap_header.data() + sizeof(ieee80211_radiotap_header);
    size_t idx = static_cast<size_t>(dst - m_radiotap_header.data());

    radiotapAddU16(dst, idx, IEEE80211_RADIOTAP_F_TX_NOACK);
    radiotapAddU8(dst, idx, 0x00);
    radiotapAddU8(dst, idx, IEEE80211_RADIOTAP_MCS_HAVE_MCS |
                            IEEE80211_RADIOTAP_MCS_HAVE_BW |
                            IEEE80211_RADIOTAP_MCS_HAVE_GI);
    radiotapAddU8(dst, idx, IEEE80211_RADIOTAP_MCS_BW_20);
    radiotapAddU8(dst, idx, 1); // MCS Index 1 13M

    hdr.it_len = static_cast<__le16>(idx);
    m_radiotap_header.resize(idx);
}

//===================================================================================
//===================================================================================
// Sends one fully prepared raw packet through the active RTL adapter.
bool AndroidRawBroadcastTransport::sendRawPacket(const std::shared_ptr<UsbAdapter>& adapter,
                                                 const std::vector<uint8_t>& packet)
{
    if (!adapter || packet.empty())
    {
        return false;
    }

    // Search retunes run in per-adapter workers because Realtek register I/O may
    // never return after a USB/firmware fault. Never let the GS processing thread
    // wait behind that operation; fail over to the other adapter or skip this
    // control packet while RX/search/menu processing remains responsive.
    std::unique_lock<std::mutex> io_lock(adapter->device_io_mutex, std::try_to_lock);
    if (!io_lock.owns_lock())
    {
        return false;
    }
    // Read only with the lock: an adapter that was unplugged loses its device on another thread.
    if (!adapter->device || adapter->should_stop.load())
    {
        return false;
    }

    try
    {
        if (!adapter->device->send_packet(packet.data(), packet.size()))
        {
            LOGW("send_packet failed size={}", packet.size());
            return false;
        }
    }
    catch (const std::exception& e)
    {
        LOGW("send_packet threw after USB detach: {}", e.what());
        adapter->should_stop = true;
        return false;
    }
    catch (...)
    {
        LOGW("send_packet threw after USB detach with unknown exception");
        adapter->should_stop = true;
        return false;
    }

    return true;
}

//===================================================================================
//===================================================================================
// Sends one raw packet and retries on another adapter if the selected device disappears.
bool AndroidRawBroadcastTransport::sendRawPacketWithFailover(const std::vector<uint8_t>& packet)
{
    std::shared_ptr<UsbAdapter> adapter;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        adapter = txAdapterLocked();
    }

    if (!adapter)
    {
        return false;
    }

    if (sendRawPacket(adapter, packet))
    {
        return true;
    }

    std::shared_ptr<UsbAdapter> fallback_adapter;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        fallback_adapter = txAdapterLocked(adapter.get());
    }

    if (!fallback_adapter)
    {
        return false;
    }

    LOGW("Retrying raw TX packet on fallback adapter after selected adapter stopped");
    return sendRawPacket(fallback_adapter, packet);
}

//===================================================================================
//===================================================================================
// Filters one raw-broadcast packet and forwards it to the sole runtime FEC decoder.
// fcs_present is devourer's per-frame Packet::RxAtrib.fcs_present: whether the frame
// still ends in the four-byte 802.11 FCS that must be stripped before the payload.
void AndroidRawBroadcastTransport::queueReceivedPacket(const std::shared_ptr<UsbAdapter>& adapter,
                                                       const uint8_t* data,
                                                       size_t size,
                                                       bool fcs_present,
                                                       int input_dbm)
{
    static std::atomic<uint32_t> s_rx_seen_count = {0};
    static std::atomic<uint32_t> s_rx_pass_count = {0};

    const size_t fcs_length = fcs_present ? 4 : 0;
    if (data == nullptr || size < WLAN_IEEE_HEADER_SIZE + sizeof(Packet_Header) + fcs_length)
    {
        return;
    }
    if (!m_active.load())
    {
        return;
    }

    adapter->all_frame_count.fetch_add(1);
    const uint32_t seen_count = s_rx_seen_count.fetch_add(1) + 1;
    if ((seen_count % 500) == 1)
    {
        LOGI("RX raw frame count={} size={} rssi={} mac={:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
             seen_count,
             size,
             input_dbm,
             static_cast<unsigned int>(data[10]),
             static_cast<unsigned int>(data[11]),
             static_cast<unsigned int>(data[12]),
             static_cast<unsigned int>(data[13]),
             static_cast<unsigned int>(data[14]),
             static_cast<unsigned int>(data[15]));
    }

    if (!matchesLegacyAir2GroundMacSignature(data, size))
    {
        return;
    }

    const uint8_t* transport_packet = data + WLAN_IEEE_HEADER_SIZE;
    // Devourer returns the complete 802.11 frame. Every Realtek generation keeps the
    // four-byte FCS (the monitor RCR appends it), but the MediaTek MT7612U backend
    // delivers none, so strip it only when devourer flags it for this frame. Cutting
    // four bytes unconditionally truncates every MT7612U payload and PacketFilter
    // then rejects it.
    const size_t transport_size = size - WLAN_IEEE_HEADER_SIZE - fcs_length;

    const PacketFilter::PacketFilterResult filter_result =
        m_packet_filter.filter_packet(transport_packet, transport_size, m_rx_descriptor.mtu);
#ifndef __ANDROID__
    // Android records these counters in its bridge. Linux receives filtered packets
    // directly, so record the pre-filter header here while it is still available.
    {
        const auto& header = *reinterpret_cast<const Packet_Header*>(transport_packet);
        std::lock_guard<std::mutex> lock(s_gs_stats_mutex);
        ++s_runtimeCore.transport_packets_seen;
        s_runtimeCore.last_transport_block = header.block_index;
        s_runtimeCore.last_transport_packet_index = header.packet_index;
        s_runtimeCore.last_transport_payload_size = header.size;
        s_runtimeCore.last_transport_from = header.fromDeviceId;
        s_runtimeCore.last_transport_to = header.toDeviceId;
        if (filter_result == PacketFilter::PacketFilterResult::Pass)
        {
            ++s_runtimeCore.transport_packets_passed_filter;
        }
        else
        {
            ++s_runtimeCore.transport_packets_filtered;
            if (filter_result == PacketFilter::PacketFilterResult::WrongVersion)
            {
                s_incompatibleFirmwareTime = Clock::now();
            }
        }
    }
#endif
    if (filter_result != PacketFilter::PacketFilterResult::Pass)
    {
        return;
    }

    const Packet_Header* header = reinterpret_cast<const Packet_Header*>(transport_packet);
    const size_t bounded_session_size =
        std::min(static_cast<size_t>(header->size), transport_size - sizeof(Packet_Header));
    if (bounded_session_size == 0)
    {
        return;
    }

    TransportPacketSink sink;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        sink = m_transport_packet_sink;
    }
    if (!sink)
    {
        static std::atomic<bool> s_missing_sink_logged = {false};
        if (!s_missing_sink_logged.exchange(true))
        {
            LOGE("Dropping Android RAW packets because the runtime packet sink is not installed");
        }
        return;
    }
    if (!m_active.load())
    {
        return;
    }
    // Quest consumes this call immediately for minimum latency. Standard Android's
    // sink only copies into its bounded handoff queue so libusb RX can be resubmitted
    // without waiting for FEC or JPEG work; both paths feed GsRuntimeCore::rx_decoder.
    sink(transport_packet, transport_size, input_dbm, adapter->index);
    m_data_stats_data_accumulated.fetch_add(transport_size);
    adapter->filtered_frame_count.fetch_add(1);
    const uint64_t adapter_filtered_lifetime_count =
        adapter->filtered_frame_lifetime_count.fetch_add(1) + 1;
    if ((adapter_filtered_lifetime_count % 1000U) == 1U)
    {
        // Keep this per-interface marker separate from the aggregate RX logs. It is the
        // runtime evidence that every adapter recreated after a dual-device hot-plug is
        // independently receiving valid air packets rather than merely existing natively.
        LOGI("RX adapter={} filtered_count={} rssi={}",
             adapter->index,
             adapter_filtered_lifetime_count,
             input_dbm);
    }
    adapter->best_input_dbm.store(std::max(adapter->best_input_dbm.load(), input_dbm));
    m_best_input_dbm.store(std::max(m_best_input_dbm.load(), input_dbm));
    m_last_rx_packet_tp.store(Clock::now().time_since_epoch().count());
    const uint32_t rx_count = s_rx_pass_count.fetch_add(1) + 1;
    if (rx_count == 1U)
    {
        LOGI("Dispatching filtered packet to the runtime decoder sink");
    }
    if ((rx_count % 100) == 1)
    {
        const Packet_Header* packet_header =
            reinterpret_cast<const Packet_Header*>(transport_packet);
        LOGI("RX packet count={} block={} packet={} size={} rssi={}",
             rx_count,
             packet_header->block_index,
             static_cast<unsigned int>(packet_header->packet_index),
             transport_size,
             input_dbm);
    }
}

//===================================================================================
//===================================================================================
// Selects what the adapters receive for (esp32 air units, OpenIPC wfb-ng, or the OpenIPC
// APFPV station).
void AndroidRawBroadcastTransport::setFrameMode(FrameMode mode)
{
    m_frame_mode.store(mode);
}

//===================================================================================
//===================================================================================
// Installs the OpenIPC APFPV station that FrameMode::OpenIpcStation adapters run.
void AndroidRawBroadcastTransport::setStationRunner(StationRunner runner)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_station_runner = std::move(runner);
}

//===================================================================================
//===================================================================================
// Installs the consumer of wfb-ng frames (OpenIpcSession's bounded queue).
void AndroidRawBroadcastTransport::setWfbFrameSink(WfbFrameSink sink)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_wfb_frame_sink = std::move(sink);
}

//===================================================================================
//===================================================================================
// Sets the channel width (20 or 40 MHz); the channel workers retune the current channel
// with it.
void AndroidRawBroadcastTransport::setChannelWidthMhz(int width_mhz)
{
    const int width = width_mhz >= 40 ? 40 : 20;
    if (m_channel_width_mhz.exchange(width) == width)
    {
        return;
    }
    // The channel workers retune when the requested channel or width differs from the
    // applied one, so they reapply the channel with the new width (also when a retune with
    // the old width is running now).
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const std::shared_ptr<UsbAdapter>& adapter : m_usb_adapters)
    {
        if (adapter->device && !adapter->should_stop.load())
        {
            adapter->channel_width_mhz.store(width);
        }
    }
}

//===================================================================================
//===================================================================================
// Sets the channel adapters start on (0: the esp32 GS channel). OpenIPC keeps its own
// channel setting so switching modes does not overwrite the esp32 channel.
void AndroidRawBroadcastTransport::setInitialChannelOverride(int channel)
{
    m_initial_channel_override.store(channel);
}

//===================================================================================
//===================================================================================
// Channel a newly started adapter tunes to.
int AndroidRawBroadcastTransport::initialChannel() const
{
    const int override_channel = m_initial_channel_override.load();
    return override_channel != 0 ? override_channel : s_groundstation_config.wifi_channel;
}

//===================================================================================
//===================================================================================
// Sends one complete radio frame through the TX adapter, failing over to the second.
bool AndroidRawBroadcastTransport::sendRawFrame(const uint8_t* frame, size_t size)
{
    if (frame == nullptr || size == 0 || !m_active.load())
    {
        return false;
    }
    return sendRawPacketWithFailover(std::vector<uint8_t>(frame, frame + size));
}

//===================================================================================
//===================================================================================
// Passes one wfb-ng frame to the OpenIPC sink. Runs on the libusb RX thread, so it only
// checks the address signature and hands the frame over; decryption and FEC run on the
// OpenIPC worker thread.
void AndroidRawBroadcastTransport::queueWfbFrame(const std::shared_ptr<UsbAdapter>& adapter, const WfbFrame& frame)
{
    if (!m_active.load() || frame.data == nullptr)
    {
        return;
    }
    adapter->all_frame_count.fetch_add(1);
    // 802.11 header (24 bytes) with 'W','B' at the start of addr2 and addr3.
    if (frame.size <= 24 || frame.data[10] != 'W' || frame.data[11] != 'B' ||
        frame.data[16] != 'W' || frame.data[17] != 'B')
    {
        return;
    }
    WfbFrameSink sink;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        sink = m_wfb_frame_sink;
    }
    if (!sink)
    {
        return;
    }
    WfbFrame tagged = frame;
    tagged.channel = adapter->channel_change_in_progress.load() ? 0 : adapter->applied_channel.load();
    sink(tagged);
    m_data_stats_data_accumulated.fetch_add(frame.size);
    adapter->filtered_frame_count.fetch_add(1);
    adapter->best_input_dbm.store(std::max(adapter->best_input_dbm.load(), frame.input_dbm));
    m_best_input_dbm.store(std::max(m_best_input_dbm.load(), frame.input_dbm));
    m_last_rx_packet_tp.store(Clock::now().time_since_epoch().count());
}
