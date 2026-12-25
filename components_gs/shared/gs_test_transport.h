#pragma once

#include <array>
#include <vector>

#include "core/transport_base.h"
#include "core/tx_fec_block_encoder.h"
#include "fec_block_decoder.h"

//===================================================================================
//===================================================================================
// Loops a timed JPEG sequence through the same FEC decoder as received radio packets.
class GSTestTransport : public gs::core::TransportBase
{
public:
    bool init(const gs::core::RXDescriptor& rx_descriptor,
              const gs::core::TXDescriptor& tx_descriptor) override;
    void process() override;
    void reset_rx_state() override;
    void send(const void* data, size_t size, bool flush) override;
    bool receive(void* data, size_t& size, bool& restoredByFEC) override;
    size_t get_data_rate() const override;

protected:
    bool initStream(const gs::core::RXDescriptor& rx_descriptor,
                    const gs::core::TXDescriptor& tx_descriptor,
                    Clock::duration frame_period);
    virtual void sendStatsOsdPacket(Clock::time_point now);
    void sendBlankOsd(const AirStats& stats, Clock::time_point now);
    void processAt(Clock::time_point now);

    std::vector<std::vector<uint8_t>> m_frames;
    Clock::time_point m_next_stats_tp = Clock::time_point::min();

private:
    void sendPrimary(const void* data, size_t size, Clock::time_point now);
    void sendConnectConfigPacket(Clock::time_point now);
    void sendVideoPart(uint64_t slot, Clock::time_point now);
    void pushPacket(uint32_t index, Clock::time_point now);
    uint16_t currentGsDeviceId() const;

    Clock::time_point m_start = Clock::time_point::min();
    Clock::duration m_frame_period = {};
    uint64_t m_next_part = 0;
    size_t m_parts_per_frame = 0;
    size_t m_data_rate = 0;
    FecBlockDecoder m_rx_decoder;
    gs::core::TxFecBlockEncoder m_encoder;
    std::vector<std::array<uint8_t, sizeof(Packet_Header) + AIR2GROUND_MAX_MTU>> m_block;
    uint32_t m_block_index = 1;
    uint32_t m_primary_count = 0;
    uint32_t m_packets_sent = 0;
};
