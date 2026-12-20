#pragma once

#include <cassert>
#include <cstdint>
#include <cstring>

#include "safe_printf.h"

#define UART_RX_BUFFER_SIZE_MSP_OSD      512
#define UART_TX_BUFFER_SIZE_MSP_OSD      256

#define UART_RX_BUFFER_SIZE_MAVLINK      512
// With MAVLink filtering a packet is written only if it fits the free TX room as a whole.
// The longest MAVLink packet is 280 bytes (MAVLink 2 with signature), and the IDF 5.5
// driver reports 28 bytes less than the buffer size when it is empty, so 308 is the
// minimum. 384 lets the longest packet pass with an RC frame (50 bytes) and a
// RADIO_STATUS (21 bytes) still queued.
#define UART_TX_BUFFER_SIZE_MAVLINK      384

#define MAVLINK_BAUDRATE_SETTING         1
#define DEFAULT_MAVLINK_BAUDRATE         115200
// ESP-IDF NVS keys are limited to 15 characters, so the stored key is shorter
// than the web/API field name mavlink_baudrate.
#define NVS_KEY_MAVLINK_BAUDRATE         "mavlink_baud"

uint32_t getValidMavlinkBaudrate(uint32_t baudrate);
uint32_t getMavlinkBaudrateFromSetting(uint8_t setting);
uint8_t getMavlinkBaudrateSetting(uint32_t baudrate);
void recordAirRcCommandSent();

//===============================================================
//For esp32cam

#ifdef BOARD_ESP32CAM

//   Debug log on pin 33 (existing LED)
//   UART0:  Debug output on pin 33
//   UART1:  Mavlink RX=3 TX=1 (USB)
//   UART2:  MSP-OSD RX=13 TX=12
//   STATUS LED: 4 (existing FLASH LED)

//if USBUART_DEBUG_OUTPUT is defined:
//UART0 - Debug output RX=3 TX=1 (USB)
//UART1 - Mavlink disabled
//UART2 - MSP OSD RX=13 TX=12


#define UART_MAVLINK UART_NUM_1
#define UART1_RX_BUFFER_SIZE UART_RX_BUFFER_SIZE_MAVLINK
#define UART1_TX_BUFFER_SIZE UART_TX_BUFFER_SIZE_MAVLINK

#define UART_MSP_OSD UART_NUM_2
#define UART2_RX_BUFFER_SIZE UART_RX_BUFFER_SIZE_MSP_OSD
#define UART2_TX_BUFFER_SIZE UART_TX_BUFFER_SIZE_MSP_OSD


#define CAMERA_MODEL_AI_THINKER

//--- SD CARD  in MMC mode ---
//With MMC mode we have 2x beter speed and free pin for UART2
#define DVR_SUPPORT
#define SD_CARD_MMC
//pins are default unless CONFIG_SDMMC_USE_GPIO_MATRIX=y is specified, CLK_PIN = GPIO_NUM_14, CMD = GPIO_NUM_15, D = GPIO_NUM_2
//-----------------------------

//--- SD Card in SPI mode -----
//Conflicts with UART2 (pin 13)
//Conflicts with BOOT pin (pin 2)
//requires 10k pullups on MOSI, MISO, CS
//2x slower compared to MMC mode
//#define DVR_SUPPORT
//#define SD_CARD_SPI
//#define SD_CS_PIN      GPIO_NUM_13
//#define SD_CLK_PIN     GPIO_NUM_14
//#define SD_DI_PIN      GPIO_NUM_15
//#define SD_DO_PIN      GPIO_NUM_2
//-----------------------------

//debug output
#define INIT_UART_0
#ifdef USBUART_DEBUG_OUTPUT
#define TXD0_PIN    1
#define RXD0_PIN    3
#else
#define TXD0_PIN    33
#define RXD0_PIN    33
#endif

#define UART0_BAUDRATE 115200

//Mavlink
#define INIT_UART_1
#ifdef USBUART_DEBUG_OUTPUT
#define TXD1_PIN    UART_PIN_NO_CHANGE
#define RXD1_PIN    UART_PIN_NO_CHANGE
#else
#define TXD1_PIN    1
#define RXD1_PIN    3
#endif

#define UART1_BAUDRATE MAVLINK_BAUDRATE_SETTING

//MSP OSD
#define INIT_UART_2
#define TXD2_PIN    12   //should be low at boot!!!
#define RXD2_PIN    13 
#define UART2_BAUDRATE 115200


#define STATUS_LED_PIN GPIO_NUM_33
#define STATUS_LED_ON 0
#define STATUS_LED_OFF 1

#define ESP32CAM_FLASH_LED_PIN GPIO_NUM_4  //shared pin for LED and REC button

#endif

//===============================================================
//===============================================================
//for XIAO ESP32S3 Sense
//https://files.seeedstudio.com/wiki/SeeedStudio-XIAO-ESP32S3/res/XIAO_ESP32S3_SCH_v1.1.pdf
//https://files.seeedstudio.com/wiki/SeeedStudio-XIAO-ESP32S3/res/XIAO_ESP32S3_ExpBoard_v1.0_SCH.pdf

#ifdef BOARD_XIAOS3SENSE

//  Debug is on USB UART
//  UART1:  MSP-OSD  RX=D3 TX=D1
//  UART2:  MAVLINK  RX=D6 TX=D7
//  REC BUTTON: GPIO0  (existing flash button)
//  STATUS LED: GPIO1

//define to use DisplayPort OSD on UART1
#define UART_MSP_OSD UART_NUM_1
#define UART1_RX_BUFFER_SIZE UART_RX_BUFFER_SIZE_MSP_OSD
#define UART1_TX_BUFFER_SIZE UART_TX_BUFFER_SIZE_MSP_OSD

//define to use mavlink telemetry on UART2 
#define UART_MAVLINK UART_NUM_2
#define UART2_RX_BUFFER_SIZE UART_RX_BUFFER_SIZE_MAVLINK
#define UART2_TX_BUFFER_SIZE UART_TX_BUFFER_SIZE_MAVLINK

#define CAMERA_MODEL_XIAO_ESP32S3

#define DVR_SUPPORT
#define SD_CARD_MMC
#define SD_CLK_PIN     GPIO_NUM_7
#define SD_CMD_PIN     GPIO_NUM_9
#define SD_D0_PIN      GPIO_NUM_8

//internal led(GPIO21) is connected to SD card SD_CS. SD_CS is used in SPI mode. We use card in SDMMC mode - CS is free.
#define STATUS_LED_PIN GPIO_NUM_21
#define STATUS_LED_ON 0
#define STATUS_LED_OFF 1

//additional LED  connected to GND and GPIO1
#define STATUS_LED2_PIN GPIO_NUM_1
#define STATUS_LED2_ON 1
#define STATUS_LED2_OFF 0

#define REC_BUTTON_PIN  GPIO_NUM_0 //BOOT button or dedicated button

#define INIT_UART_1
#define TXD1_PIN    GPIO_NUM_2 //D1
#define RXD1_PIN    GPIO_NUM_4 //D3
#define UART1_BAUDRATE 115200

#define INIT_UART_2
#define TXD2_PIN    GPIO_NUM_43 //D6
#define RXD2_PIN    GPIO_NUM_44 //D7
#define UART2_BAUDRATE MAVLINK_BAUDRATE_SETTING

#endif
//===============================================================

//===============================================================
//===============================================================

#ifdef BOARD_ESP32C5

#ifdef ESP32C5_EARLY_PROTOTYPE
//---------------------------------------------------------------
// first prototype

//  Debug is on USB UART when USBUART_DEBUG_OUTPUT is enabled
//  UART0:  MSP-OSD  RX=12 TX=11
//  UART1:  MAVLINK  RX=27 (no TX), disabled while USB UART debug output is enabled
//  REC BUTTON: GPIO_NUM_28 (existing boot button) + LED

//if USBUART_DEBUG_OUTPUT is defined:
//USB uart is use for debugging, MAVLINK pins are disabled

#define CAMERA_MODEL_ESP32C5

#define DVR_SUPPORT
#define SD_CARD_SPI
#define SD_CS_PIN      GPIO_NUM_4
#define SD_CLK_PIN     GPIO_NUM_5
#define SD_DI_PIN      GPIO_NUM_23
#define SD_DO_PIN      GPIO_NUM_24

//MSP OSD
#define UART_MSP_OSD UART_NUM_0
#define INIT_UART_0
#define TXD0_PIN    GPIO_NUM_11
#define RXD0_PIN    GPIO_NUM_12
#define UART0_RX_BUFFER_SIZE UART_RX_BUFFER_SIZE_MSP_OSD
#define UART0_TX_BUFFER_SIZE UART_TX_BUFFER_SIZE_MSP_OSD
#define UART0_BAUDRATE 115200

// USB debug uses the native USB Serial/JTAG peripheral. UART1 and all MAVLink
// forwarding must remain disabled so the UART driver cannot claim the USB pins.
//Mavlink
#ifndef USBUART_DEBUG_OUTPUT
//define to use mavlink telemetry on UART1
#define UART_MAVLINK UART_NUM_1
#define INIT_UART_1
#define TXD1_PIN    UART_PIN_NO_CHANGE   //23
#define RXD1_PIN    GPIO_NUM_27
#define UART1_RX_BUFFER_SIZE UART_RX_BUFFER_SIZE_MAVLINK
#define UART1_TX_BUFFER_SIZE UART_TX_BUFFER_SIZE_MAVLINK
#define UART1_BAUDRATE MAVLINK_BAUDRATE_SETTING
#endif

#define REC_BUTTON_PIN  GPIO_NUM_28 //Boot button

#define HAS_REC_BUTTON_LED   //LED is connected to REC button, 1k to 3.3V

#else 

//-------------------------------------------------------------------
// c5 air

//UART0:  MSP-OSD  RX=24 TX=25
//UART1:  MAVLINK  RX=13 TX=14 (USB pins) when USBUART_DEBUG_OUTPUT is not defined

//if USBUART_DEBUG_OUTPUT is defined:
//USB UART: debug logging
//UART1 (mavlink) is disabled


#define CAMERA_MODEL_ESP32C5

#define DVR_SUPPORT
#define SD_CARD_SPI
#define SD_CS_PIN      GPIO_NUM_23
#define SD_CLK_PIN     GPIO_NUM_25
#define SD_DI_PIN      GPIO_NUM_24
#define SD_DO_PIN      GPIO_NUM_26

//MSP OSD
#define UART_MSP_OSD UART_NUM_0
#define INIT_UART_0
#define TXD0_PIN    GPIO_NUM_11
#define RXD0_PIN    GPIO_NUM_12
#define UART0_RX_BUFFER_SIZE UART_RX_BUFFER_SIZE_MSP_OSD
#define UART0_TX_BUFFER_SIZE UART_TX_BUFFER_SIZE_MSP_OSD
#define UART0_BAUDRATE 115200

#ifdef USBUART_DEBUG_OUTPUT
//keep D+ D- pins assigned to usbuart
#else
//define to use mavlink telemetry on UART1
//allocate D+ D- pins to UART1
#define UART_MAVLINK UART_NUM_1
#define INIT_UART_1
#define TXD1_PIN    14
#define RXD1_PIN    13
#define UART1_RX_BUFFER_SIZE UART_RX_BUFFER_SIZE_MAVLINK
#define UART1_TX_BUFFER_SIZE UART_TX_BUFFER_SIZE_MAVLINK
#define UART1_BAUDRATE MAVLINK_BAUDRATE_SETTING

#endif


#define REC_BUTTON_PIN  GPIO_NUM_28 //Boot button

#define HAS_REC_BUTTON_LED   //LED is connected to REC button, 220Ohm to 3.3V

#endif

#endif
//===============================================================


//uncomment to write raw MJPEG stream instead of avi
//#define WRITE_RAW_MJPEG_STREAM

//#define TEST_AVI_FRAMES

//===============================================================

#define MAX_SD_WRITE_SPEED_ESP32   (800*1024) //esp32 can hadle 1.9mb writes, but in this project it's 0.8mb max due to overal system load (otherwise we miss camera data callback)
#define MAX_SD_WRITE_SPEED_ESP32S3 (1800*1024) //can  write 1900 but we set to 1800 due to overal system load
#define MAX_SD_WRITE_SPEED_ESP32C5 (275*1024*4) //slow SD SPI mode... Max is 475 but fluctuates a lot. x4 as we write 1/4 frames on c5 currently

#if defined(CAMERA_MODEL_WROVER_KIT)
#define PWDN_GPIO_NUM    -1
#define RESET_GPIO_NUM   -1
#define XCLK_GPIO_NUM    21
#define SIOD_GPIO_NUM    26
#define SIOC_GPIO_NUM    27

#define Y9_GPIO_NUM      35
#define Y8_GPIO_NUM      34
#define Y7_GPIO_NUM      39
#define Y6_GPIO_NUM      36
#define Y5_GPIO_NUM      19
#define Y4_GPIO_NUM      18
#define Y3_GPIO_NUM       5
#define Y2_GPIO_NUM       4
#define VSYNC_GPIO_NUM   25
#define HREF_GPIO_NUM    23
#define PCLK_GPIO_NUM    22

#elif defined(CAMERA_MODEL_ESP_EYE)
#define PWDN_GPIO_NUM    -1
#define RESET_GPIO_NUM   -1
#define XCLK_GPIO_NUM    4
#define SIOD_GPIO_NUM    18
#define SIOC_GPIO_NUM    23

#define Y9_GPIO_NUM      36
#define Y8_GPIO_NUM      37
#define Y7_GPIO_NUM      38
#define Y6_GPIO_NUM      39
#define Y5_GPIO_NUM      35
#define Y4_GPIO_NUM      14
#define Y3_GPIO_NUM      13
#define Y2_GPIO_NUM      34
#define VSYNC_GPIO_NUM   5
#define HREF_GPIO_NUM    27
#define PCLK_GPIO_NUM    25

#elif defined(CAMERA_MODEL_M5STACK_PSRAM)
#define PWDN_GPIO_NUM     -1
#define RESET_GPIO_NUM    15
#define XCLK_GPIO_NUM     27
#define SIOD_GPIO_NUM     25
#define SIOC_GPIO_NUM     23

#define Y9_GPIO_NUM       19
#define Y8_GPIO_NUM       36
#define Y7_GPIO_NUM       18
#define Y6_GPIO_NUM       39
#define Y5_GPIO_NUM        5
#define Y4_GPIO_NUM       34
#define Y3_GPIO_NUM       35
#define Y2_GPIO_NUM       32
#define VSYNC_GPIO_NUM    22
#define HREF_GPIO_NUM     26
#define PCLK_GPIO_NUM     21

#elif defined(CAMERA_MODEL_AI_THINKER)
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27

#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

#elif defined(CAMERA_MODEL_M5STACK)
#define PWDN_GPIO_NUM     -1
#define RESET_GPIO_NUM    15
#define XCLK_GPIO_NUM     27
#define SIOD_GPIO_NUM     25
#define SIOC_GPIO_NUM     23

#define Y9_GPIO_NUM       19
#define Y8_GPIO_NUM       36
#define Y7_GPIO_NUM       18
#define Y6_GPIO_NUM       39
#define Y5_GPIO_NUM        5
#define Y4_GPIO_NUM       34
#define Y3_GPIO_NUM       35
#define Y2_GPIO_NUM       17
#define VSYNC_GPIO_NUM    22
#define HREF_GPIO_NUM     26
#define PCLK_GPIO_NUM     21

#elif defined(CAMERA_MODEL_XIAO_ESP32S3)
#define PWDN_GPIO_NUM     -1
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM     10
#define SIOD_GPIO_NUM     40
#define SIOC_GPIO_NUM     39

#define Y9_GPIO_NUM       48
#define Y8_GPIO_NUM       11
#define Y7_GPIO_NUM       12
#define Y6_GPIO_NUM       14
#define Y5_GPIO_NUM       16
#define Y4_GPIO_NUM       18
#define Y3_GPIO_NUM       17
#define Y2_GPIO_NUM       15
#define VSYNC_GPIO_NUM    38
#define HREF_GPIO_NUM     47
#define PCLK_GPIO_NUM     13

#elif defined(CAMERA_MODEL_ESP32C5)
#define PWDN_GPIO_NUM     -1
#define RESET_GPIO_NUM    -1

#ifdef ESP32C5_EARLY_PROTOTYPE

#define XCLK_GPIO_NUM     -1
#define SIOD_GPIO_NUM     26  //SDA
#define SIOC_GPIO_NUM     25  //SLC

#define Y9_GPIO_NUM       3   //D7
#define Y8_GPIO_NUM       0   //D6
#define Y7_GPIO_NUM       1   //D5
#define Y6_GPIO_NUM       6   //D4
#define Y5_GPIO_NUM       7   //D3
#define Y4_GPIO_NUM       8   //D2
#define Y3_GPIO_NUM       9   //D1
#define Y2_GPIO_NUM       10  //D0
#define VSYNC_GPIO_NUM    -1
#define HREF_GPIO_NUM     -1
#define PCLK_GPIO_NUM     2

//TXD0_PIN     GPIO_NUM_11
//RXD0_PIN     GPIO_NUM_12
//SD_DO        GPIO_NUM_24 
//SD_DI/CMD    GPIO_NUM_23 
//RAM CS       GPIO_NUM_15
//RGBLED       GPIO_NUM_27 TXD1
//SD_CS/D3     GPIO_NUM_4  LRXD0_PIN
//SD_CLK       GPIO_NUM_5  LTXD0_PIN
//boot button  GPIO_NUM_28 
//USB D+       GPIO_NUM_14
//USB D-       GPIO_NUM_13

#else

#define XCLK_GPIO_NUM     27
#define SIOD_GPIO_NUM     5  //SDA
#define SIOC_GPIO_NUM     4  //SLC

#define Y9_GPIO_NUM       2   //D7
#define Y8_GPIO_NUM       3   //D6
#define Y7_GPIO_NUM       0   //D5
#define Y6_GPIO_NUM       6   //D4
#define Y5_GPIO_NUM       8   //D3
#define Y4_GPIO_NUM       10   //D2
#define Y3_GPIO_NUM       9   //D1
#define Y2_GPIO_NUM       7  //D0
#define VSYNC_GPIO_NUM    -1
#define HREF_GPIO_NUM     -1
#define PCLK_GPIO_NUM     1

#endif

#else
#error "Camera model not selected"
#endif

extern bool isHQDVRMode();

extern bool SDError;
extern uint16_t SDTotalSpaceGB16;
extern uint16_t SDFreeSpaceGB16;
extern bool s_sd_initialized;
extern uint32_t s_mavlink_baudrate;

extern int s_uart_verbose;
#define LOG(...) do { if (s_uart_verbose > 0) SAFE_PRINTF(__VA_ARGS__); } while (false) 

void updateSDInfo();

bool isUSBDiskMounted();
