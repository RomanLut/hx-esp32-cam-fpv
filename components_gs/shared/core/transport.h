#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "../../../components/common/Clock.h"
#include "fec.h"
#include "gs_stats.h"
#include "packet_filter.h"
#include "structures.h"
#include "tx_powers.h"

namespace gs::core
{

//===================================================================================
//===================================================================================
class ITransportManager;

//===================================================================================
//===================================================================================
struct TXDescriptor
{
    std::string interface;
    uint32_t coding_k = 12;
    uint32_t coding_n = 20;
    size_t mtu = WLAN_MAX_PAYLOAD_SIZE - sizeof(Packet_Header);
};

//===================================================================================
//===================================================================================
struct RXDescriptor
{
    std::vector<std::string> interfaces;
    // Resets RX FEC/block assembly state after this much inactivity.
    Clock::duration reset_duration = std::chrono::milliseconds(1000);
    uint32_t coding_k = 12;
    uint32_t coding_n = 20;
    size_t mtu = WLAN_MAX_PAYLOAD_SIZE - sizeof(Packet_Header);
    // When true, do not ask libpcap to enable monitor mode on RX interfaces.
    bool skip_mon_mode_cfg = true;
};

//===================================================================================
//===================================================================================
class ITransport
{
public:
    virtual ~ITransport() = default;

    virtual bool init(const RXDescriptor& rx_descriptor, const TXDescriptor& tx_descriptor) = 0;
    virtual void activate() = 0;
    virtual void deactivate() = 0;
    virtual bool requestImmediateReconnect() = 0;
    virtual bool usesChannelSearch() const = 0;
    virtual bool supportsMenuSearchOrConnect() const = 0;

    virtual void process() = 0;
    virtual void reset_rx_state() = 0;
    virtual void beginMenuSearchOrConnect() = 0;
    virtual bool advanceMenuSearchOrConnect() = 0;
    virtual void cancelMenuSearchOrConnect() = 0;

    virtual void send(const void* data, size_t size, bool flush) = 0;
    virtual bool receive(void* data, size_t& size, bool& restoredByFEC) = 0;

    virtual bool supportsTxPowerControl() const { return true; }
    virtual bool supportsApfpvInterfaceSelection() const { return true; }
    virtual bool supportsNetworkInterfaceStatus() const { return true; }
    virtual std::vector<std::string> copyInterfaceStatusLines() const { return {}; }
    // Model and USB id of the adapter behind each entry of getRXDescriptor().interfaces,
    // empty text where none is connected. An empty list: the transport does not know them.
    virtual std::vector<std::string> copyInterfaceModels() const { return {}; }

    // False: this adapter is connected but does not work in this mode, which takes another one instead.
    virtual bool canUseInterface(const std::string& /* interface */) const { return true; }

    virtual void setChannel(int ch) = 0;
    virtual void setTxPower(const TxPowers& powers) = 0;
    virtual void setMonitorMode(const std::vector<std::string> interfaces) = 0;
    virtual void setTxInterface(const std::string& interface) = 0;

    virtual const RXDescriptor& getRXDescriptor() const = 0;

    virtual size_t get_data_rate() const = 0;
    virtual int get_input_dBm() const = 0;
    virtual void contributeGroundStats(GSStats& stats) = 0;
    virtual std::string getTransportMessage() const { return {}; }

    virtual PacketFilter& getPacketFilter() = 0;
};

}  //namespace

extern gs::core::ITransportManager* s_transportManager;
extern gs::core::ITransport* s_transport;
extern std::mutex s_transport_mutex;
