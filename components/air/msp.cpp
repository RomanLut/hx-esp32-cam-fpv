#include "msp.h"

#include <algorithm>

#include "driver/uart.h"
#include "esp_timer.h"
#include "osd.h"

#ifdef UART_MSP_OSD

#define MSP_PING_TIMEOUT_US           125000
#define MSP_RADIO_RSSI_INTERVAL_US   1000000
#define MSP_RC_LINK_TIMEOUT_US       1000000

#define MSP_PROTOCOL_LOG_ERRORS

MSP g_msp;

//===================================================================================
//===================================================================================
// Initializes MSP parsing and periodic transmission state.
MSP::MSP()
{
  this->lastPing = 0;
  this->lastLoop = 0;
  this->lastRC = 0;
  this->lastRealRC = 0;
  this->lastReceivedRC = 0;
  this->gotRCChannels = false;
  this->nextRadioRssi = 0;
  this->gotRadioRssi = false;
  this->radioRssi = 0;
  this->radioRssiMagnitudeDbm = 0;
}

//======================================================
//======================================================
MSP::~MSP()
{
}

//===================================================================================
//===================================================================================
// Reads the buffered flight controller UART bytes into the shared MSP frame parser.
void MSP::decode()
{
  static unsigned char data[UART_RX_BUFFER_SIZE_MSP_OSD];
  size_t rs = 0;
  ESP_ERROR_CHECK( uart_get_buffered_data_len(UART_MSP_OSD, &rs) );
  if ( rs == 0 ) return;

#ifdef MSP_PROTOCOL_LOG_ERRORS
  if ( rs == UART_RX_BUFFER_SIZE_MSP_OSD )
  {
    LOG("MSP Data len=%d\n", rs);  //likely overflow
  }
#endif

  if ( rs > UART_RX_BUFFER_SIZE_MSP_OSD) rs = UART_RX_BUFFER_SIZE_MSP_OSD;
  //Note: if uart_read_bytes() can not read specified number of bytes, it returns error.
  int len = uart_read_bytes(UART_MSP_OSD, data,rs, 0);

  if ( len <=0 ) LOG("ret len=%d\n", rs);  //likely overflow

  //ESP_ERROR_CHECK(len);  sometimes returns error
  if (len <= 0) return;

  this->parser.feed(data, static_cast<size_t>(len), *this);

#ifdef MSP_PROTOCOL_LOG_ERRORS
  const MspStreamParserStats& stats = this->parser.stats();
  if (stats.checksum_errors != this->loggedParserStats.checksum_errors ||
      stats.oversized_frames != this->loggedParserStats.oversized_frames ||
      stats.garbage_bytes != this->loggedParserStats.garbage_bytes)
  {
    LOG("MSP errors: crc=%u oversized=%u garbage=%u\n",
        (unsigned)(stats.checksum_errors - this->loggedParserStats.checksum_errors),
        (unsigned)(stats.oversized_frames - this->loggedParserStats.oversized_frames),
        (unsigned)(stats.garbage_bytes - this->loggedParserStats.garbage_bytes));
  }
  this->loggedParserStats = stats;
#endif
}

//===================================================================================
//===================================================================================
// Builds and queues one complete MSPv2 command, reporting confirmed UART writes only.
bool MSP::sendCommand(uint16_t messageID, void * payload, uint16_t size)
{
  size_t freeSize = 0;
  ESP_ERROR_CHECK( uart_get_tx_buffer_free_size(UART_MSP_OSD, &freeSize) );

  if ( freeSize < (9 + size) ) return false;

  const uint8_t flag = 0;
  uint8_t crc = 0;
  uint8_t header[8] =
  {
    '$',
    'X',
    '<',
    flag,
    static_cast<uint8_t>(messageID),
    static_cast<uint8_t>(messageID >> 8),
    static_cast<uint8_t>(size),
    static_cast<uint8_t>(size >> 8)
  };

  for (size_t i = 3; i < sizeof(header); i++)
  {
    crc = MspStreamParser::crc8DvbS2(crc, header[i]);
  }

  uint8_t * payloadPtr = (uint8_t*)payload;
  for (uint16_t i = 0; i < size; ++i)
  {
    crc = MspStreamParser::crc8DvbS2(crc, payloadPtr[i]);
  }

  if (uart_write_bytes(UART_MSP_OSD, header, sizeof(header)) != sizeof(header)) return false;
  if (size > 0 && uart_write_bytes(UART_MSP_OSD, payload, size) != size) return false;
  if (uart_write_bytes(UART_MSP_OSD, &crc, 1) != 1) return false;

  return true;
}

//===================================================================================
//===================================================================================
// Handles one valid MSP frame from the flight controller; only DisplayPort is used.
void MSP::onMspMessage(const MspMessage& message)
{
  if ( message.code == MSP_DISPLAYPORT )
  {
    decodeMspDisplayPort(message.payload, message.size, *this);
  }
}

//===================================================================================
//===================================================================================
// DisplayPort CLEAR_SCREEN: clears the OSD buffer being built.
void MSP::clearScreen()
{
  g_osd.clear();
}

//===================================================================================
//===================================================================================
// DisplayPort WRITE_STRING: any non-zero attribute selects the extended (upper 256)
// characters, as this firmware always did.
void MSP::writeString(uint8_t row, uint8_t col, uint8_t attribute, const uint8_t* text, size_t length)
{
  g_osd.writeString(row, col, attribute != 0, const_cast<uint8_t*>(text), static_cast<int>(length));
}

//===================================================================================
//===================================================================================
// DisplayPort DRAW_SCREEN: publishes the OSD buffer.
void MSP::drawScreen()
{
  g_osd.commit();
}

//======================================================
//======================================================
void MSP::sendPing()
{
    this->sendCommand(MSP_FC_VARIANT, NULL, 0 );
}

//===================================================================================
//===================================================================================
// Processes MSP traffic and publishes Wi-Fi link statistics only in MAVLink-to-MSP mode.
void MSP::loop(bool mavlink2mspRCEnabled)
{
  int64_t now = esp_timer_get_time(); 
  
  int64_t delta = now - this->lastLoop;
#ifdef MSP_PROTOCOL_LOG_ERRORS
  if ( this->lastLoop && (delta > 30000) )
  {
    LOG("MSP:Loop() delta=%lld\n", delta);
  }
#endif
  this->lastLoop = now;

  this->decode();
  
  delta = now - this->lastRC;
  int64_t delta2 = now - this->lastRealRC;

  //if there is a new mavlink RC packet, send it immediately via MSP (this->gotRCChannels)
  //if there is no mavlink RC packet, repeat MSP command every 90 ms, but stop if the last mavlink RC packet was received more than 300 ms ago
  if ( this->gotRCChannels || (this->lastRealRC && (delta2 < 300000) && (delta > 90000)))
  {
    //int64_t delta2 = now - this->lastRealRC;
    //if ((delta2> 100000) && (delta2 < 500000)) LOG("RC Delta=%d\n", (int)delta2);

    const bool isNewRcCommand = this->gotRCChannels;
    if (this->sendCommand(MSP_SET_RAW_RC, this->rcChannels, MSP_RC_CHANNELS_COUNT * 2))
    {
      if (isNewRcCommand)
      {
        // Keep a new command pending until its first successful UART enqueue.
        this->gotRCChannels = false;
        this->lastRealRC = now;
        recordAirRcCommandSent();
      }

      this->lastPing = now + MSP_PING_TIMEOUT_US;
      this->lastRC = now;
    }
  }

  // Keep MSP link statistics exclusive to MAVLink-to-MSP mode. In native
  // MAVLink mode, RADIO_STATUS carries the same Wi-Fi link information.
  if (mavlink2mspRCEnabled && this->gotRadioRssi && (now >= this->nextRadioRssi))
  {
    const bool rcLinkActive = this->lastReceivedRC &&
      (now - this->lastReceivedRC <= MSP_RC_LINK_TIMEOUT_US);
    const uint8_t linkQuality = rcLinkActive ? this->radioRssi : 0;
    const uint8_t rssiDbmMagnitude = rcLinkActive ? this->radioRssiMagnitudeDbm : 100;
    uint8_t linkStats[7] =
    {
      0,
      1,
      linkQuality,
      rssiDbmMagnitude,
      0,
      linkQuality,
      0
    };

    if (this->sendCommand(MSP2_COMMON_SET_MSP_RC_LINK_STATS, linkStats, sizeof(linkStats)))
    {
      this->nextRadioRssi = now + MSP_RADIO_RSSI_INTERVAL_US;
    }
  }
  else if (!mavlink2mspRCEnabled)
  {
    // Send immediately after MAVLink-to-MSP mode is enabled again.
    this->nextRadioRssi = 0;
  }

  if ( now > this->lastPing )
  {
    this->sendPing();
    this->lastPing = now + MSP_PING_TIMEOUT_US;
  }
}

//===================================================================================
//===================================================================================
// Stores the latest MAVLink RC channel values for immediate MSP forwarding.
void MSP::setRCChannels(const uint16_t* data)
{
  memcpy( this->rcChannels, data, MSP_RC_CHANNELS_COUNT*2);
  this->gotRCChannels = true;
  this->lastReceivedRC = esp_timer_get_time();
}

//===================================================================================
//===================================================================================
// Converts the Wi-Fi RSSI magnitude to both MSP dBm magnitude and 0..100 RSSI.
void MSP::setRadioRssi(int8_t wifiRssiMagnitudeDbm)
{
  const int magnitudeDbm = std::clamp(static_cast<int>(wifiRssiMagnitudeDbm), 0, 127);
  this->radioRssiMagnitudeDbm = static_cast<uint8_t>(magnitudeDbm);
  this->radioRssi = static_cast<uint8_t>(std::clamp(100 - magnitudeDbm, 0, 100));
  this->gotRadioRssi = true;
}

#endif // UART_MSP_OSD
