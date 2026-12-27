#include "msp_stream_parser.h"

namespace
{

constexpr uint8_t kSymBegin = '$';
constexpr uint8_t kSymProtoV1 = 'M';
constexpr uint8_t kSymProtoV2 = 'X';
// An MSP v1 length byte of 255 announces a jumbo frame with a 16-bit length after the code.
constexpr uint8_t kJumboFrameMinSize = 255;

}

//===================================================================================
//===================================================================================
// Drops any partially received frame; counters are kept.
void MspStreamParser::reset()
{
    m_state = State::Idle;
    m_received = 0;
    m_expected = 0;
}

//===================================================================================
//===================================================================================
// A frame with a known length ends soon, and may be whole if the gap was in something else.
void MspStreamParser::dropHeader()
{
    if (m_state != State::Payload && m_state != State::SkipPayload && m_state != State::ChecksumV1 && m_state != State::ChecksumV2)
    {
        reset();
    }
}

//===================================================================================
//===================================================================================
// Computes one step of the DVB-S2 CRC-8 (polynomial 0xD5) used by MSP v2.
uint8_t MspStreamParser::crc8DvbS2(uint8_t crc, uint8_t value)
{
    crc ^= value;
    for (int bit = 0; bit < 8; bit++)
    {
        crc = (crc & 0x80) ? static_cast<uint8_t>((crc << 1) ^ 0xD5) : static_cast<uint8_t>(crc << 1);
    }
    return crc;
}

//===================================================================================
//===================================================================================
// Chooses the next state once the payload length of a frame is known. A length above
// kMaxPayload switches to SkipPayload: the bytes are consumed but never stored, and the
// frame is counted as oversized instead of being dispatched.
void MspStreamParser::beginPayload()
{
    m_received = 0;
    if (m_expected > kMaxPayload)
    {
        m_state = State::SkipPayload;
        return;
    }
    if (m_expected > 0)
    {
        m_state = State::Payload;
        return;
    }
    m_state = m_v2 ? State::ChecksumV2 : State::ChecksumV1;
}

//===================================================================================
//===================================================================================
// Verifies the checksum of a completely received frame and passes it to the sink.
void MspStreamParser::finishFrame(uint8_t received_checksum, IMspMessageSink& sink)
{
    uint8_t checksum = 0;
    if (m_v2)
    {
        // MSP v2 CRC covers flag, code, length and payload; the flag is the received one.
        checksum = crc8DvbS2(checksum, m_flag);
        checksum = crc8DvbS2(checksum, static_cast<uint8_t>(m_code & 0xFF));
        checksum = crc8DvbS2(checksum, static_cast<uint8_t>(m_code >> 8));
        checksum = crc8DvbS2(checksum, static_cast<uint8_t>(m_expected & 0xFF));
        checksum = crc8DvbS2(checksum, static_cast<uint8_t>((m_expected >> 8) & 0xFF));
        for (uint32_t i = 0; i < m_received; i++)
        {
            checksum = crc8DvbS2(checksum, m_payload[i]);
        }
    }
    else
    {
        // MSP v1 XOR checksum covers length, code, the jumbo length bytes and the payload.
        checksum = m_jumbo ? kJumboFrameMinSize : static_cast<uint8_t>(m_expected);
        checksum ^= static_cast<uint8_t>(m_code);
        if (m_jumbo)
        {
            checksum ^= static_cast<uint8_t>(m_expected & 0xFF);
            checksum ^= static_cast<uint8_t>((m_expected >> 8) & 0xFF);
        }
        for (uint32_t i = 0; i < m_received; i++)
        {
            checksum ^= m_payload[i];
        }
    }

    m_state = State::Idle;
    if (checksum != received_checksum)
    {
        m_stats.checksum_errors++;
        return;
    }

    MspMessage message;
    message.code = m_code;
    message.direction = m_direction;
    message.v2 = m_v2;
    message.flag = m_flag;
    message.payload = m_payload;
    message.size = static_cast<uint16_t>(m_received);
    m_stats.messages++;
    sink.onMspMessage(message);
}

//===================================================================================
//===================================================================================
// Advances the frame state machine over a chunk of bytes.
void MspStreamParser::feed(const uint8_t* data, size_t size, IMspMessageSink& sink)
{
    for (size_t i = 0; i < size; i++)
    {
        const uint8_t byte = data[i];
        switch (m_state)
        {
        case State::Idle:
            if (byte == kSymBegin)
            {
                m_state = State::ProtoIdentifier;
            }
            else
            {
                m_stats.garbage_bytes++;
            }
            break;

        case State::ProtoIdentifier:
            if (byte == kSymProtoV1)
            {
                m_v2 = false;
                m_state = State::DirectionV1;
            }
            else if (byte == kSymProtoV2)
            {
                m_v2 = true;
                m_state = State::DirectionV2;
            }
            else
            {
                m_stats.garbage_bytes++;
                m_state = byte == kSymBegin ? State::ProtoIdentifier : State::Idle;
            }
            break;

        case State::DirectionV1:
        case State::DirectionV2:
            if (byte != '>' && byte != '<' && byte != '!')
            {
                m_stats.garbage_bytes++;
                m_state = byte == kSymBegin ? State::ProtoIdentifier : State::Idle;
                break;
            }
            m_direction = static_cast<char>(byte);
            m_jumbo = false;
            m_flag = 0;
            m_state = m_state == State::DirectionV1 ? State::LengthV1 : State::FlagV2;
            break;

        case State::LengthV1:
            m_expected = byte;
            m_jumbo = byte == kJumboFrameMinSize;
            m_state = State::CodeV1;
            break;

        case State::CodeV1:
            m_code = byte;
            if (m_jumbo)
            {
                m_state = State::JumboLengthLow;
            }
            else
            {
                beginPayload();
            }
            break;

        case State::JumboLengthLow:
            m_expected = byte;
            m_state = State::JumboLengthHigh;
            break;

        case State::JumboLengthHigh:
            m_expected |= static_cast<uint32_t>(byte) << 8;
            beginPayload();
            break;

        case State::FlagV2:
            m_flag = byte;
            m_state = State::CodeV2Low;
            break;

        case State::CodeV2Low:
            m_code = byte;
            m_state = State::CodeV2High;
            break;

        case State::CodeV2High:
            m_code |= static_cast<uint16_t>(byte) << 8;
            m_state = State::LengthV2Low;
            break;

        case State::LengthV2Low:
            m_expected = byte;
            m_state = State::LengthV2High;
            break;

        case State::LengthV2High:
            m_expected |= static_cast<uint32_t>(byte) << 8;
            beginPayload();
            break;

        case State::Payload:
            m_payload[m_received++] = byte;
            if (m_received >= m_expected)
            {
                m_state = m_v2 ? State::ChecksumV2 : State::ChecksumV1;
            }
            break;

        case State::SkipPayload:
            // The payload and the checksum byte of an oversized frame are consumed here.
            m_received++;
            if (m_received > m_expected)
            {
                m_stats.oversized_frames++;
                m_state = State::Idle;
            }
            break;

        case State::ChecksumV1:
        case State::ChecksumV2:
            finishFrame(byte, sink);
            break;
        }
    }
}
