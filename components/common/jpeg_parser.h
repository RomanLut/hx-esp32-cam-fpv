#include <stdio.h>
#include <stdint.h>
#include <string.h>

//Reads no more than "size" bytes. False when the frame header is not among them.
extern bool getJPEGDimensions(const uint8_t* buffer, int& width, int& height, size_t size);
