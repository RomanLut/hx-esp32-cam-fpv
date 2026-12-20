#include "hx_mavlink_parser.h"

#include <cstddef>
#include <cstring>

#define MAVLINK_FRAME_START_V1  0xFE
#define MAVLINK_FRAME_START_V2  0xFD

// CRC_EXTRA seeds generated from pymavlink 2.4.50 (dialect "all" without the test
// messages). const: the tables stay in flash, not in RAM.
// CRC_EXTRA of message ids 0...255; 0: the id is not defined.
static const uint8_t HX_MAVLINK_MESSAGE_CRCS[256] =
{
    50, 124, 137, 0, 237, 217, 104, 119, 0, 0, 0, 89, 0, 0, 0, 0,
    0, 0, 0, 0, 214, 159, 220, 168, 24, 23, 170, 144, 67, 115, 39, 246,
    185, 104, 237, 244, 222, 212, 9, 254, 230, 28, 28, 132, 221, 232, 11, 153,
    41, 39, 78, 196, 0, 3, 15, 3, 0, 0, 0, 0, 0, 167, 183, 119,
    191, 118, 148, 21, 0, 243, 124, 0, 0, 38, 20, 158, 152, 143, 0, 0,
    0, 106, 49, 22, 143, 140, 5, 150, 0, 231, 183, 63, 54, 47, 0, 0,
    0, 0, 0, 0, 175, 102, 158, 208, 56, 93, 138, 108, 32, 185, 84, 34,
    174, 124, 237, 4, 76, 128, 56, 116, 134, 237, 203, 250, 87, 203, 220, 25,
    226, 46, 29, 223, 85, 6, 229, 203, 1, 195, 109, 168, 181, 47, 72, 131,
    127, 0, 103, 154, 178, 200, 134, 219, 208, 188, 84, 22, 19, 21, 134, 0,
    78, 68, 189, 127, 154, 21, 21, 144, 1, 234, 73, 181, 22, 83, 167, 138,
    234, 240, 47, 189, 52, 174, 229, 85, 159, 186, 72, 0, 0, 0, 0, 92,
    36, 71, 98, 120, 0, 0, 0, 0, 134, 205, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 69, 101, 50, 202, 17, 162, 34, 71, 15, 119,
    102, 208, 207, 0, 0, 0, 163, 105, 151, 35, 150, 179, 0, 0, 0, 0,
    0, 90, 104, 85, 95, 130, 184, 81, 8, 204, 49, 170, 44, 83, 46, 0
};

// Message ids above 255 (sorted) and their CRC_EXTRA.
static const uint16_t HX_MAVLINK_EXT_MESSAGE_IDS[] =
{
    256, 257, 258, 259, 260, 261, 262, 263, 264, 265, 266, 267,
    268, 269, 270, 271, 275, 276, 277, 280, 281, 282, 283, 284,
    285, 286, 287, 288, 295, 296, 299, 301, 310, 311, 320, 321,
    322, 323, 324, 330, 331, 332, 333, 335, 339, 340, 345, 350,
    360, 370, 373, 375, 376, 385, 386, 387, 388, 390, 420, 435,
    436, 437, 441, 513, 8002, 8003, 8004, 8005, 8006, 8007, 8008, 8009,
    8010, 8011, 8012, 8013, 8014, 8015, 8016, 9000, 9005, 10001, 10002, 10003,
    10004, 10005, 10006, 10007, 10008, 10151, 11000, 11001, 11002, 11003, 11004, 11005,
    11010, 11011, 11020, 11030, 11031, 11032, 11033, 11034, 11035, 11036, 11037, 11038,
    11039, 11040, 11041, 11042, 11043, 11044, 11060, 12900, 12901, 12902, 12903, 12904,
    12905, 12915, 12918, 12919, 12920, 42000, 42001, 50001, 50002, 50003, 50004, 50005,
    52000, 52001, 60000, 60010, 60011, 60012, 60013, 60014, 60020, 60040, 60041, 60045,
    60046, 60047, 60050, 60051, 60052, 60053
};

// Payload length of message ids 0...255 without extension fields: the only length a
// MAVLink 1 packet of that message can have (MAVLink 1 has no extensions and no trimming).
static const uint8_t HX_MAVLINK_V1_PAYLOAD_LENGTHS[256] =
{
    9, 31, 12, 0, 14, 28, 3, 32, 0, 0, 0, 6, 0, 0, 0, 0,
    0, 0, 0, 0, 20, 2, 25, 23, 30, 101, 22, 26, 16, 14, 28, 32,
    28, 28, 22, 22, 21, 6, 6, 37, 4, 4, 2, 2, 4, 2, 2, 3,
    13, 12, 37, 4, 0, 5, 27, 25, 0, 0, 0, 0, 0, 72, 26, 181,
    225, 42, 6, 4, 0, 11, 18, 0, 0, 37, 20, 35, 33, 3, 0, 0,
    0, 22, 39, 37, 53, 51, 53, 51, 0, 28, 56, 42, 33, 81, 0, 0,
    0, 0, 0, 0, 26, 32, 32, 20, 32, 62, 44, 64, 84, 9, 254, 16,
    12, 36, 44, 64, 22, 6, 14, 12, 97, 2, 2, 113, 35, 6, 79, 35,
    35, 22, 13, 255, 14, 18, 43, 8, 22, 14, 36, 43, 41, 32, 243, 14,
    93, 0, 100, 36, 60, 30, 42, 8, 4, 12, 15, 13, 6, 15, 14, 0,
    12, 3, 8, 28, 44, 3, 9, 22, 12, 18, 34, 66, 98, 8, 48, 19,
    3, 20, 24, 29, 45, 4, 40, 2, 206, 7, 29, 0, 0, 0, 0, 27,
    44, 22, 25, 37, 0, 0, 0, 0, 42, 14, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 8, 3, 3, 6, 7, 2, 32, 42, 3, 47,
    45, 65, 8, 0, 0, 0, 42, 40, 63, 182, 40, 42, 0, 0, 0, 0,
    0, 32, 52, 53, 6, 2, 38, 19, 254, 36, 30, 18, 18, 51, 9, 0
};

static const uint8_t HX_MAVLINK_EXT_MESSAGE_CRCS[] =
{
    71, 131, 187, 92, 146, 179, 12, 133, 49, 26, 193, 35, 14, 109, 59, 22,
    126, 18, 62, 70, 48, 123, 74, 99, 137, 210, 1, 20, 234, 158, 19, 243,
    28, 95, 243, 88, 243, 78, 132, 23, 91, 236, 231, 225, 199, 99, 209, 232,
    11, 75, 117, 251, 199, 147, 132, 4, 8, 156, 20, 134, 193, 30, 169, 99,
    218, 231, 172, 251, 97, 64, 234, 144, 155, 20, 54, 222, 200, 23, 149, 113,
    117, 209, 186, 4, 133, 103, 193, 71, 240, 195, 134, 15, 234, 64, 11, 93,
    46, 106, 205, 144, 133, 85, 195, 79, 128, 177, 130, 47, 142, 132, 208, 201,
    193, 189, 162, 114, 254, 140, 249, 77, 49, 94, 139, 7, 20, 227, 239, 246,
    181, 62, 240, 152, 13, 239, 4, 208, 183, 99, 129, 134, 202, 156, 191, 14,
    171, 55, 220, 245, 101, 45
};

//=====================================================================
//=====================================================================
HXMavlinkParser::HXMavlinkParser(bool mavlinkV2)
{
    this->v2 = mavlinkV2;
    this->state = MPS_IDLE;
    this->expectedLength = 0;
    this->reset();
}

//===================================================================================
//===================================================================================
// Forgets everything: no candidate, no buffered bytes, no output.
void HXMavlinkParser::reset()
{
    this->state = MPS_IDLE;
    this->sbufBase = 0;
    this->sbufEnd = 0;
    this->sbufOut = 0;
    this->sbufIndex = 0;
    this->bGotPacket = false;
}

//=====================================================================
//=====================================================================
void HXMavlinkParser::crc_init(uint16_t* crcAccum)
{
    *crcAccum = 0xffff;
}

//=====================================================================
//=====================================================================
uint16_t HXMavlinkParser::crc_calculate(const uint8_t* pBuffer, uint16_t length)
{
    uint16_t crcTmp;
    this->crc_init(&crcTmp);
	while (length--) 
    {
        this->crc_accumulate(*pBuffer++, &crcTmp);
    }
    return crcTmp;
}

//=====================================================================
//=====================================================================
void HXMavlinkParser::crc_accumulate(uint8_t data, uint16_t *crcAccum)
{
        uint8_t tmp;

        tmp = data ^ (uint8_t)(*crcAccum &0xff);
        tmp ^= (tmp<<4);
        *crcAccum = (*crcAccum>>8) ^ (tmp<<8) ^ (tmp <<3) ^ (tmp>>4);
}

//===================================================================================
//===================================================================================
// Takes the packet completed by the previous call out of the candidate position, then
// moves the candidate and the bytes not parsed yet down to the end of the output region,
// which removes the done bytes in between.
void HXMavlinkParser::consumeAndCompact()
{
    // Completion is reported by one call only. Keeping it latched would make bytes after
    // a packet look like additional boundaries to stream filters and injectors.
    if ( this->bGotPacket )
    {
        this->sbufBase += this->sbufIndex;
        this->sbufIndex = 0;
        this->bGotPacket = false;
    }

    if ( this->sbufBase > this->sbufOut )
    {
        const int rest = this->sbufEnd - this->sbufBase;
        if ( rest > 0 )
        {
            memmove(&this->sbuf[this->sbufOut], &this->sbuf[this->sbufBase], rest);
        }
        this->sbufEnd = this->sbufOut + rest;
        this->sbufBase = this->sbufOut;
    }
}

//===================================================================================
//===================================================================================
// Adds one input byte and parses the buffered bytes up to the end or to the first
// completed packet.
void HXMavlinkParser::processByte(uint8_t byte)
{
    this->consumeAndCompact();

    if ( this->sbufEnd >= sizeof(this->sbuf) )
    {
        // No room: the caller did not write the output in time (see getRoom()). The
        // output is given up; memory safety comes first.
        this->sbufOut = 0;
        this->consumeAndCompact();
        if ( this->sbufEnd >= sizeof(this->sbuf) )
        {
            // Cannot be reached: an unfinished candidate is shorter than the longest
            // packet, which is the buffer size.
            this->reset();
        }
    }

    this->sbuf[this->sbufEnd++] = byte;
    this->parseBuffered();
}

//===================================================================================
//===================================================================================
// Parses buffered bytes like processByte(), without a new byte: used after gotPacket()
// while hasUnparsedBytes() is true.
void HXMavlinkParser::continueParsing()
{
    this->consumeAndCompact();
    this->parseBuffered();
}

//===================================================================================
//===================================================================================
// Moves the packet just completed to the end of the output region and takes it out of the
// candidate position. The output region is in front of the candidate, so the packet moves
// down (or stays) and nothing that is still needed is overwritten.
void HXMavlinkParser::movePacketToOutput()
{
    if ( !this->bGotPacket )
    {
        return;
    }
    const int length = this->sbufIndex;
    if ( this->sbufBase != this->sbufOut )
    {
        memmove(&this->sbuf[this->sbufOut], &this->sbuf[this->sbufBase], length);
    }
    this->sbufOut += length;
    this->sbufBase += length;
    this->sbufIndex = 0;
    this->bGotPacket = false;
}

//===================================================================================
//===================================================================================
// Packets kept for output, in input order.
const uint8_t* HXMavlinkParser::getOutputBytes() const
{
    return &this->sbuf[0];
}

//===================================================================================
//===================================================================================
// Number of bytes kept for output.
int HXMavlinkParser::getOutputLength() const
{
    return this->sbufOut;
}

//===================================================================================
//===================================================================================
// Empties the output region after the caller wrote (or dropped) it.
void HXMavlinkParser::clearOutput()
{
    this->sbufOut = 0;
}

//===================================================================================
//===================================================================================
// Free bytes of the buffer after the next compaction: its size minus the output region,
// the candidate and the bytes not parsed yet.
int HXMavlinkParser::getRoom() const
{
    const int consumed = this->bGotPacket ? this->sbufIndex : 0;
    return (int)sizeof(this->sbuf) - this->sbufOut - ( this->sbufEnd - this->sbufBase - consumed );
}

//===================================================================================
//===================================================================================
// Runs the packet state machine over the buffered bytes that are not parsed yet. Stops at
// the end of the buffer or after a completed packet. A rejected candidate gives up its
// start byte only: parsing goes on with the byte after it, so no data moves and a packet
// whose head was taken by a false start is still found.
void HXMavlinkParser::parseBuffered()
{
    while ( this->sbufBase + this->sbufIndex < this->sbufEnd )
    {
        const uint8_t* p = &this->sbuf[this->sbufBase];
        const uint8_t byte = p[this->sbufIndex];
        // version of the candidate, from its start byte
        const bool packetV2 = p[0] == MAVLINK_FRAME_START_V2;
        bool reject = false;

        switch ( this->state )
        {
            case MPS_IDLE:
                if ( byte == MAVLINK_FRAME_START_V1 || ( this->v2 && byte == MAVLINK_FRAME_START_V2 ) )
                {
                    this->state = MPS_LENGTH;
                    this->sbufIndex = 1;
                }
                else
                {
                    // not part of a packet
                    this->sbufBase++;
                }
                break;

            case MPS_LENGTH:
                this->state = MPS_BODY;
                this->sbufIndex = 2;
                this->expectedLength = packetV2 ? (int)byte + 8 + 2: (int)byte + 4 + 2;
                break;

            case MPS_BODY:
                this->sbufIndex++;
                this->expectedLength--;

                // MAVLink 2 defines only the signed bit (0x01) of the incompatibility flags.
                // Like the reference MAVLink parser, reject other bits at once: nearly every
                // false start (a 0xFD inside data) ends here after three bytes.
                if ( packetV2 && this->sbufIndex == 3 && (byte & ~0x01) != 0 )
                {
                    reject = true;
                    break;
                }

                // The signed flag is the first MAVLink 2 body byte. Its 13-byte
                // signature follows the checksum and is part of the frame boundary.
                if ( packetV2 && this->sbufIndex == 3 && (byte & 0x01) != 0 )
                {
                    this->expectedLength += HX_MAVLINK_SIGNATURE_BLOCK_LEN;
                }

                // The header is complete. A message id without a CRC_EXTRA seed cannot be
                // validated, so it is not a packet for this parser: rejected here, not
                // after its whole length (with a seed of 0 a made-up id could pass).
                // The header always ends before the checksum, so the id is known below.
                //
                // A MAVLink 1 packet has no flags byte to reject a false start early, and
                // a start byte value in data left after a lost radio packet (e.g. FE FF
                // from an RC channel value of 65534) would hide up to 263 following bytes,
                // several RC commands, until its checksum fails. MAVLink 1 has neither
                // extension fields nor trimming, so each message has exactly one payload
                // length; any other length is rejected here. This also keeps a malformed
                // MAVLink 1 RC_CHANNELS_OVERRIDE (not 18 bytes) from being an RC command.
                // MAVLink 2 lengths are not checked: trimming makes a packet shorter, and
                // a newer sender may know extension fields this table does not.
                if ( this->sbufIndex == ( packetV2 ? HX_MAVLINK_NUM_HEADER_BYTES : HX_MAVLINK_CORE_HEADER_MAVLINK1_LEN + 1 ) )
                {
                    const int msgId = this->getMessageId();
                    if ( getCrcExtra(msgId) < 0 ||
                         ( !packetV2 && p[1] != HX_MAVLINK_V1_PAYLOAD_LENGTHS[msgId] ) )
                    {
                        reject = true;
                        break;
                    }
                }

                if ( this->expectedLength == 0 )
                {
                    const int signatureLength =
                        packetV2 && (p[2] & 0x01) != 0 ? HX_MAVLINK_SIGNATURE_BLOCK_LEN : 0;
                    const int crcOffset = this->sbufIndex - signatureLength - HX_MAVLINK_NUM_CHECKSUM_BYTES;
                    int crc1 = (p[crcOffset + 1] << 8) | p[crcOffset];

                    const int header_len = packetV2 ? HX_MAVLINK_CORE_HEADER_LEN : HX_MAVLINK_CORE_HEADER_MAVLINK1_LEN;
                    int len = p[1];

                    uint16_t checksum = crc_calculate(&p[1], header_len + len);
                    crc_accumulate(static_cast<uint8_t>(getCrcExtra(this->getMessageId())), &checksum);

                    if ( crc1 == checksum )
                    {
                        // sbufIndex stays the packet length until the next call consumes it
                        this->bGotPacket = true;
                        this->state = MPS_IDLE;
                        return;
                    }
                    reject = true;
                }
                break;
        }

        if ( reject )
        {
            this->sbufBase++;
            this->sbufIndex = 0;
            this->state = MPS_IDLE;
        }
    }
}

//=====================================================================
//=====================================================================
bool HXMavlinkParser::gotPacket()
{
    return this->bGotPacket;
}

//=====================================================================
//=====================================================================

const uint8_t* HXMavlinkParser::getPacketBuffer()
{
    return this->bGotPacket ? &(this->sbuf[this->sbufBase]) : NULL;
}

//=====================================================================
//=====================================================================
int HXMavlinkParser::getPacketLength()
{
    return this->bGotPacket ? this->sbufIndex : 0;
}

//=====================================================================
//=====================================================================
// Message id of the completed packet (or of a candidate whose header is complete).
int HXMavlinkParser::getMessageId() const
{
    // decoded from bytes: the packet can be at any buffer offset and as short as 8 bytes (v1)
    const uint8_t* p = &this->sbuf[this->sbufBase];
    if ( p[0] != MAVLINK_FRAME_START_V2 )
    {
        return p[5];
    }
    return p[7] + ((int)(p[8]) << 8) + ((int)(p[9]) << 16);
}

//===================================================================================
//===================================================================================
// Returns one decoded RC channel of the completed RC_CHANNELS_OVERRIDE packet,
// neutralizing absent and non-PWM MAVLink values. Reads only bytes inside the payload:
// MAVLink 2 trims trailing zero bytes, so the packet can be shorter than 50 bytes, and
// the MAVLink 1 message has the first 8 channels only (same payload layout, 18 bytes).
uint16_t HXMavlinkParser::getRCChannelValue(int channelIndex) const
{
    if ( !this->bGotPacket || ( channelIndex < 1 ) || ( channelIndex > 18 ) ) 
    {
        return 1500;
    }

    const uint8_t* p = &this->sbuf[this->sbufBase];
    const int payloadLength = p[1];
    const int payloadOffset = channelIndex <= 8
        ? (channelIndex - 1) * 2
        : 18 + (channelIndex - 9) * 2;
    const uint8_t* payload = p +
        ( p[0] == MAVLINK_FRAME_START_V2 ? HX_MAVLINK_NUM_HEADER_BYTES : HX_MAVLINK_CORE_HEADER_MAVLINK1_LEN + 1 );

    // MAVLink 2 may trim either or both trailing bytes of an extension field.
    // Missing bytes decode as zero; never read the following checksum as RC data.
    uint16_t value = 0;
    if ( payloadOffset < payloadLength )
    {
        value = payload[payloadOffset];
    }
    if ( payloadOffset + 1 < payloadLength )
    {
        value |= static_cast<uint16_t>(payload[payloadOffset + 1]) << 8;
    }

    // handle zero and ignore/release representation and expects
    if ( value == 0 || value == UINT16_MAX || value == UINT16_MAX - 1 )
    {
        return 1500;
    }

    return value;
}

//===================================================================================
//===================================================================================
// Replaces one present RC override channel and updates the checksum. Returns false, and
// changes nothing, for a channel the packet does not have (MAVLink 1 has 8 channels; a
// MAVLink 2 payload can be trimmed) and for a signed packet.
bool HXMavlinkParser::setRCChannelValue(uint8_t channelIndex, uint16_t value)
{
    if (!this->bGotPacket ||
        this->getMessageId() != HX_MAXLINK_RC_CHANNELS_OVERRIDE ||
        channelIndex < 1 || channelIndex > 18)
    {
        return false;
    }

    // A signed frame cannot be changed without the signing key because its
    // signature covers the checksum and the complete MAVLink packet.
    uint8_t* p = &this->sbuf[this->sbufBase];
    const bool packetV2 = p[0] == MAVLINK_FRAME_START_V2;
    if (packetV2 && (p[2] & 0x01) != 0)
    {
        return false;
    }
    const int headerBytes = packetV2 ? HX_MAVLINK_NUM_HEADER_BYTES : HX_MAVLINK_CORE_HEADER_MAVLINK1_LEN + 1;

    const int payloadOffset = channelIndex <= 8 ?
        (channelIndex - 1) * 2 : 18 + (channelIndex - 9) * 2;
    if (payloadOffset + 1 >= p[1])
    {
        return false;
    }

    uint8_t* payload = &p[headerBytes];
    payload[payloadOffset] = static_cast<uint8_t>(value);
    payload[payloadOffset + 1] = static_cast<uint8_t>(value >> 8);

    uint16_t checksum = this->crc_calculate(&p[1], headerBytes - 1 + p[1]);
    this->crc_accumulate(HX_MAVLINK_MESSAGE_CRCS[HX_MAXLINK_RC_CHANNELS_OVERRIDE], &checksum);
    const int crcOffset = headerBytes + p[1];
    p[crcOffset] = static_cast<uint8_t>(checksum);
    p[crcOffset + 1] = static_cast<uint8_t>(checksum >> 8);
    return true;
}

//===================================================================================
//===================================================================================
// True right after gotPacket() when bytes behind that packet are buffered but not parsed.
bool HXMavlinkParser::hasUnparsedBytes() const
{
    return this->sbufBase + this->sbufIndex < this->sbufEnd;
}

//===================================================================================
//===================================================================================
// Number of buffered bytes behind the packet just completed: the input bytes that arrived
// after its last byte. 0 for a packet completed by the byte just added.
int HXMavlinkParser::getUnparsedLength() const
{
    return this->sbufEnd - this->sbufBase - this->sbufIndex;
}

//===================================================================================
//===================================================================================
// Returns the CRC_EXTRA seed of a message id, or -1 for an id the tables do not define
// (no defined message has the seed 0, which marks the gaps of the first table).
int HXMavlinkParser::getCrcExtra(int msgId)
{
    if ( msgId < 0 )
    {
        return -1;
    }
    if ( msgId < (int)sizeof(HX_MAVLINK_MESSAGE_CRCS) )
    {
        return HX_MAVLINK_MESSAGE_CRCS[msgId] != 0 ? HX_MAVLINK_MESSAGE_CRCS[msgId] : -1;
    }

    // binary search in the sorted ids above 255
    int low = 0;
    int high = (int)(sizeof(HX_MAVLINK_EXT_MESSAGE_IDS) / sizeof(HX_MAVLINK_EXT_MESSAGE_IDS[0])) - 1;
    while ( low <= high )
    {
        const int mid = (low + high) / 2;
        if ( HX_MAVLINK_EXT_MESSAGE_IDS[mid] == msgId )
        {
            return HX_MAVLINK_EXT_MESSAGE_CRCS[mid];
        }
        if ( HX_MAVLINK_EXT_MESSAGE_IDS[mid] < msgId )
        {
            low = mid + 1;
        }
        else
        {
            high = mid - 1;
        }
    }
    return -1;
}
