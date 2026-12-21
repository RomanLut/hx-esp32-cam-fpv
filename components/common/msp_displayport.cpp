#include "msp_displayport.h"

//===================================================================================
//===================================================================================
// Decodes one MSP_DISPLAYPORT payload: the first byte is the sub-command; WRITE_STRING
// is followed by row, column, attribute and the characters up to the end of the payload.
bool decodeMspDisplayPort(const uint8_t* payload, size_t size, IMspDisplayPortSink& sink)
{
    if (payload == nullptr || size == 0)
    {
        return false;
    }

    switch (payload[0])
    {
    case MSP_DP_CLEAR_SCREEN:
        sink.clearScreen();
        return true;

    case MSP_DP_WRITE_STRING:
        if (size < 4)
        {
            return false;
        }
        sink.writeString(payload[1], payload[2], payload[3], payload + 4, size - 4);
        return true;

    case MSP_DP_DRAW_SCREEN:
        sink.drawScreen();
        return true;

    case MSP_DP_SET_OPTIONS:
        sink.setOptions(size > 1 ? payload[1] : 0, size > 2 ? payload[2] : 0);
        return true;

    case MSP_DP_HEARTBEAT:
    case MSP_DP_RELEASE:
    default:
        return true;
    }
}
