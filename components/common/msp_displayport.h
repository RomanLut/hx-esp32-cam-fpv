#pragma once

#include <cstddef>
#include <cstdint>

#define MSP_DISPLAYPORT_CODE 182

//===================================================================================
//===================================================================================
// Receives the MSP DisplayPort (MSP code 182) sub-commands of a flight controller OSD.
class IMspDisplayPortSink
{
public:
    virtual ~IMspDisplayPortSink() = default;
    virtual void clearScreen() = 0;
    // attribute is the raw DisplayPort attribute byte (font page in the low bits, blink
    // and version flags above); text is not null-terminated.
    virtual void writeString(uint8_t row, uint8_t col, uint8_t attribute, const uint8_t* text, size_t length) = 0;
    virtual void drawScreen() = 0;
    // Optional: SET_OPTIONS carries the font index and the canvas/resolution type.
    virtual void setOptions(uint8_t /*font*/, uint8_t /*resolution*/)
    {
    }
};

//===================================================================================
//===================================================================================
// Sub-command identifiers of MSP_DISPLAYPORT.
enum MspDisplayPortSubCommand : uint8_t
{
    MSP_DP_HEARTBEAT = 0,
    MSP_DP_RELEASE = 1,
    MSP_DP_CLEAR_SCREEN = 2,
    MSP_DP_WRITE_STRING = 3,
    MSP_DP_DRAW_SCREEN = 4,
    MSP_DP_SET_OPTIONS = 5,
};

// Decodes one MSP_DISPLAYPORT payload into sink calls. Returns false for an empty or
// truncated payload.
bool decodeMspDisplayPort(const uint8_t* payload, size_t size, IMspDisplayPortSink& sink);

// The same for a payload of a Walksnail Avatar VTX, which packs all texts of the flight controller's screen into
// one: MSP_DP_PACKED_SCREEN, a counter, 0, then for each text the length of its record, row, column, attribute and
// the characters. False for any other payload, and when the records do not fill it exactly.
constexpr uint8_t MSP_DP_PACKED_SCREEN = 53;
bool decodePackedMspScreen(const uint8_t* payload, size_t size, IMspDisplayPortSink& sink);
