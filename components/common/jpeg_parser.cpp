#include "jpeg_parser.h"

//=============================================================================================
//=============================================================================================
//Looks for the frame header. The picture may be damaged or cut off anywhere, so every read is checked.
bool getJPEGDimensions(const uint8_t* buffer, int& width, int& height, size_t size) 
{
    size_t i = 2; //skip ff d8

    while (i + 1 < size) 
    {
        // Check for the 0xFF marker
        if (buffer[i] != 0xFF) 
        {
            i++;
            continue;
        }

        uint8_t marker = buffer[i + 1];

        // Check if it's a start of frame marker (0xC0 - 0xC3)
        if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2 || marker == 0xC3) 
        {
            if (i + 8 >= size) return false;
            height = (buffer[i + 5] << 8) + buffer[i + 6];
            width = (buffer[i + 7] << 8) + buffer[i + 8];
            return true;
        }
        
        // Skip this marker segment
        if (i + 3 >= size) return false;
        uint16_t segmentLength = (buffer[i + 2] << 8) + buffer[i + 3];
        i += 2 + segmentLength;
    }
    
    return false;
}
