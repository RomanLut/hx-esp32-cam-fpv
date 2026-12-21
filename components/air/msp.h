#pragma once 

#include <stdint.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#else
#define IRAM_ATTR
#endif

#include "main.h"
#include "msp_displayport.h"
#include "msp_stream_parser.h"

#ifdef UART_MSP_OSD

#define MSP_API_VERSION   1

#define MSP_FC_VERSION    3
#define MSP_FC_VARIANT    2
#define MSP_DISPLAYPORT   182

#define MSP2_COMMON_SET_MSP_RC_LINK_STATS 0x100D
#define MSP_SET_RAW_RC    200

// This bridge forwards channels 1-16 only; MAVLink extension channels 17-18 are ignored
#define MSP_RC_CHANNELS_COUNT  16


//===================================================================================
//===================================================================================
// Talks MSP to the flight controller UART: decodes its DisplayPort OSD into g_osd and
// sends pings, RC channels and link statistics.
class MSP : private IMspMessageSink, private IMspDisplayPortSink
{
public:
	MSP();
  ~MSP();

  void loop(bool mavlink2mspRCEnabled);

  bool sendCommand(uint16_t messageID, void * payload, uint16_t size);

  int64_t lastPing;
  int64_t lastLoop;
  int64_t lastRC;
  int64_t lastRealRC;
  int64_t lastReceivedRC;

  bool gotRCChannels;
  uint16_t rcChannels[MSP_RC_CHANNELS_COUNT];
  void setRCChannels(const uint16_t* data); //MSP_RC_CHANNELS_COUNT values
  void setRadioRssi(int8_t wifiRssiMagnitudeDbm);

private:

  MspStreamParser parser;
  MspStreamParserStats loggedParserStats;

  void decode();
  void onMspMessage(const MspMessage& message) override;
  void clearScreen() override;
  void writeString(uint8_t row, uint8_t col, uint8_t attribute, const uint8_t* text, size_t length) override;
  void drawScreen() override;
  void sendPing();

  int64_t nextRadioRssi;
  volatile bool gotRadioRssi;
  volatile uint8_t radioRssi;
  volatile uint8_t radioRssiMagnitudeDbm;
};

extern MSP g_msp;

#endif // UART_MSP_OSD
