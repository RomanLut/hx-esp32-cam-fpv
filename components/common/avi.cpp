#include "avi.h"

#include <cstring>
#include <cstdlib>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_heap_caps.h"
#endif

/* AVI file format:
header:
 310 bytes
per jpeg:
 4 byte 00dc marker
 4 byte jpeg size
 jpeg frame content
0-3 bytes filler to align on DWORD boundary
per PCM (audio file)
 4 byte 01wb marker
 4 byte pcm size
 pcm content
 0-3 bytes filler to align on DWORD boundary
footer:
 4 byte idx1 marker
 4 byte index size
 per jpeg:
  4 byte 00dc marker
  4 byte flags, 0x10: a key frame
  4 byte jpeg location, counted from the 'movi' identifier: 4 for the first one
  4 byte jpeg size
 per pcm:
  4 byte 01wb marker
  4 byte 0000
  4 byte pcm location
  4 byte pcm size
*/

#include "avi.h"

// avi header data
const uint8_t dcBuf[4] = {0x30, 0x30, 0x64, 0x63};   // 00dc
//const uint8_t wbBuf[4] = {0x30, 0x31, 0x77, 0x62};   // 01wb
static const uint8_t idx1Buf[4] = {0x69, 0x64, 0x78, 0x31}; // idx1
static const uint8_t zeroBuf[4] = {0x00, 0x00, 0x00, 0x00}; // 0000
static const uint8_t keyFrameBuf[4] = {0x10, 0x00, 0x00, 0x00}; // AVIIF_KEYFRAME: every JPEG can be decoded alone
static uint8_t* idxBuf = nullptr;  //'idx1', len, then 16 bytes per frame (IDX_ENTRY)

uint8_t aviHeader[AVI_HEADER_LEN] = { // AVI header template
  0x52, 0x49, 0x46, 0x46, 0xD8, 0x01, 0x0E, 0x00, 0x41, 0x56, 0x49, 0x20, 0x4C, 0x49, 0x53, 0x54,  //00
  0xD0, 0x00, 0x00, 0x00, 0x68, 0x64, 0x72, 0x6C, 0x61, 0x76, 0x69, 0x68, 0x38, 0x00, 0x00, 0x00,  //10
  0xA0, 0x86, 0x01, 0x00, 0x80, 0x66, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,  //20
  0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  //30
  0x80, 0x02, 0x00, 0x00, 0xe0, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  //40
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4C, 0x49, 0x53, 0x54, 0x84, 0x00, 0x00, 0x00,  //50
  0x73, 0x74, 0x72, 0x6C, 0x73, 0x74, 0x72, 0x68, 0x30, 0x00, 0x00, 0x00, 0x76, 0x69, 0x64, 0x73,  //60
  0x4D, 0x4A, 0x50, 0x47, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  //70
  0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00,  //80 
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x73, 0x74, 0x72, 0x66,  //90 
  0x28, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x80, 0x02, 0x00, 0x00, 0xe0, 0x01, 0x00, 0x00,  //a0
  0x01, 0x00, 0x18, 0x00, 0x4D, 0x4A, 0x50, 0x47, 0x00, 0x84, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,  //b0
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x49, 0x4E, 0x46, 0x4F,  //c0
  0x10, 0x00, 0x00, 0x00,  'h',  'x',  '-',  'e',  's',  'p',  '3',  '2',  '-',  'c',  'a',  'm',  //d0
   '-',  'f',  'p',  'v', 0x4C, 0x49, 0x53, 0x54, 0x00, 0x01, 0x0E, 0x00, 0x6D, 0x6F, 0x76, 0x69,  //e0
};
//the last 4 bytes in data above is 'movi'
//then should be: list size
//then should be: list type

//===================================================================================
//===================================================================================
// Reads a little-endian 16-bit value from an AVI byte buffer.
uint16_t readAviLe16(const uint8_t* data)
{
  return static_cast<uint16_t>(data[0]) |
         (static_cast<uint16_t>(data[1]) << 8);
}

//===================================================================================
//===================================================================================
// Reads a little-endian 32-bit value from an AVI byte buffer.
uint32_t readAviLe32(const uint8_t* data)
{
  return static_cast<uint32_t>(data[0]) |
         (static_cast<uint32_t>(data[1]) << 8) |
         (static_cast<uint32_t>(data[2]) << 16) |
         (static_cast<uint32_t>(data[3]) << 24);
}

struct frameSizeStruct 
{
  uint8_t frameWidth[2];
  uint8_t frameHeight[2];
  uint8_t frameHeight16x9[2];
};

#define IDX_ENTRY 16 // bytes per index entry
#define IDX_FIRST_OFFSET 4 // the first chunk comes right after the 4 bytes of 'movi'
#define AVIF_HASINDEX 0x10
#define AVI_FLAGS_OFFSET 0x2C

static size_t idxPtr;
static size_t idxOffset = IDX_FIRST_OFFSET;
size_t moviSize;
static size_t indexLen;


//=============================================================================================
//=============================================================================================
// Allocates the index once and keeps it: a ground station on Android starts several times in one process, and a second
// buffer would lose the first one, with the index of a file that is being written. False without memory for it.
bool prepAviBuffers()
{
  if ( idxBuf )
  {
    return true;
  }
#ifdef ESP_PLATFORM
  idxBuf = (uint8_t*)heap_caps_malloc((DVR_MAX_FRAMES+1)*IDX_ENTRY, MALLOC_CAP_SPIRAM);
  if ( !idxBuf )
  {
    ESP_LOGE("AVI","Unable to allocate AVI buffer");
  }
#else
  idxBuf = (uint8_t*)malloc((DVR_MAX_FRAMES+1)*IDX_ENTRY);
#endif
  return idxBuf != nullptr;
}

//=============================================================================================
//=============================================================================================
// Starts the index of a new file. Nothing of the file before may stay, also when that one ended with an error.
void prepAviIndex()
{
  if ( !idxBuf )
  {
    return;
  }
  memcpy(idxBuf, idx1Buf, 4); // index header
  idxPtr = CHUNK_HDR;  // leave 4 bytes for index size
  idxOffset = IDX_FIRST_OFFSET;
  moviSize = indexLen = 0;
}

//=============================================================================================
//=============================================================================================
// Fills in the header of a finished file. There are rate / scale frames per second: 30 / 1, or 30 / 4 when only every
// fourth picture of 30 is recorded.
void buildAviHdr(uint32_t rate, uint32_t scale, int frameWidth, int frameHeight, uint16_t frameCnt )
{
  if ( rate == 0 )
  {
    rate = 1;
  }
  if ( scale == 0 )
  {
    scale = 1;
  }
  // update AVI header template with file specific details
  size_t aviSize = moviSize + AVI_HEADER_LEN + (CHUNK_HDR+IDX_ENTRY) * frameCnt + 8 - 8; // AVI content size excluding riff header (+8 idx header -8 riff header)
  // update aviHeader with relevant stats

/*
  ESP_LOGE("AVI","moviSize %d\n", moviSize);
  ESP_LOGE("AVI","Filesize %d\n", aviSize);
  ESP_LOGE("AVI","Framecount %d\n", frameCnt);
*/
  memcpy(aviHeader+4, &aviSize, 4);
  uint32_t usecs = (uint32_t)((1000000ULL * scale + rate / 2) / rate); // usecs_per_frame
  memcpy(aviHeader+0x20, &usecs, 4);
  // The bytes per second are not known before the end. A player takes 0 for unknown.
  const uint64_t duration = (uint64_t)usecs * frameCnt;
  uint32_t bytesPerSecond = duration == 0 ? 0 : (uint32_t)((uint64_t)moviSize * 1000000ULL / duration);
  memcpy(aviHeader+0x24, &bytesPerSecond, 4);
  uint32_t flags = AVIF_HASINDEX;
  memcpy(aviHeader+AVI_FLAGS_OFFSET, &flags, 4);
  memcpy(aviHeader+0x30, &frameCnt, 2);
  memcpy(aviHeader+0x8C, &frameCnt, 2);
  memcpy(aviHeader+0x80, &scale, 4);
  memcpy(aviHeader+0x84, &rate, 4);

  uint32_t dataSize = moviSize + frameCnt*CHUNK_HDR + 4; 
  memcpy(aviHeader+0xe8, &dataSize, 4);

  // apply video framesize to avi header
  memcpy(aviHeader+0x40, &frameWidth, 2);
  memcpy(aviHeader+0xA8, &frameWidth, 2);
  memcpy(aviHeader+0x44, &frameHeight, 2);
  memcpy(aviHeader+0xAC, &frameHeight, 2);
  // Of a decoded picture.
  uint32_t imageSize = (uint32_t)frameWidth * (uint32_t)frameHeight * 3U;
  memcpy(aviHeader+0xB8, &imageSize, 4);
}

//===================================================================================
//===================================================================================
// Header of a file still being written: the real size and frame rate, no frame count and
// zero list sizes, which readers take as "up to the end of the file". Without it a file
// cut off by a crash would keep the numbers of the previous recording. Only before the
// first frame is added: it starts the index over, as prepAviIndex() does.
void buildUnfinishedAviHdr(uint32_t rate, uint32_t scale, int frameWidth, int frameHeight)
{
  prepAviIndex();
  buildAviHdr(rate, scale, frameWidth, frameHeight, 0);
  memcpy(aviHeader+4, zeroBuf, 4);
  memcpy(aviHeader+0xe8, zeroBuf, 4);
  // The index comes with the end of the file.
  memcpy(aviHeader+AVI_FLAGS_OFFSET, zeroBuf, 4);
}

//=============================================================================================
//=============================================================================================
//dataSize is JPEG size with padding to 4
void buildAviIdx(size_t dataSize) 
{
  // build AVI video index into buffer - 16 bytes per frame
  // called from saveFrame() for each frame
  moviSize += dataSize;
  memcpy(idxBuf+idxPtr, dcBuf, 4);
  memcpy(idxBuf+idxPtr+4, keyFrameBuf, 4);
  memcpy(idxBuf+idxPtr+8, &idxOffset, 4); 
  memcpy(idxBuf+idxPtr+12, &dataSize, 4); 
  idxOffset += dataSize + CHUNK_HDR;
  idxPtr += IDX_ENTRY; 
}

//=============================================================================================
//=============================================================================================
// Leaves out the last frames until the others fit into fileSize bytes, with "withIndex" together with their index, for a
// file that cannot grow any more. Returns how many frames are left, and with fileEnd where the index goes.
uint16_t fitAviFrames(uint16_t frameCnt, size_t fileSize, bool withIndex, size_t& fileEnd)
{
  // Behind the last frame again, also when a part of the index was already written.
  idxPtr = CHUNK_HDR + (size_t)frameCnt * IDX_ENTRY;
  while ( true )
  {
    fileEnd = AVI_HEADER_LEN + moviSize + (size_t)frameCnt * CHUNK_HDR;
    const size_t indexSize = withIndex ? CHUNK_HDR + (size_t)frameCnt * IDX_ENTRY : 0;
    if ( frameCnt == 0 || fileEnd + indexSize <= fileSize )
    {
      return frameCnt;
    }
    uint32_t dataSize;
    idxPtr -= IDX_ENTRY;
    memcpy(&dataSize, idxBuf+idxPtr+12, 4);
    moviSize -= dataSize;
    idxOffset -= dataSize + CHUNK_HDR;
    frameCnt--;
  }
}

//=============================================================================================
//=============================================================================================
size_t writeAviIndex(uint8_t* clientBuf, size_t buffSize) 
{
  // write completed index to avi file
  // called repeatedly from closeAvi() until return 0
  if (idxPtr < indexLen) 
  {
    if ((indexLen-idxPtr) > buffSize) 
    {
      memcpy(clientBuf, idxBuf+idxPtr, buffSize);
      idxPtr += buffSize;
      return buffSize;
    } 
    else 
    {
      // final part of index
      size_t finalPart = indexLen-idxPtr;
      memcpy(clientBuf, idxBuf+idxPtr, finalPart);
      idxPtr = indexLen;
      return finalPart;
    }
  }
  return 0;
}
  
//=============================================================================================
//=============================================================================================
void finalizeAviIndex(uint16_t frameCnt) 
{
  // update index with size
  uint32_t sizeOfIndex = frameCnt*IDX_ENTRY;
  memcpy(idxBuf+4, &sizeOfIndex, 4); // size of index 
  indexLen = sizeOfIndex + CHUNK_HDR;
  idxPtr = 0; // prepare for writeAviIndex()
}


