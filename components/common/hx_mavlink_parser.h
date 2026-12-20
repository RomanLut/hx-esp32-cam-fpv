#pragma once

#include <stdint.h>

#define HX_MAVLINK_MAX_PAYLOAD_LEN 255 ///< Maximum payload length
#define HX_MAVLINK_CORE_HEADER_LEN 9 ///< Length of core header (of the comm. layer)
#define HX_MAVLINK_CORE_HEADER_MAVLINK1_LEN 5 ///< Length of MAVLink1 core header (of the comm. layer)
#define HX_MAVLINK_NUM_HEADER_BYTES (HX_MAVLINK_CORE_HEADER_LEN + 1) ///< Length of all header bytes, including core and stx
#define HX_MAVLINK_NUM_CHECKSUM_BYTES 2
#define HX_MAVLINK_NUM_NON_PAYLOAD_BYTES (HX_MAVLINK_NUM_HEADER_BYTES + HX_MAVLINK_NUM_CHECKSUM_BYTES)

#define HX_MAVLINK_SIGNATURE_BLOCK_LEN 13

#define HX_MAVLINK_MAX_PACKET_LEN (HX_MAVLINK_MAX_PAYLOAD_LEN + HX_MAVLINK_NUM_NON_PAYLOAD_BYTES + HX_MAVLINK_SIGNATURE_BLOCK_LEN) ///< Maximum packet length

//=====================================================================
//=====================================================================
// MAVLink 2 header as it is on the wire (layout reference; the parser decodes bytes).
struct __attribute__((packed)) HXMAVLinkMsgHeader
{
    // MAVLink v2 framing byte 0xFD
    uint8_t stx; 

    // Payload length; MAVLink 2 removes trailing zero bytes from the 38-byte maximum.
    uint8_t payload_length;

    // Incompatibility flags (typically 0x00)
    uint8_t incompatibility_flags;

    // Compatibility flags (typically 0x00)
    uint8_t compatibility_flags;

    // Sequence number (increments with each message sent)
    uint8_t sequence_number;

    // System ID (identifies the sending system, e.g., GCS or UAV)
    uint8_t system_id;

    // Component ID (identifies the sending component, e.g., autopilot)
    uint8_t component_id;

    // Message ID for RC_CHANNELS_OVERRIDE (70 in little-endian format)
    uint8_t message_id[3] = {0x46, 0x00, 0x00};
};

#define HX_MAXLINK_RC_CHANNELS_OVERRIDE 70
//=====================================================================
//=====================================================================
// MAVLink 2 RC_CHANNELS_OVERRIDE as it is on the wire, untrimmed (50 bytes, no padding).
// Layout reference only: a received packet may be shorter (MAVLink 2 trims trailing zero
// bytes) and may sit at the very end of the parser's buffer, so it must not be accessed
// through this struct; use HXMavlinkParser::getRCChannelValue().
struct __attribute__((packed)) HXMAVLinkRCChannelsOverride 
{
    // MAVLink v2 framing byte 0xFD
    uint8_t stx; 

    // Payload length; MAVLink 2 removes trailing zero bytes from the 38-byte maximum.
    uint8_t payload_length;

    // Incompatibility flags (typically 0x00)
    uint8_t incompatibility_flags;

    // Compatibility flags (typically 0x00)
    uint8_t compatibility_flags;

    // Sequence number (increments with each message sent)
    uint8_t sequence_number;

    // System ID (identifies the sending system, e.g., GCS or UAV)
    uint8_t system_id;

    // Component ID (identifies the sending component, e.g., autopilot)
    uint8_t component_id;

    // Message ID for RC_CHANNELS_OVERRIDE (70 in little-endian format)
    uint8_t message_id[3] = {0x46, 0x00, 0x00};

    // Payload: Override values for 18 RC channels, and target system/component
    uint16_t chan1_raw;  // Channel 1 value (0 to 65535)
    uint16_t chan2_raw;  // Channel 2 value (0 to 65535)
    uint16_t chan3_raw;  // Channel 3 value (0 to 65535)
    uint16_t chan4_raw;  // Channel 4 value (0 to 65535)
    uint16_t chan5_raw;  // Channel 5 value (0 to 65535)
    uint16_t chan6_raw;  // Channel 6 value (0 to 65535)
    uint16_t chan7_raw;  // Channel 7 value (0 to 65535)
    uint16_t chan8_raw;  // Channel 8 value (0 to 65535)

    uint8_t target_system;    // Target system ID
    uint8_t target_component; // Target component ID

    uint16_t chan9_raw;  // Channel 9 value (0 to 65535)
    uint16_t chan10_raw; // Channel 10 value (0 to 65535)
    uint16_t chan11_raw; // Channel 11 value (0 to 65535)
    uint16_t chan12_raw; // Channel 12 value (0 to 65535)
    uint16_t chan13_raw; // Channel 13 value (0 to 65535)
    uint16_t chan14_raw; // Channel 14 value (0 to 65535)
    uint16_t chan15_raw; // Channel 15 value (0 to 65535)
    uint16_t chan16_raw; // Channel 16 value (0 to 65535)
    uint16_t chan17_raw; // Channel 17 value (0 to 65535)
    uint16_t chan18_raw; // Channel 18 value (0 to 65535)

    // Checksum (calculated over the message starting from payload_length)
    uint16_t checksum;
};

static_assert(sizeof(HXMAVLinkRCChannelsOverride) == 50, "wire layout");

//=====================================================================
//=====================================================================
// MAVLink stream parser that finds packets again after a false start.
//
// Only packet boundaries and checksums decide; there are no timeouts, MAVLink may arrive
// at any speed.
//
// All bytes that may still belong to a packet are kept in sbuf; the current candidate
// packet starts at sbufBase. When a candidate is rejected (unknown MAVLink 2
// incompatibility flags, a message id without CRC_EXTRA, a MAVLink 1 payload length the
// message does not have, or checksum mismatch) only its start byte is given up and the
// bytes after it are parsed again. Without that, a start byte value inside data (e.g. an
// RC channel value of 1533 = FD 05) makes the parser swallow the head of the next real
// packet, and with a repeating stream (constant RC frames after a lost radio packet) it
// never finds a packet again.
// Limits:
// - a false start that happens to have a valid checksum is accepted; the stream then has
//   two valid readings and the parser cannot tell which one is meant.
// - a message whose CRC_EXTRA is not in the tables (a dialect they do not cover) cannot be
//   validated: it is not a packet for this parser, and its bytes are searched for packets.
//
// - the 13-byte signature of a signed packet follows the checksum and cannot be checked
//   without the key: if the radio packet with the signature is lost, the next 13 bytes
//   are taken for it. The signed packet is then reported one radio packet late, and the
//   packet that lost its head to it is dropped.
//
// A MAVLink 2 parser accepts MAVLink 1 packets too, like the reference parser: the version
// of each packet comes from its start byte (0xFD or 0xFE).
//
// Packets found while parsing bytes again are reported one per call: after gotPacket(),
// hasUnparsedBytes() tells that buffered bytes are left; they are parsed by
// continueParsing() or by the next processByte().
// Such a packet is reported later than its last byte arrived: when the false start in
// front of it is rejected, which can be any time later. Callers that act on packets (RC
// commands) must not take it for a new one: getUnparsedLength() is the number of bytes
// that arrived after the packet's last byte; a caller uses the packet as a command only
// if its last byte is part of the input it is processing.
//
// Output region: a caller that forwards only valid packets, and has no buffer of its own,
// moves each packet it wants to send to the front of sbuf (movePacketToOutput()) and
// writes getOutputBytes()[0..getOutputLength()) in one piece, then clearOutput().
class HXMavlinkParser
{
private:

    typedef enum
    {
        MPS_IDLE,
        MPS_LENGTH,
        MPS_BODY
    } TMavParserState;
  
    // true: MAVLink 2 and MAVLink 1 packets are accepted; false: MAVLink 1 only
    bool v2;

    uint8_t state;
    // sbuf[0..sbufOut): packets kept for output. sbuf[sbufBase..sbufEnd): candidate packet
    // and bytes not parsed yet. Bytes between sbufOut and sbufBase are done (not part of a
    // packet, or a consumed packet) and are removed by the next compaction.
    uint16_t sbufBase;
    uint16_t sbufEnd;
    uint16_t sbufOut;
    int expectedLength;

    uint8_t sbuf[HX_MAVLINK_MAX_PACKET_LEN]; 
    // parsed bytes of the candidate (or length of the packet just completed)
    int sbufIndex;

    bool bGotPacket;

    void crc_init(uint16_t* crcAccum);
    uint16_t crc_calculate(const uint8_t* pBuffer, uint16_t length);
    void crc_accumulate(uint8_t data, uint16_t *crcAccum);
    void consumeAndCompact();
    void parseBuffered();
public:
    HXMavlinkParser(bool mavlinkV2);

    void processByte(uint8_t byte);
    // Forgets everything: no candidate, no buffered bytes, no output.
    void reset();

    // True after a call that completed a packet with a valid checksum.
    bool gotPacket();
    const uint8_t* getPacketBuffer();
    int getPacketLength();

    int getMessageId() const;
    // One RC channel (1...18) of the completed RC_CHANNELS_OVERRIDE packet.
    uint16_t getRCChannelValue(int channelIndex) const;
    bool setRCChannelValue(uint8_t channelIndex, uint16_t value);

    // True right after gotPacket() when bytes behind that packet are buffered but not
    // parsed yet (only after a rejected candidate was parsed again).
    bool hasUnparsedBytes() const;
    // Number of those bytes: how many input bytes arrived after the packet's last byte.
    int getUnparsedLength() const;
    // Parses buffered bytes like processByte(), without a new byte.
    void continueParsing();

    // Output region, see the class comment. movePacketToOutput() takes the packet just
    // completed (after it, the packet getters are no longer valid).
    void movePacketToOutput();
    const uint8_t* getOutputBytes() const;
    int getOutputLength() const;
    void clearOutput();
    // Free bytes of the buffer. At 0 the caller must write and clear the output before the
    // next processByte(), or the output is lost.
    int getRoom() const;

    // CRC_EXTRA seed of a MAVLink message id, or -1 when the tables do not know the id.
    static int getCrcExtra(int msgId);
};

// The air unit has little RAM: resync and output work inside the existing packet buffer.
static_assert(sizeof(HXMavlinkParser) == 300, "HXMavlinkParser must not grow");
