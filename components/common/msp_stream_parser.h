#pragma once

#include <cstddef>
#include <cstdint>

//===================================================================================
//===================================================================================
// One complete MSP frame whose checksum matched. The payload pointer is only valid
// during the sink callback.
struct MspMessage
{
    uint16_t code = 0;
    // '>' from the flight controller, '<' to the flight controller, '!' error reply.
    char direction = 0;
    bool v2 = false;
    uint8_t flag = 0;
    const uint8_t* payload = nullptr;
    uint16_t size = 0;
};

//===================================================================================
//===================================================================================
// Receives the MSP frames recognized by MspStreamParser.
class IMspMessageSink
{
public:
    virtual ~IMspMessageSink() = default;
    virtual void onMspMessage(const MspMessage& message) = 0;
};

//===================================================================================
//===================================================================================
// Error and traffic counters of one MspStreamParser; they only ever increase.
struct MspStreamParserStats
{
    uint32_t messages = 0;
    uint32_t checksum_errors = 0;
    uint32_t oversized_frames = 0;
    uint32_t garbage_bytes = 0;
};

//===================================================================================
//===================================================================================
// Incremental MSP v1 / v1 jumbo / v2 frame parser shared by the air firmware (flight
// controller UART) and the ground station (OpenIPC msposd stream). Bytes may arrive
// split or concatenated in any way; every frame whose checksum matches is passed to
// the sink. Frames that announce a payload larger than kMaxPayload are skipped
// without storing their payload, so no announced length can write past the buffer.
class MspStreamParser
{
public:
#ifdef ESP_PLATFORM
    static constexpr uint16_t kMaxPayload = 1024;
#else
    // The Walksnail Avatar VTX packs a whole screen of the flight OSD into one frame since firmware 39.44.15. With all of
    // the 53 x 20 characters in use that is more than 1024 bytes, and the VTX has room for up to 4096.
    static constexpr uint16_t kMaxPayload = 4096;
#endif

    void reset();
    // Drops a frame of which not even the header is complete. For a gap in the stream: what follows would be taken for
    // the length, and many good frames for the payload.
    void dropHeader();
    void feed(const uint8_t* data, size_t size, IMspMessageSink& sink);
    const MspStreamParserStats& stats() const
    {
        return m_stats;
    }

    static uint8_t crc8DvbS2(uint8_t crc, uint8_t value);

private:
    enum class State : uint8_t
    {
        Idle,
        ProtoIdentifier,
        DirectionV1,
        DirectionV2,
        FlagV2,
        LengthV1,
        CodeV1,
        JumboLengthLow,
        JumboLengthHigh,
        CodeV2Low,
        CodeV2High,
        LengthV2Low,
        LengthV2High,
        Payload,
        SkipPayload,
        ChecksumV1,
        ChecksumV2,
    };

    void beginPayload();
    void finishFrame(uint8_t received_checksum, IMspMessageSink& sink);

    State m_state = State::Idle;
    bool m_v2 = false;
    bool m_jumbo = false;
    char m_direction = 0;
    uint8_t m_flag = 0;
    uint16_t m_code = 0;
    uint32_t m_expected = 0;
    uint32_t m_received = 0;
    uint8_t m_payload[kMaxPayload] = {};
    MspStreamParserStats m_stats = {};
};
