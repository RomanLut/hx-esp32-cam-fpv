//#include <Arduino.h>
#include <algorithm>
#include <atomic>

#include "esp_camera.h"
//#include "EEPROM.h"
#include <hal/i2c_types.h>
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_wifi.h"
//#include <driver/adc.h>
//#include "esp_adc_cal.h"
#include "esp_wifi_types.h"
#include "driver/sdmmc_host.h"
#include "driver/sdmmc_defs.h"
#include "sdmmc_cmd.h"
#include "esp_vfs_fat.h"
//#include "esp_wifi_internal.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "esp_private/wifi.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_mac.h"
//#include "bt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/uart.h"
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include "esp_random.h"

#include "fec_codec.h"
#include "packets.h"
#include "safe_printf.h"
#include "structures.h"
#include "crc.h"
#include "driver/gpio.h"
#include "main.h"
#include "queue.h"
#include "circular_buffer.h"

#ifdef USB_DISK_SUPPORT
#define CFG_TUSB_MCU OPT_MCU_ESP32S3
#include "tinyusb.h"
#include "tusb_msc_storage.h"
#endif

#include "ll_cam.h" // cam_obj_t defination, used in camera_data_available

#include "wifi.h"
#include "nvs_args.h"

#include "osd.h"
#include "msp.h"
#include "avi.h"
#include "avi_segment_writer.h"
#include "sd_frame_queue.h"
#include "sd_sessions.h"

#include "vcd_profiler.h"

#include "jpeg_parser.h"
#include "util.h"
#include "esp_heap_summary.h"

#include "hx_mavlink_parser.h"
#include "hx_mavlink_rc_encoder.h"

#include "temperature_sensor.h"

#include "mock_camera.h"

#ifdef SUPPRESS_LOGGING
#define printf(...) do {} while (false)
#define printHeapInfoTable(...) do {} while (false)
#define sdmmc_card_print_info(...) do {} while (false)
#endif

static int s_stats_last_tp = -10000;
static int s_last_osd_packet_tp = -10000;
static int s_last_config_packet_tp = -10000;


/////////////////////////////////////////////////////////////////////////

static size_t s_video_frame_data_size = 0;
static uint32_t s_video_frame_index = 0;
static uint8_t s_video_part_index = 0;
static bool s_video_frame_started = false;
static size_t s_video_full_frame_size = 0;
static uint8_t s_osdUpdateCounter = 0;
static bool s_lastByte_ff = false;

static int s_actual_capture_fps = 0;
static int s_actual_capture_fps_expected = 0;

static int s_quality = 20;
static float s_quality_framesize_K1 = 0; //startup from minimum quality to decrease pressure
static float s_quality_framesize_K2 = 1;
static float s_quality_framesize_K3 = 1;
static int s_max_frame_size = 0;
static int s_sharpness = 20;

static int64_t s_video_last_sent_tp = esp_timer_get_time();
static int64_t s_video_target_frame_dt = 0;
static uint8_t s_max_wlan_outgoing_queue_usage = 0;
static uint8_t s_min_wlan_outgoing_queue_usage_seen = 0;

static int64_t s_last_seen_config_packet = esp_timer_get_time();;

static int64_t s_restart_time = 0;
static int64_t s_wifi_ovf_time = 0;

extern WIFI_Rate s_wlan_rate;

bool SDError = false;
uint16_t SDTotalSpaceGB16 = 0;
uint16_t SDFreeSpaceGB16 = 0;
uint32_t s_mavlink_baudrate = DEFAULT_MAVLINK_BAUDRATE;
static uint8_t cam_ovf_count = 0;
static float s_camera_temperature = 0;

//=============================================================================================
//=============================================================================================
// Returns a supported MAVLink UART baudrate, falling back to the default for invalid input.
uint32_t getValidMavlinkBaudrate(uint32_t baudrate)
{
    switch (baudrate)
    {
        case 4800:
        case 9600:
        case 19200:
        case 38400:
        case 57600:
        case 115200:
            return baudrate;
        default:
            return DEFAULT_MAVLINK_BAUDRATE;
    }
}

//===================================================================================
//===================================================================================
// Converts the compact camera configuration value to a UART baudrate.
uint32_t getMavlinkBaudrateFromSetting(uint8_t setting)
{
    static constexpr uint32_t baudrates[] = {115200, 57600, 38400, 19200, 9600, 4800};
    return setting < sizeof(baudrates) / sizeof(baudrates[0]) ?
        baudrates[setting] : DEFAULT_MAVLINK_BAUDRATE;
}

//===================================================================================
//===================================================================================
// Converts a UART baudrate to its compact camera configuration value.
uint8_t getMavlinkBaudrateSetting(uint32_t baudrate)
{
    switch (getValidMavlinkBaudrate(baudrate))
    {
        case 57600: return 1;
        case 38400: return 2;
        case 19200: return 3;
        case 9600: return 4;
        case 4800: return 5;
        default: return 0;
    }
}

int32_t s_dbg;
uint16_t s_framesCounter = 0;

static bool s_initialized = false;
static uint16_t s_camera_sensor_pid = OV2640_PID;

static uint32_t s_last_sent_rc_command_tp = 0;

//===================================================================================
//===================================================================================
// Records the interval between RC commands successfully queued for the flight controller.
IRAM_ATTR void recordAirRcCommandSent()
{
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    if (s_last_sent_rc_command_tp != 0)
    {
        const int period = static_cast<int>(now - s_last_sent_rc_command_tp);
        s_stats.RCPeriodMaxMS = std::max(s_stats.RCPeriodMaxMS, period);
    }
    s_last_sent_rc_command_tp = now;
}

#ifdef DVR_SUPPORT
#if defined(BOARD_ESP32C5)
//the card is too slow for all pictures: only every 4th one is recorded
static constexpr uint32_t SD_RECORD_FRAME_STEP = 4;
static uint8_t s_sd_record_frame_selector = 0;
#endif
static bool s_sd_record_current_frame = false;
#endif

static uint16_t s_air_device_id;
static uint16_t s_connected_gs_device_id = 0;

#ifdef UART_MAVLINK

static uint8_t s_mavlink_out_buffer[MAX_TELEMETRY_PAYLOAD_SIZE];
static int s_mavlinkOutBufferCount = 0;

static constexpr uint32_t MAVLINK_RADIO_STATUS_INTERVAL_MS = 1000;
static constexpr uint32_t MAVLINK_RADIO_STATUS_IDLE_MS = 3000;
static constexpr uint32_t MAVLINK_RC_LINK_TIMEOUT_MS = 1000;
static uint32_t s_mavlink_radio_status_next_send_ms = 0;
static uint32_t s_mavlink_last_input_ms = 0;
static uint32_t s_mavlink_last_rc_received_ms = 0;
static bool s_mavlink_rc_received = false;
static uint8_t s_mavlink_radio_status_sequence = 0;
static uint8_t s_mavlink_radio_status_link_quality = 0;
static uint8_t s_mavlink_radio_status_rssi_dbm_magnitude = 0;

// Ground-to-air telemetry is forwarded to the UART in one of two ways (see
// handle_ground2air_data_packet()); this is the way used for the last radio packet, kept
// to start the parser clean when the settings change it.
static bool s_mavlink_filtering = false;
#endif
/////////////////////////////////////////////////////////////////////////

#ifdef SUPPRESS_LOGGING
int s_uart_verbose = 0;
#else
int s_uart_verbose = 1;
#endif

/////////////////////////////////////////////////////////////////////////

sdmmc_card_t* card = nullptr;

//Odd while a recording runs: every start and every stop counts one up. So each recording has a number of its own, and a
//quick stop and start is not taken for the same recording.
static std::atomic<uint32_t> s_air_recording{0};

static bool s_camera_stopped = false;
static bool s_camera_stopped_requested = false;
static volatile bool s_force_camera_settings_requested = false;

//For s_ground2air_config_packet as a whole: the wifi task replaces it while the camera task applies it.
static portMUX_TYPE s_config_mux = portMUX_INITIALIZER_UNLOCKED;

#ifdef DVR_SUPPORT
//card, buffers and tasks of the recorder are there; set once at startup, after which "done" is set too
static std::atomic<bool> s_sd_ready{false};
static std::atomic<bool> s_sd_init_done{false};
//Counts the changes of the camera settings that need a new file. Changed by the camera task between two pictures.
static std::atomic<uint32_t> s_sd_format_id{0};
//The camera task records no pictures before this time: the first ones after a change can still have the old format.
static int64_t s_sd_record_from = 0;
//The camera task has begun a picture for the card and not ended it.
static std::atomic<bool> s_sd_picture_open{false};
#endif

//=============================================================================================
//=============================================================================================
static bool is_air_recording()
{
    return (s_air_recording & 1U) != 0;
}

//=============================================================================================
//=============================================================================================
//Starts or stops the recording on the card.
static void toggle_air_recording()
{
#ifdef DVR_SUPPORT
    if (!is_air_recording() && s_sd_init_done && !s_sd_ready)
    {
        LOG("Can not record: no sd card or no memory\n");
        SDError = true;
        return;
    }
#endif
    s_air_recording++;
}

HXMavlinkParser mavlinkParserIn(true);

//===================================================================================
//===================================================================================
// Returns whether runtime camera detection identified an exact OV5640 sensor.
static bool camera_is_ov5640()
{
    return s_camera_sensor_pid == OV5640_PID;
}

//===================================================================================
//===================================================================================
// Returns whether runtime camera detection identified an OV3660 sensor.
static bool camera_is_ov3660()
{
    return s_camera_sensor_pid == OV3660_PID;
}

//===================================================================================
//===================================================================================
// Returns whether the detected sensor uses the OV5640-family timing and control path.
static bool camera_uses_ov5640_mode_table()
{
    return (s_camera_sensor_pid == OV5640_PID) || (s_camera_sensor_pid == OV3660_PID);
}

//=============================================================================================
//=============================================================================================
void initialize_status_led()
{
#ifdef STATUS_LED_PIN
{
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << STATUS_LED_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE };
    gpio_config(&io_conf);
    gpio_set_level(STATUS_LED_PIN, STATUS_LED_OFF);
}
#endif

#ifdef STATUS_LED2_PIN
{
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << STATUS_LED2_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE };
    gpio_config(&io_conf);
    gpio_set_level(STATUS_LED2_PIN, STATUS_LED2_OFF);
}
#endif
}

#ifdef ESP32CAM_FLASH_LED_PIN
static bool s_last_flash_led_state = true;

//=============================================================================================
//=============================================================================================
void enable_esp32cam_flash_led_pin( bool enabled )
{
    gpio_set_level(ESP32CAM_FLASH_LED_PIN, enabled ? 0: 1 );
    s_last_flash_led_state = enabled;
}

//=============================================================================================
//=============================================================================================
void initialize_esp32cam_flash_led_pin( bool enabled )
{
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << ESP32CAM_FLASH_LED_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE };
    gpio_config(&io_conf);

    gpio_set_level(ESP32CAM_FLASH_LED_PIN, enabled ? 0: 1 );
    s_last_flash_led_state = enabled;
}

//=============================================================================================
//=============================================================================================
bool read_esp32cam_flash_led_pin()
{
    gpio_set_direction((gpio_num_t)ESP32CAM_FLASH_LED_PIN, GPIO_MODE_INPUT );
    gpio_set_pull_mode((gpio_num_t)ESP32CAM_FLASH_LED_PIN, GPIO_PULLDOWN_ONLY); 
    gpio_set_level((gpio_num_t)ESP32CAM_FLASH_LED_PIN,0);

    bool state = gpio_get_level((gpio_num_t)ESP32CAM_FLASH_LED_PIN) == 1;

    gpio_set_level((gpio_num_t)ESP32CAM_FLASH_LED_PIN, s_last_flash_led_state ? 0 : 1);
    gpio_set_pull_mode((gpio_num_t)ESP32CAM_FLASH_LED_PIN, GPIO_FLOATING); 
    gpio_set_direction((gpio_num_t)ESP32CAM_FLASH_LED_PIN, GPIO_MODE_OUTPUT );
    
    return state;
}
#endif

#ifdef REC_BUTTON_PIN
//=============================================================================================
//=============================================================================================
void initialize_rec_button()
{
    printf("Init REC button...\n");

    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << REC_BUTTON_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE };
    gpio_config(&io_conf);
}

static bool s_rec_button_led_state = true;

//=============================================================================================
//=============================================================================================
bool read_rec_button_pin()
{
    gpio_set_pull_mode((gpio_num_t)REC_BUTTON_PIN, GPIO_PULLUP_ONLY); 
    esp_rom_delay_us(20); //charge pin

    bool state = gpio_get_level((gpio_num_t)REC_BUTTON_PIN) == 0;

    gpio_set_pull_mode((gpio_num_t)REC_BUTTON_PIN, s_rec_button_led_state ? GPIO_PULLDOWN_ONLY : GPIO_PULLUP_ONLY); 

    return state;
}

#ifdef HAS_REC_BUTTON_LED
//=============================================================================================
//=============================================================================================
void enable_rec_button_led( bool enabled )
{
    s_rec_button_led_state = enabled;
    gpio_set_pull_mode((gpio_num_t)REC_BUTTON_PIN, s_rec_button_led_state ? GPIO_PULLDOWN_ONLY : GPIO_PULLUP_ONLY); 
}
#endif //rec button led
#endif //rec button


//=============================================================================================
//=============================================================================================
IRAM_ATTR uint64_t micros()
{
    return esp_timer_get_time();
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR uint64_t millis()
{
    return esp_timer_get_time() / 1000ULL;
}

//=============================================================================================
//=============================================================================================
void set_status_led(bool enabled)
{
#ifdef STATUS_LED_PIN
    gpio_set_level(STATUS_LED_PIN, enabled ? STATUS_LED_ON : STATUS_LED_OFF);
#endif    

#ifdef STATUS_LED2_PIN
    gpio_set_level(STATUS_LED2_PIN, enabled ? STATUS_LED2_ON : STATUS_LED2_OFF);
#endif    

#ifdef ESP32CAM_FLASH_LED_PIN
    enable_esp32cam_flash_led_pin(enabled);
#endif    

#ifdef HAS_REC_BUTTON_LED
    enable_rec_button_led(enabled);
#endif
}

//=============================================================================================
//=============================================================================================
void update_status_led()
{
 /*
  if ( cameraInitError )
  {
    bool b = (millis() & 0x7f) > 0x40;
    b &= (millis() & 0x7ff) > 0x400;
    digitalWrite( LED_PIN, b ? LOW : HIGH);
    digitalWrite( 4, b ? HIGH : LOW);
    return;
  }

  if ( initError )
  {
    bool b = (millis() & 0x7f) > 0x40;
    digitalWrite( LED_PIN, b ? LOW : HIGH);
    digitalWrite( 4, b ? HIGH : LOW);
    return;
  }
*/
  if (is_air_recording())
  {
    bool b = (millis() & 0x7ff) > 0x400;
    set_status_led(b);
  }
  else
  {
#ifdef DVR_SUPPORT    
    set_status_led(true);
#else
    bool b = (millis() & 0x7ff) > 0x400;
    set_status_led(b);
#endif
  }
}

//=============================================================================================
//=============================================================================================
void update_status_led_file_server()
{
    bool b = (millis() & 0x2ff) > 0x180;
    set_status_led(b);
}

//=============================================================================================
//=============================================================================================
bool getButtonState()
{
#ifdef REC_BUTTON_PIN
    if ( read_rec_button_pin() ) return true;
#endif

#ifdef ESP32CAM_FLASH_LED_PIN
    if ( read_esp32cam_flash_led_pin() ) return true;
#endif

    return false;
}

//=============================================================================================
//=============================================================================================
void checkButton()
{
  static uint32_t debounceTime = millis() + 100;
  static bool lastButtonState = false;

  if ( debounceTime > millis() ) return;
  bool buttonState = getButtonState();
  debounceTime = millis() + 200;
  if ( buttonState != lastButtonState )
  {
    debounceTime = millis() + 300;
    lastButtonState = buttonState;

    if ( buttonState )
    {
        if ( s_restart_time == 0 )
        {
#if defined(ENABLE_PROFILER) && defined (START_PROFILER_WITH_BUTTON)
            if ( s_profiler.isActive())
            {
                LOG("Profiler stopped!\n");
                s_profiler.stop();
                s_profiler.save();
                s_profiler.clear();
            }
            else
            {
                LOG("Profiler started!\n");
                s_profiler.start(1000);
            }
#else
            toggle_air_recording();
#endif            
        }
        LOG("Button pressed!\n");
    }
    else
    {
        LOG("Button unpressed!\n");
    }
  }
}

//=============================================================================================
//=============================================================================================
SemaphoreHandle_t s_serial_mux = xSemaphoreCreateBinary();

auto _init_result2 = []() -> bool
{
  xSemaphoreGive(s_serial_mux);
  return true;
}();


//=============================================================================================
//=============================================================================================
void init_failure()
{
    printf("INIT FAILURE!\n");
    
    initialize_status_led();
    while( true )
    {
        //esp_task_wdt_reset();

        bool b = (millis() & 0x7f) > 0x40;
        set_status_led(b);
    }
}


#ifdef DVR_SUPPORT

SemaphoreHandle_t s_sd_fast_buffer_mux = xSemaphoreCreateBinary();
SemaphoreHandle_t s_sd_slow_buffer_mux = xSemaphoreCreateBinary();

////////////////////////////////////////////////////////////////////////////////////

static TaskHandle_t s_sd_write_task = nullptr;
static TaskHandle_t s_sd_enqueue_task = nullptr;
bool s_sd_initialized = false;
#ifdef WRITE_RAW_MJPEG_STREAM
static size_t s_sd_file_size = 0;
#endif
//written after the scan of the card by the write task only
static SdSessions s_sd_sessions;
static uint32_t s_sd_next_session_id = 0;
static uint32_t s_sd_next_segment_id = 0;
//the card has a free session number
static bool s_sd_has_session = false;
//the buffers of the recorder could be allocated
static bool s_sd_buffers_ok = true;


//the fast buffer is RAM and used to transfer data quickly from the camera callback to the slow, SPIRAM buffer. 
//Writing directly to the SPIRAM buffer is too slow in the camera callback and causes lost frames, so I use this RAM buffer and a separate task (sd_enqueue_task) for that.
static constexpr size_t SD_FAST_BUFFER_SIZE = 8192;
Circular_Buffer s_sd_fast_buffer((uint8_t*)heap_caps_malloc(SD_FAST_BUFFER_SIZE, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL), SD_FAST_BUFFER_SIZE);

//this slow buffer is used to buffer data that is about to be written to SD. The reason it's this big is because SD card write speed fluctuated a lot and 
// sometimes it pauses for a few hundred ms. So to avoid lost data, I have to buffer it into a big enough buffer.
//The data is written to the sd card by the sd_write_task, in chunks of SD_WRITE_BLOCK_SIZE.
static constexpr size_t SD_SLOW_BUFFER_SIZE_PSRAM = 3 * 1024 * 1024;
Circular_Buffer* s_sd_slow_buffer = NULL;

//Cannot write to SD directly from the slow, SPIRAM buffer as that causes the write speed to plummet. So instead I read from the slow buffer into
// this RAM block and write from it directly. This results in several MB/s write speed performance which is good enough.
//ESP32S3: 2048  - ~1.2 MB/s
//ESP32S3: 6*512 - ~1.5 MB/s
//ESP32S3: 4096  - ~1.4...1.8 MB/s 
//ESP32S3: 10*512- ~1.9 MB/s
//ESP32S3: 8192  - 1.9...2.5 MB/s
//ESP32S3: 20*512- ~2.5 MB/s
//ESP32S3: 4096 SPI RAM - 0.38 MB/s

//ESP32 2096: 0.9 MB/s
//ESP32 6*512:1 MB/s
//ESP32 4096: 1.6 MB/s 
//ESP32 12*512:1.5 MB/s  ???
//ESP32 8192: 1.9 MB/s

//ESP32 8192 SPI mode file test: 1.1MB/sec

//esp32c5 2048: ~400 kb/sec
//esp32c5 4096: ~440 kb/sec
//esp32c5 8192: ~475 kb/sec
//esp32c5 16384: ~520 kb/sec
//esp32c5 SPI RAM: ~260 kb/sec
static constexpr size_t SD_WRITE_BLOCK_SIZE = 8192;

//for fast SD writes, buffer has to be in DMA enabled memory
static uint8_t* sd_write_block = (uint8_t*)heap_caps_malloc(SD_WRITE_BLOCK_SIZE, MALLOC_CAP_DMA);

#ifndef WRITE_RAW_MJPEG_STREAM
//used by the camera task with s_sd_fast_buffer_mux taken
static SdFrameSender s_sd_frame_sender(s_sd_fast_buffer);
#endif


//=============================================================================================
//=============================================================================================
void run_file_benchmark()
{
    LOG("Starting file benchmark\n");

    const char* filename = "/sdcard/bench.bin";
    FILE* file = fopen(filename, "wb");
    if (!file) 
    {
        LOG("Error: Cannot open file %s\n", filename);
        return;
    }

    const size_t CHUNK_SIZE = 8 * 1024; // 8 KB
    const size_t TOTAL_SIZE = 100 * 1024 * 1024; // 100 MB
    size_t written = 0;
    uint8_t* buffer = (uint8_t*)heap_caps_malloc(CHUNK_SIZE, MALLOC_CAP_DMA);
    //uint8_t* buffer2 = (uint8_t*)heap_caps_malloc(CHUNK_SIZE, MALLOC_CAP_SPIRAM);
    if (!buffer) 
    {
        LOG("Error: Cannot allocate buffer\n");
        fclose(file);
        return;
    }

    // Fill buffer with a pattern for identification
    memset(buffer, 0xAA, CHUNK_SIZE);

    int64_t start_time = esp_timer_get_time();
    int64_t last_yield_time = start_time;

    while (written < TOTAL_SIZE) {
        size_t to_write = CHUNK_SIZE;
        if (written + to_write > TOTAL_SIZE) {
            to_write = TOTAL_SIZE - written;
        }

        //memcpy(buffer, buffer2, to_write);

        size_t result = fwrite(buffer, 1, to_write, file);
        if (result != to_write) {
            LOG("Error: fwrite failed, wrote %lu instead of %lu\n", result, to_write);
            break;
        }

        written += result;

        // Flush to ensure data is written
        fflush(file);

        // Calculate progress (using integer arithmetic for compatibility)
        int64_t current_time = esp_timer_get_time();
        int64_t elapsed_micros = current_time - start_time;
        size_t mb = written / (1024ULL * 1024ULL);
        size_t percent = (written * 100ULL) / TOTAL_SIZE;
        size_t seconds = elapsed_micros / 1000000ULL;
        size_t tenth_second = (elapsed_micros / 100000ULL) % 10ULL;

        double speed_bps = written / (elapsed_micros / 1000000.0);
        size_t speed_kb = (size_t)(speed_bps / 1024.0);

        // Check if 100ms have passed since last yield
        int64_t now = esp_timer_get_time();
        if (now - last_yield_time > 100000) 
        { // 100ms in microseconds
            vTaskDelay(1); // minimal yield
            last_yield_time = now;

            char logbuf[256];
            sprintf(logbuf, "Progress: %lu MB (%lu%%) written in %lu.%lu seconds. Speed: %lu KB/s\n",
                    (unsigned long)mb, (unsigned long)percent, (unsigned long)seconds, (unsigned long)tenth_second, (unsigned long)speed_kb);
            LOG("%s", logbuf);
        }

    }

    fclose(file);
    free(buffer);

    if (written >= TOTAL_SIZE) {
        LOG("File benchmark completed: %lu bytes written successfully\n", written);
    } else {
        LOG("File benchmark stopped early: %lu bytes written\n", written);
    }
}

//=============================================================================================
//=============================================================================================
void updateSDInfo()
{
    if ( !s_sd_initialized) return;

    /* Get volume information and free clusters of sdcard */
    FATFS *fs;
    DWORD free_clust ;
    auto res = f_getfree("/sdcard/", &free_clust, &fs);
    if (res == 0 ) 
    {
        DWORD free_sect = free_clust * fs->csize;
        DWORD tot_sect = fs->n_fatent * fs->csize;

        SDFreeSpaceGB16 = free_sect / 2 / 1024 / (1024/16);
        SDTotalSpaceGB16 = tot_sect / 2 / 1024 / (1024/16);
	}
}

static bool init_sd()
{
    if (s_sd_initialized) return true;

    SDTotalSpaceGB16 = 0;
    SDFreeSpaceGB16 = 0;

#ifdef SD_CARD_MMC
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 2,
        .allocation_unit_size = 0,
        .disk_status_check_enable = false,
        .use_one_fat = false };

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    // By default, SD card frequency is initialized to SDMMC_FREQ_DEFAULT (20MHz)
    // For setting a specific frequency, use host.max_freq_khz (range 400kHz - 20MHz for SDSPI)
    // Example: for fixed frequency of 10MHz, use host.max_freq_khz = 10000;    
    //host.max_freq_khz = SDMMC_FREQ_PROBING;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.flags = SDMMC_HOST_FLAG_1BIT;

    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1;
#ifdef SD_CLK_PIN    
    slot_config.clk = SD_CLK_PIN;
    slot_config.cmd = SD_CMD_PIN;
    slot_config.d0 = SD_D0_PIN;
#endif    

    // Enable internal pullups on enabled pins. The internal pullups
    // are insufficient however, please make sure 10k external pullups are
    // connected on the bus. This is for debug / example purpose only.
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    
    LOG("Mounting SD card...\n");
    esp_err_t ret = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot_config, &mount_config, &card);
    if (ret != ESP_OK)
    {
        LOG("Failed to mount SD card VFAT filesystem. Error: %s\n", esp_err_to_name(ret));
#ifdef BOARD_ESP32CAM
        //to turn the flash LED off
        gpio_set_pull_mode((gpio_num_t)4, GPIO_PULLDOWN_ONLY);
#endif        
        return false;
    }
#endif //SD_CARD_MMC

#ifdef SD_CARD_SPI
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 2,
        .allocation_unit_size = 0,
        .disk_status_check_enable = false, 
        .use_one_fat = false,
        };

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    //host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    //host.max_freq_khz = SDMMC_FREQ_PROBING;
    //host.max_freq_khz = SDMMC_FREQ_DEFAULT;
    //host.max_freq_khz = 10000;


    spi_bus_config_t bus_cfg = {
        .mosi_io_num = SD_DI_PIN,
        .miso_io_num = SD_DO_PIN,
        .sclk_io_num = SD_CLK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
        .max_transfer_sz = 4000,
        .flags = 0,
        .intr_flags = 0        
    };

    esp_err_t ret = spi_bus_initialize((spi_host_device_t)host.slot, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (ret != ESP_OK) 
    {
        LOG("Failed to initialize SD SPI bus.");
        return false;
    }
    
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = SD_CS_PIN;
    slot_config.host_id = (spi_host_device_t)host.slot;
    //slot_config.wait_for_miso = -1; 

    gpio_set_pull_mode(SD_DO_PIN, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(SD_DI_PIN, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(SD_CS_PIN, GPIO_PULLUP_ONLY);
    //slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP; - no .flag

    LOG("Mounting SD card...\n");
    ret = esp_vfs_fat_sdspi_mount("/sdcard", &host, &slot_config, &mount_config, &card);
    if (ret != ESP_OK)
    {
        LOG("Failed to mount SD card VFAT filesystem. Error: %s\n", esp_err_to_name(ret));
        return false;
    }
#endif //SD_CARD_SPI

    LOG("sd card inited!\n");
    s_sd_initialized = true;

    // Card has been initialized, print its properties
    sdmmc_card_print_info(stdout, card);

    updateSDInfo();

    //Find the session number for this start. Every file of the card counts: when the user deleted segment 000 of a
    //session but kept 001, the session is still in use.
    DIR* dir = opendir("/sdcard");
    if (dir)
    {
        errno = 0;
        while (dirent* entry = readdir(dir))
        {
            s_sd_sessions.add(entry->d_name);
        }
        //the end of the directory and an error look the same but for this
        const int error = errno;
        closedir(dir);
        s_sd_next_segment_id = 0;
        if (error == 0)
        {
            s_sd_has_session = s_sd_sessions.take(s_sd_next_session_id);
        }
        else
        {
            LOG("Error %d while reading the directory of the sd card\n", error);
        }
    }
    if (!s_sd_has_session)
    {
        LOG("No session number for recordings on the sd card\n");
        SDError = true;
    }

/*
    // Run file benchmark after SD initialization
    if (s_sd_initialized) 
    {
        run_file_benchmark();
    }
*/

    return true;
}

//=============================================================================================
//=============================================================================================
//Creates the next segment, or returns -1. An existing file is never opened, so it cannot be overwritten.
static int open_sd_file(char (&buffer)[64])
{
    while (true)
    {
        //the card is formatted without long names: 3 digits each
        if (s_sd_next_segment_id > 999)
        {
            if (!s_sd_sessions.take(s_sd_next_session_id))
            {
                LOG("No free session number on the sd card\n");
                return -1;
            }
            s_sd_next_segment_id = 0;
        }

#ifdef WRITE_RAW_MJPEG_STREAM
        sprintf(buffer, "/sdcard/v%03lu_%03lu.mpg", (long unsigned int)s_sd_next_session_id, (long unsigned int)s_sd_next_segment_id);
#else
        sprintf(buffer, "/sdcard/v%03lu_%03lu.avi", (long unsigned int)s_sd_next_session_id, (long unsigned int)s_sd_next_segment_id);
#endif

        int fd = open(buffer, O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR);
        if (fd == -1)
        {
            if (errno == EEXIST)
            {
                s_sd_next_segment_id++;
                continue;
            }
            LOG("error to open sdcard session %s!\n",buffer);
            return -1;
        }

        LOG("Opening session file '%s'\n", buffer);
        s_sd_next_segment_id++;

        return fd;
    }
}

//=============================================================================================
//=============================================================================================
//Stops this recording after an error. One that the user has started in the meantime goes on.
static void fail_sd_recording(uint32_t recording)
{
    s_air_recording.compare_exchange_strong(recording, recording + 1);
    SDError = true;
}

#ifdef WRITE_RAW_MJPEG_STREAM
//=============================================================================================
//=============================================================================================
//Writes all of it: a full card may take a part of the data without an error.
static bool write_all(int fd, const uint8_t* data, size_t size)
{
    while (size > 0)
    {
        ssize_t written = write(fd, data, size);
        if (written <= 0) return false;
        data += written;
        size -= written;
    }
    return true;
}

//=============================================================================================
//=============================================================================================
//this will write data from the slow queue to raw MJPEG file
static void sd_write_proc(void*) //s_sd_write_task MJPEG
{
    while (true)
    {
        const uint32_t recording = s_air_recording;
        const uint32_t format_id = s_sd_format_id;
        if (((recording & 1U) == 0) || !s_sd_ready)
        {
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }

        char path[64];
        int fd = open_sd_file(path);
        if ( fd == -1)
        {
            fail_sd_recording(recording);
            vTaskDelay(1000 / portTICK_PERIOD_MS); 
            continue;
        }

        s_sd_file_size = 0;
        xSemaphoreTake(s_sd_slow_buffer_mux, portMAX_DELAY);
        s_sd_slow_buffer->clear();

#ifdef PROFILE_CAMERA_DATA
        s_profiler.set(PF_CAMERA_SD_SLOW_BUF, 0 );
#endif

        xSemaphoreGive(s_sd_slow_buffer_mux);

        bool error = false; 
        bool done = false;
        bool syncFrameStart = true;
        int offset = 0;

        while (!done)
        {
            ulTaskNotifyTake(pdTRUE, 1000 / portTICK_PERIOD_MS); //wait for notification

            while (true) //consume all the buffer
            {
                if (s_air_recording != recording)
                {
                    LOG("Done recording, closing file\n", s_sd_file_size);
                    done = true;
                    break;
                }

                if (s_sd_format_id != format_id)
                {
                    done = true;
                    break;
                }

                int len = SD_WRITE_BLOCK_SIZE - offset;

                xSemaphoreTake(s_sd_slow_buffer_mux, portMAX_DELAY);
                bool read = s_sd_slow_buffer->read(&(sd_write_block[offset]), len);
#ifdef PROFILE_CAMERA_DATA    
                s_profiler.set(PF_CAMERA_SD_SLOW_BUF, s_sd_slow_buffer->size() / (SD_SLOW_BUFFER_SIZE_PSRAM / 100 ));
#endif
                xSemaphoreGive(s_sd_slow_buffer_mux);
                if (!read)
                {
                    break; //not enough data, wait
                }

                if ( syncFrameStart )
                {
                    while ( (len >= 3) && ((sd_write_block[offset] != 0xff) || (sd_write_block[offset+1] != 0xd8) || (sd_write_block[offset+2] != 0xff))) 
                    {
                        offset++;
                        len--;
                    }

                    if ( len < 3 ) 
                    {
                        offset = 0;
                        continue;
                    }
                    else
                    {
                        //LOG("Sync = %d %d 0x%02x 0x%02x\n", offset, len, (int)sd_write_block[offset], (int)sd_write_block[offset+1]);
                        syncFrameStart = false;
                        if ( offset > 0 )
                        {
                            memcpy(sd_write_block, sd_write_block+offset, len);
                            offset = len;
                            continue;
                        }
                    }
                }

                offset = 0;
                
                if (!write_all(fd, sd_write_block, SD_WRITE_BLOCK_SIZE))
                {
                    LOG("Error while writing! Stopping session\n");
                    done = true;
                    error = true;
                    SDError = true;
                    break;
                }
                s_stats.sd_data += SD_WRITE_BLOCK_SIZE;
                s_sd_file_size += SD_WRITE_BLOCK_SIZE;
                if (s_sd_file_size > 50 * 1024 * 1024)
                {
                    LOG("Max file size reached: %d. Restarting session\n", s_sd_file_size);
                    done = true;
                    break;
                }
            }  //while true -consume all buffer
        }  //while !done

        //also after an error: the card has only two descriptors
        if (fsync(fd) != 0) error = true;
        if (close(fd) != 0) error = true;
        if (error)
        {
            fail_sd_recording(recording);
        }
        else
        {
            updateSDInfo();
        }
    }
}
#else


//=============================================================================================
//=============================================================================================
//Bytes in the slow queue. The write task alone takes some out, so they stay there until it does.
static size_t sd_slow_buffer_size()
{
    xSemaphoreTake(s_sd_slow_buffer_mux, portMAX_DELAY);
    size_t size = s_sd_slow_buffer->size();
    xSemaphoreGive(s_sd_slow_buffer_mux);
    return size;
}

//=============================================================================================
//=============================================================================================
//Drops bytes of the slow queue.
static void skip_sd_slow_buffer(size_t size)
{
    xSemaphoreTake(s_sd_slow_buffer_mux, portMAX_DELAY);
    s_sd_slow_buffer->skip(size);
    xSemaphoreGive(s_sd_slow_buffer_mux);
}

//=============================================================================================
//=============================================================================================
//Whether the enqueue task has moved everything that the camera left.
static bool is_sd_fast_buffer_empty()
{
    xSemaphoreTake(s_sd_fast_buffer_mux, portMAX_DELAY);
    bool empty = s_sd_fast_buffer.empty();
    xSemaphoreGive(s_sd_fast_buffer_mux);
    return empty;
}

//=============================================================================================
//=============================================================================================
//Moves a picture from the slow queue into the file. It leaves the queue as a whole also after an error, or nobody
//would know where the next one begins.
static bool store_sd_frame(AviSegmentWriter& writer, SdFrameReceiver& receiver, size_t frame_size)
{
    bool ok = writer.beginFrame(frame_size);
    size_t header = 0;
    size_t size = 0;
    while (receiver.nextPiece(header, size))
    {
        skip_sd_slow_buffer(header);
        while (size > 0)
        {
            size_t part = size;
            uint8_t* to = writer.room(part);
            xSemaphoreTake(s_sd_slow_buffer_mux, portMAX_DELAY);
            s_sd_slow_buffer->read(to, part);
            xSemaphoreGive(s_sd_slow_buffer_mux);
            size -= part;
            //after an error it only empties the block
            ok = writer.add(part) && ok;
        }
    }
    skip_sd_slow_buffer(header);
    return writer.endFrame() && ok;
}

//=============================================================================================
//=============================================================================================
//Takes a picture out of the slow queue that no file gets any more.
static void drop_sd_frame(SdFrameReceiver& receiver)
{
    size_t header = 0;
    size_t size = 0;
    while (receiver.nextPiece(header, size))
    {
        skip_sd_slow_buffer(header + size);
    }
    skip_sd_slow_buffer(header);
}

//=============================================================================================
//=============================================================================================
//this will write data from the slow queue to AVI file
//Every picture says which file it belongs to. So a stop, a new start and a change of the camera settings take effect
//between the right pictures, also when many of them still wait here.
static void sd_write_proc(void*) //s_sd_write_task AVI
{
    static SdFrameReceiver s_receiver(*s_sd_slow_buffer);
    static AviSegmentWriter s_writer;

    SdPictureInfo current;  //of the open file
    uint32_t failed = 0;    //the recording that ended with an error; 0 is none
    int waits = 0;

    const auto fail = [&](const SdPictureInfo& info)
    {
        failed = info.recording;
        fail_sd_recording(info.recording);
    };
    const auto close_file = [&]()
    {
        LOG("Closing file: %d frames, %d bytes\n", (int)s_writer.frames(), (int)s_writer.size());
        if (s_writer.finish())
        {
            updateSDInfo();
        }
        else
        {
            LOG("The file is not complete! Stopping session\n");
            fail(current);
        }
    };

    while (true)
    {
        //In this order, and before the queue is looked at: when all is sent, the queue has all pictures of the file.
        const bool ended = s_writer.isOpen() && ((s_air_recording != current.recording) || (s_sd_format_id != current.format_id));
        const bool all_sent = ended && !s_sd_picture_open && is_sd_fast_buffer_empty();

        size_t size = 0;
        const SdFrameReceiver::Found found = s_receiver.find(sd_slow_buffer_size(), size);
        if (found == SdFrameReceiver::Found::Garbage)
        {
            skip_sd_slow_buffer(size);
            continue;
        }
        if (found == SdFrameReceiver::Found::Nothing)
        {
            if (!ended)
            {
                waits = 0;
                ulTaskNotifyTake(pdTRUE, 1000 / portTICK_PERIOD_MS); //wait for notification
            }
            //The last picture may still be on its way. But a camera that stopped in the middle of it must not keep the
            //file open: without its end the file is lost when the power goes off.
            else if (all_sent || (++waits > 50))
            {
                waits = 0;
                close_file();
            }
            else
            {
                vTaskDelay(10 / portTICK_PERIOD_MS);
            }
            continue;
        }

        const SdPictureInfo info = s_receiver.info();
        if (s_writer.isOpen() && !info.sameFile(current))
        {
            close_file();
        }
        if (info.recording == failed)
        {
            drop_sd_frame(s_receiver);
            continue;
        }
        if (!s_writer.isOpen())
        {
            char path[64];
            const int fd = open_sd_file(path);
            if (fd == -1)
            {
                fail(info);
                continue;
            }
            LOG("%dx%d %d/%d fps\n", (int)info.width, (int)info.height, (int)info.rate, (int)info.scale);
            current = info;
            s_writer.begin(path, fd, {info.rate, info.scale, info.width, info.height}, sd_write_block, SD_WRITE_BLOCK_SIZE);
        }

        const bool stored = store_sd_frame(s_writer, s_receiver, size);
        s_stats.sd_data += s_writer.takeWritten();
        if (!stored)
        {
            LOG("Error while writing!\n");
            close_file();
        }
        else if ((s_writer.frames() >= (DVR_MAX_FRAMES-1)) || (s_writer.size() > 50 * 1024 * 1024))
        {
            //the next picture of the recording opens the next segment
            close_file();
        }
    }
}


#endif


//=============================================================================================
//=============================================================================================
//this will move data from the fast queue to the slow queue
//When the slow queue is full, the data stays in the fast one until there is room again. So data gets lost in one place
//only, in send_to_sd(), which knows where a picture begins and ends.
static void sd_enqueue_proc(void*)
{
    while (true)
    {
        ulTaskNotifyTake(pdTRUE, 1000 / portTICK_PERIOD_MS); //wait for notification

        while (true)
        {
            xSemaphoreTake(s_sd_fast_buffer_mux, portMAX_DELAY);
            size_t size = s_sd_fast_buffer.size();
            const void* buffer = s_sd_fast_buffer.start_reading(size);
            xSemaphoreGive(s_sd_fast_buffer_mux);
            if (size == 0)
            {
                break; //no data? wait some more
            }

            xSemaphoreTake(s_sd_slow_buffer_mux, portMAX_DELAY);
            bool moved = s_sd_slow_buffer->write(buffer, size);
#ifdef PROFILE_CAMERA_DATA    
            if (!moved) s_profiler.toggle(PF_CAMERA_SD_OVF );
            s_profiler.set(PF_CAMERA_SD_SLOW_BUF, s_sd_slow_buffer->size() / (SD_SLOW_BUFFER_SIZE_PSRAM / 100));
#endif
            xSemaphoreGive(s_sd_slow_buffer_mux);
            if (!moved)
            {
                vTaskDelay(10 / portTICK_PERIOD_MS);
                continue;
            }

            xSemaphoreTake(s_sd_fast_buffer_mux, portMAX_DELAY);
            s_sd_fast_buffer.end_reading(size);
#ifdef PROFILE_CAMERA_DATA    
            s_profiler.set(PF_CAMERA_SD_FAST_BUF, s_sd_fast_buffer.size() / (SD_FAST_BUFFER_SIZE / 100));
#endif
            xSemaphoreGive(s_sd_fast_buffer_mux);

            if (s_sd_write_task)
                xTaskNotifyGive(s_sd_write_task); //notify task
        }
    }
}

enum class SdPiece
{
    Begin,
    Data,
    End
};

//=============================================================================================
//=============================================================================================
//Called by the camera task: beginning, data and end of a picture for the sd card.
__attribute__((optimize("Os")))
IRAM_ATTR static void send_to_sd(SdPiece piece, const void* data, size_t size)
{
#ifdef WRITE_RAW_MJPEG_STREAM
    if (piece != SdPiece::Data) return;
#endif
    bool ok = false;
    if (xSemaphoreTake(s_sd_fast_buffer_mux, 10 / portTICK_PERIOD_MS) == pdPASS)
    {
#ifdef WRITE_RAW_MJPEG_STREAM
        ok = s_sd_fast_buffer.write(data, size);
#else
        ok = piece == SdPiece::Begin ? s_sd_frame_sender.begin(*static_cast<const SdPictureInfo*>(data)) :
             piece == SdPiece::Data ? s_sd_frame_sender.add(data, size) :
                                      s_sd_frame_sender.end();
#endif
#ifdef PROFILE_CAMERA_DATA
        s_profiler.set(PF_CAMERA_SD_FAST_BUF, s_sd_fast_buffer.size() / (SD_FAST_BUFFER_SIZE / 100) );
#endif
        xSemaphoreGive(s_sd_fast_buffer_mux);
    }
#ifndef WRITE_RAW_MJPEG_STREAM
    else
    {
        //this piece is missing, so the picture is damaged
        s_sd_frame_sender.abandon();
    }
#endif

    if (ok)
    {
        if (s_sd_enqueue_task)
            xTaskNotifyGive(s_sd_enqueue_task); //notify task
    }
    else
    {
        //the end of a picture has no bytes, but without it the picture is lost as well
        s_stats.sd_drops += std::max<size_t>(size, 1);
#ifdef PROFILE_CAMERA_DATA
        s_profiler.toggle(PF_CAMERA_SD_OVF);
#endif
    }
}

//=============================================================================================
//=============================================================================================
//Size and rate of the camera pictures with the settings now.
static void set_sd_picture_format(SdPictureInfo& info)
{
#if defined(CONFIG_IDF_TARGET_ESP32)
    const TVMode* modeTable = getVModeTable(true);
#else
    const TVMode* modeTable = getVModeTable(false);
#endif
    const TVMode* v = &modeTable[clamp((int)s_ground2air_config_packet2.camera.resolution, 0, (int)(Resolution::COUNT)-1)];
    uint8_t fps = s_ground2air_config_packet2.camera.ov2640HighFPS ? v->highFPS2640 : v->FPS2640;
    if (camera_is_ov3660())
    {
#if defined(CONFIG_IDF_TARGET_ESP32)
        // Classic ESP32 always uses the validated OV3660 frame rate.
        fps = v->FPS3660;
#else
        fps = s_ground2air_config_packet2.camera.ov3660HighFPS ? v->highFPS3660 : v->FPS3660;
#endif
    }
    else if (camera_is_ov5640())
    {
        fps = s_ground2air_config_packet2.camera.ov5640HighFPS ? v->highFPS5640 : v->FPS5640;
    }
    info.rate = fps;
#if defined(BOARD_ESP32C5)
    info.scale = SD_RECORD_FRAME_STEP;
#endif
    info.width = v->width;
    info.height = v->height;
}

//=============================================================================================
//=============================================================================================
//Called by the camera task at the beginning of a picture: whether it is recorded.
static bool begin_sd_picture()
{
    //Set before the look at the recording: when the write task sees a stop and no open picture, none comes any more.
    s_sd_picture_open = true;
    static SdPictureInfo s_info;
    s_info.recording = s_air_recording;
    bool record = ((s_info.recording & 1U) != 0) && s_sd_ready && (esp_timer_get_time() >= s_sd_record_from);
#if defined(BOARD_ESP32C5)
    if (record)
    {
        record = (s_sd_record_frame_selector++ % SD_RECORD_FRAME_STEP) == 0U;
    }
#endif
    if (!record)
    {
        s_sd_picture_open = false;
        return false;
    }
    if (s_info.format_id != s_sd_format_id)
    {
        s_info.format_id = s_sd_format_id;
        set_sd_picture_format(s_info);
    }
    send_to_sd(SdPiece::Begin, &s_info, sizeof(s_info));
    return true;
}

//=============================================================================================
//=============================================================================================
//The camera has given up the picture. What it sends next must not be appended to it in the file.
static void abandon_sd_picture()
{
    if (s_sd_record_current_frame)
    {
#ifndef WRITE_RAW_MJPEG_STREAM
        s_sd_frame_sender.abandon();
#endif
        s_sd_record_current_frame = false;
        s_sd_picture_open = false;
    }
}

#endif

//=============================================================================================
//=============================================================================================
// Filters one received transport packet and feeds it into the FEC decoder.
IRAM_ATTR void transport_packet_received_cb(const uint8_t* data, size_t size, int8_t rssi_dbm, int8_t noise_floor_dbm)
{
    auto res = s_fec_decoder.packetFilter.filter_packet(data, size, GROUND2AIR_MAX_MTU);
    if ( res != PacketFilter::PacketFilterResult::Pass)
    {
        s_stats.inRejectedPacketCounter++;
        return;
    }

    s_stats.inPacketCounter++;
    s_stats.rssiDbm = rssi_dbm;
    s_stats.noiseFloorDbm = noise_floor_dbm;

#ifdef UART_MAVLINK
    // Wi-Fi supplies the magnitude of the negative dBm value here.
    const int rssiMagnitudeDbm = std::clamp(static_cast<int>(rssi_dbm), 0, 127);
    s_mavlink_radio_status_rssi_dbm_magnitude = static_cast<uint8_t>(rssiMagnitudeDbm);
    s_mavlink_radio_status_link_quality = static_cast<uint8_t>(
        std::clamp(100 - rssiMagnitudeDbm, 0, 100));
#endif

#ifdef UART_MSP_OSD
    g_msp.setRadioRssi(rssi_dbm);
#endif

    s_fec_decoder.lock();
    if (!s_fec_decoder.decode_data(data, size, false))
    {
        s_stats.wlan_received_packets_dropped++;
    }
    s_fec_decoder.unlock();

    s_stats.wlan_data_received += size;
}

//=============================================================================================
//=============================================================================================
__attribute__((optimize("Os")))
IRAM_ATTR bool processSetting(const char* valueName, int fromValue, int toValue, const char *nvsName )
{
    if ( fromValue != toValue )
    {
        LOG("%s changed from %d to %d\n", valueName, fromValue, toValue );
        if ( !!nvsName ) 
        {
            nvs_args_set(nvsName, (uint32_t)toValue);
        }
        return true;
    }
    return false;
}

//=============================================================================================
//=============================================================================================
//process settings not related to camera sensor setup
static void handle_ground2air_config_packetEx1(Ground2Air_Config_Packet& src)
{
    int64_t t = esp_timer_get_time();
    s_last_seen_config_packet = t;

    Ground2Air_Config_Packet& dst = s_ground2air_config_packet;

#if CONFIG_IDF_TARGET_ESP32C5
    // ESP32-C5 cannot perform the active radar detection required for a DFS SoftAP.
    // Sanitize before processSetting() persists the requested channel to NVS.
    if (src.misc.apfpv != 0 && !isWifiChannelSupportedForApfpv(src.dataChannel.wifi_channel))
    {
        LOG("APFPV channel %d requires DFS; using safe default channel %d\n",
            src.dataChannel.wifi_channel,
            DEFAULT_WIFI_CHANNEL_5_8_GHZ);
        src.dataChannel.wifi_channel = DEFAULT_WIFI_CHANNEL_5_8_GHZ;
    }
#endif

    bool transport_changed = processSetting( "apfpv",  dst.misc.apfpv, src.misc.apfpv, "apfpv" );
    if (transport_changed)
    {
        // Transport mode changes are applied after reboot so the full radio stack
        // comes up cleanly in the new mode instead of trying to hot-switch in place.
        if (s_restart_time == 0)
        {
            s_restart_time = esp_timer_get_time() + 1000; //1 ms
        }
    }

    if ( processSetting( "Wifi rate", (int)dst.dataChannel.wifi_rate, (int)src.dataChannel.wifi_rate, "rate") )
    {
        ESP_ERROR_CHECK(set_wifi_fixed_rate(src.dataChannel.wifi_rate));
    }
    
    if ( processSetting( "Wifi power", dst.dataChannel.wifi_power, src.dataChannel.wifi_power, NULL ) )
    {
        ESP_ERROR_CHECK(set_wlan_power_dBm(src.dataChannel.wifi_power));
    }

    if ( processSetting( "FEC codec N", dst.dataChannel.fec_codec_n, src.dataChannel.fec_codec_n, "fec_n") )
    {
        s_fec_encoder.switch_n( src.dataChannel.fec_codec_n );
    }
    
    if ( processSetting( "Wifi channel", dst.dataChannel.wifi_channel, src.dataChannel.wifi_channel, "channel" ) )
    {
        int channel = getValidWifiChannel(src.dataChannel.wifi_channel);
        LOG("Validated Wifi channel: %d\n", channel );

        // APFPV mode must rebuild the AP on the new channel so GS can reassociate to the moved SSID.
        if (src.misc.apfpv != 0)
        {
#if CONFIG_IDF_TARGET_ESP32C5
            // Rebuilding the active C5 SoftAP while camera DMA and UDP tasks are running can
            // abort inside the Wi-Fi driver. The channel is already persisted above, so use a
            // deliberate reboot and let startup construct the radio stack on the new channel.
            LOG("APFPV channel %d saved; intentionally rebooting to apply it\n", channel);
            if (s_restart_time == 0)
            {
                s_restart_time = esp_timer_get_time() + 100000; // 100 ms
            }
#else
            LOG("APFPV applying channel change: requested=%d validated=%d rate=%d power=%d\n",
                src.dataChannel.wifi_channel,
                channel,
                (int)src.dataChannel.wifi_rate,
                (int)src.dataChannel.wifi_power);
            ESP_ERROR_CHECK(switch_wifi_transport(true,
                                                 src.dataChannel.wifi_rate,
                                                 channel,
                                                 src.dataChannel.wifi_power));
#endif
        }
        else
        {
            ESP_ERROR_CHECK(set_wifi_channel(channel));
        }
    }

    s_video_target_frame_dt = 0;
/*
    if ( processSetting( "Target FPS", dst.camera.fps_limit, src.camera.fps_limit, NULL) )
    {
        if (src.camera.fps_limit == 0)
            s_video_target_frame_dt = 0;
        else
            s_video_target_frame_dt = 1000000 / src.camera.fps_limit;
    }
*/
    processSetting( "AutostartRecord", dst.misc.autostartRecord, src.misc.autostartRecord, "autostartRecord" );

    processSetting( "CameraStopChannel", dst.misc.cameraStopChannel, src.misc.cameraStopChannel, "cameraStopCH" );

    if (src.misc.stabilizationChannel > 18)
    {
        src.misc.stabilizationChannel = 0;
    }
    processSetting("StabilizationChannel",
                   dst.misc.stabilizationChannel,
                   src.misc.stabilizationChannel,
                   "stabilizationCH");

    if (src.misc.mavlinkBaudrate > 5)
    {
        src.misc.mavlinkBaudrate = 0;
    }
    if (processSetting("MavlinkBaudrate",
                       dst.misc.mavlinkBaudrate,
                       src.misc.mavlinkBaudrate,
                       nullptr))
    {
        const uint32_t baudrate = getMavlinkBaudrateFromSetting(src.misc.mavlinkBaudrate);
        xSemaphoreTake(s_serial_mux, portMAX_DELAY);
#ifdef UART_MAVLINK
        ESP_ERROR_CHECK(uart_set_baudrate(UART_MAVLINK, baudrate));
#endif
        s_mavlink_baudrate = baudrate;
        xSemaphoreGive(s_serial_mux);
        nvs_args_set(NVS_KEY_MAVLINK_BAUDRATE, baudrate);
    }

    processSetting("MavlinkInjectRadioStatus",
                   dst.misc.mavlinkInjectRadioStatus,
                   src.misc.mavlinkInjectRadioStatus,
                   "mavInjectStat");
    processSetting("MavlinkInjectRssiCh16",
                   dst.misc.mavlinkInjectRssiCh16,
                   src.misc.mavlinkInjectRssiCh16,
                   "mavRssiCh16");
    src.misc.reserved = 0;

    processSetting( "mavlink2mspRC",  dst.misc.mavlink2mspRC, src.misc.mavlink2mspRC, "mavlink2mspRC" );

    processSetting( "osdFontCRC32",  dst.misc.osdFontCRC32, src.misc.osdFontCRC32, "osdFontCRC32" );

    if (memcmp(&dst.camera.lens_correction,
               &src.camera.lens_correction,
               sizeof(src.camera.lens_correction)) != 0)
    {
        LOG("Lens correction settings changed\n");
        ESP_ERROR_CHECK(nvs_args_set_blob("lens_corr",
                                          &src.camera.lens_correction,
                                          sizeof(src.camera.lens_correction)));
    }

    if ( s_restart_time == 0 )
    {
        if ( dst.misc.air_record_btn != src.misc.air_record_btn )
        {
            toggle_air_recording();
            //dst.misc.air_record_btn = src.misc.air_record_btn;
        }

#if defined(ENABLE_PROFILER)
        if ( dst.misc.profile1_btn != src.misc.profile1_btn )
        {
            if ( s_profiler.isActive())
            {
                LOG("Profiler stopped!\n");
                s_profiler.stop();
                s_profiler.save();
                s_profiler.clear();
            }
            else
            {
                LOG("Profiler started!\n");
                s_profiler.start(500);
            }
            dst.misc.profile1_btn = src.misc.profile1_btn;
        }

        if ( dst.misc.profile2_btn != src.misc.profile2_btn )
        {
            if ( s_profiler.isActive())
            {
                LOG("Profiler stopped!\n");
                s_profiler.stop();
                s_profiler.save();
                s_profiler.clear();
            }
            else
            {
                LOG("Profiler started!\n");
                s_profiler.start(3000);
            }
            dst.misc.profile2_btn = src.misc.profile2_btn;
        }
#endif
    }

    portENTER_CRITICAL(&s_config_mux);
    dst = src;
    portEXIT_CRITICAL(&s_config_mux);
}

//=============================================================================================
//=============================================================================================
//process settings related to camera sensor setup
//Works with a copy: a packet that comes while the sensor is set up must not count as applied, or the camera would keep the
//old mode while its pictures are recorded and shown with the new one.
void handle_ground2air_config_packetEx2(bool forceCameraSettings)
{
    static Ground2Air_Config_Packet src;    //static: the stack of the camera task is small
    Ground2Air_Config_Packet& dst = s_ground2air_config_packet2;
    // On OV5640-family sensors, AEC2 is a night mode that dynamically reduces frame rate.
    const bool noNightMode = camera_uses_ov5640_mode_table();
    portENTER_CRITICAL(&s_config_mux);
    if (noNightMode)
    {
        s_ground2air_config_packet.camera.aec2 = false;
    }
    src = s_ground2air_config_packet;
    portEXIT_CRITICAL(&s_config_mux);

#ifdef USE_MOCK_CAMERA
    sensor_t* s = mock_camera_sensor_get();
#else
    sensor_t* s = esp_camera_sensor_get();
#endif

    bool resolutionChanged = (dst.camera.resolution != src.camera.resolution);
    bool ov2640HighFPSChanged = (src.camera.ov2640HighFPS != dst.camera.ov2640HighFPS );
    bool ov3660HighFPSChanged = (src.camera.ov3660HighFPS != dst.camera.ov3660HighFPS );
    bool ov5640HighFPSChanged = (src.camera.ov5640HighFPS != dst.camera.ov5640HighFPS );
    if ( forceCameraSettings || resolutionChanged || ov2640HighFPSChanged || ov3660HighFPSChanged || ov5640HighFPSChanged )
    {
#ifdef DVR_SUPPORT
        s_sd_format_id++;
        s_sd_record_from = esp_timer_get_time() + 1000000;
#endif
        LOG("Camera resolution changed from %d to %d\n", (int)dst.camera.resolution, (int)src.camera.resolution);

        if (camera_uses_ov5640_mode_table())
        {
            bool highFPS = camera_is_ov5640()
                ? src.camera.ov5640HighFPS
                : src.camera.ov3660HighFPS;
            s->set_colorbar(s, highFPS ? 1 : 0);
        }
        else
        {
            if ( src.camera.ov2640HighFPS &&
                ((src.camera.resolution == Resolution::VGA) ||
                (src.camera.resolution == Resolution::VGA16) ||
                (src.camera.resolution == Resolution::SVGA16))
                )
            {
                s->set_xclk( s, LEDC_TIMER_0, 16 );
            }
            else
            {
                s->set_xclk( s, LEDC_TIMER_0, 12 );
            }
        }

        switch (src.camera.resolution)
        {
            case Resolution::QVGA: s->set_framesize(s, FRAMESIZE_QVGA); break;
            case Resolution::CIF: s->set_framesize(s, FRAMESIZE_CIF); break;
            case Resolution::HVGA: s->set_framesize(s, FRAMESIZE_HVGA); break;
            case Resolution::VGA: s->set_framesize(s, FRAMESIZE_VGA); break;

            case Resolution::VGA16:
                if (camera_uses_ov5640_mode_table())
                {
                    s->set_framesize(s, FRAMESIZE_P_3MP); //640x360
                }
                else
                {
                    s->set_res_raw(s, 1/*OV2640_MODE_SVGA*/,0,0,0, 0, 72, 800, 600-144, 640,360,false,false);   //800x456 window scaled by DSP to 640x360, 30 fps
                }
            break;

            case Resolution::SVGA: s->set_framesize(s, FRAMESIZE_SVGA); break;

            case Resolution::SVGA16:
                if (camera_uses_ov5640_mode_table())
                {
                    // Warning: verbose logging in ov5640.c can overflow the camera task stack.
                    s->set_framesize(s, FRAMESIZE_P_HD); //800x456
                }
                else
                {
                    //s->set_framesize(s, FRAMESIZE_P_HD);  800x448 13 fps
                    s->set_res_raw(s, 1/*OV2640_MODE_SVGA*/,0,0,0, 0, 72, 800, 600-144, 800,600-144,false,false);   //800x456 13 fps
                }
            break;

            case Resolution::XGA: s->set_framesize(s, FRAMESIZE_XGA); break; //1024x768

            case Resolution::XGA16:  //1024x576
                if (camera_uses_ov5640_mode_table())
                {
                    s->set_framesize(s, FRAMESIZE_P_FHD);
                }
                else
                {
                    s->set_res_raw(s, 0/*OV2640_MODE_UXGA*/,0,0,0, 0, 150, 1600, 1200-300, 1024, 576, false, false);   //1024x576 13 fps
                }
            break;
            case Resolution::SXGA: s->set_framesize(s, FRAMESIZE_SXGA); break;
            case Resolution::HD: s->set_framesize(s, FRAMESIZE_HD); break;
            case Resolution::UXGA: s->set_framesize(s, FRAMESIZE_UXGA); break;

            case Resolution::COUNT:
            break;

        }

        if ( resolutionChanged)
        {
            nvs_args_set("resolution", (uint32_t)src.camera.resolution);
        }
        if ( ov2640HighFPSChanged)
        {
            nvs_args_set( "ov2640hfps", src.camera.ov2640HighFPS?1:0 );
        }
        if ( ov3660HighFPSChanged)
        {
            nvs_args_set( "ov3660hfps", src.camera.ov3660HighFPS?1:0 );
        }
        if ( ov5640HighFPSChanged)
        {
            nvs_args_set( "ov5640hfps", src.camera.ov5640HighFPS?1:0 );
        }
    }

#define APPLY(n1, n2, type) \
    if (forceCameraSettings || (dst.camera.n1 != src.camera.n1)) \
    { \
        LOG("Camera " #n1 " from %d to %d\n", (int)dst.camera.n1, (int)src.camera.n1); \
        s->set_##n2(s, (type)src.camera.n1); \
    }

#define SAVE(n) \
    if (dst.camera.n != src.camera.n) \
    { \
        nvs_args_set(#n, (uint32_t)src.camera.n); \
    }

    if ( src.camera.quality != 0 )
    {
        APPLY(quality, quality, int);
        s_quality = src.camera.quality;
    }
    else
    {
        if ( forceCameraSettings )
        {
            s->set_quality(s, 20); 
        }
    }

    if ( dst.camera.agc != src.camera.agc)
    {
        //reapply agc gain if agc changed
        forceCameraSettings = true;
    }

    if ( dst.camera.aec != src.camera.aec)
    {
        //reapply aec value if aec changed
        forceCameraSettings = true;
    }

    SAVE(brightness)
    APPLY(brightness, brightness, int)

    SAVE(contrast)
    APPLY(contrast, contrast, int)

    SAVE(saturation)
    APPLY(saturation, saturation, int)

    SAVE(sharpness)
    if ( s_quality < 50 )
    {
        APPLY(sharpness, sharpness, int);
        s_sharpness = src.camera.sharpness;
    }
    APPLY(denoise, denoise, int);

    if (camera_uses_ov5640_mode_table())
    {
        // OV5640-family gain ceiling is 0...0x3ff (16 = 1x) and high values do not cause the severe
        // low-light noise seen on OV2640, so leave its full gain range available in the 30 fps modes.
        // The OV5640 high FPS modes (640x360/800x456@50, 640x480@40) run the sensor at ~77-81 MHz SCLK,
        // where the dark noise floor is much higher: with the x64 ceiling the AEC got into a 4-frame
        // limit cycle in dark scenes (gain x64 -> x40 -> x64, every 2 frames, frame average 50 <-> 32,
        // visible as brightness pulsing), cutting gain at x64 although the average (50) was below the
        // target window (59..70). With the ceiling at x32 the AEC sits steadily at the ceiling.
        // The OmniVision reference settings use 15.5x (0xf8) or lower.
        const bool ov5640HighFpsMode = camera_is_ov5640() && src.camera.ov5640HighFPS &&
            ((src.camera.resolution == Resolution::VGA) ||
             (src.camera.resolution == Resolution::VGA16) ||
             (src.camera.resolution == Resolution::SVGA16));
        const bool ov5640HighFpsModeChanged = resolutionChanged || ov5640HighFPSChanged;
        if (forceCameraSettings || ov5640HighFpsModeChanged || (dst.camera.gainceiling != src.camera.gainceiling))
        {
            const int ceiling = ov5640HighFpsMode ? 0x200 : 0x3ff;
            LOG("Camera gainceiling 0x%03x\n", ceiling);
            s->set_gainceiling(s, (gainceiling_t)ceiling);
        }
    }
    else
    {
        APPLY(gainceiling, gainceiling, gainceiling_t);
    }

    APPLY(awb, whitebal, int);
    APPLY(awb_gain, awb_gain, int);
    APPLY(wb_mode, wb_mode, int);
    APPLY(agc, gain_ctrl, int);
    APPLY(agc_gain, agc_gain, int);
    APPLY(aec, exposure_ctrl, int);
    APPLY(aec_value, aec_value, int);
    APPLY(aec2, aec2, int);

    SAVE(ae_level);
    APPLY(ae_level, ae_level, int);

    APPLY(hmirror, hmirror, int);
    
    if ( dst.camera.vflip != src.camera.vflip )
    {
        nvs_args_set( "vflip", src.camera.vflip?1:0 );
    }
    APPLY(vflip, vflip, int);

    APPLY(special_effect, special_effect, int);
    APPLY(dcw, dcw, int);
    APPLY(bpc, bpc, int);
    APPLY(wpc, wpc, int);
    APPLY(raw_gma, raw_gma, int);
    APPLY(lenc, lenc, int);
#undef APPLY
#undef SAVE
    dst = src;
}

//===========================================================================================
//===========================================================================================
// Permanently associates this camera with one GS for the current boot.
__attribute__((optimize("Os")))
IRAM_ATTR static void acceptConnectionWithGS( uint16_t gsDeviceId )
{
    s_connected_gs_device_id = gsDeviceId;
    s_fec_encoder.packetFilter.set_packet_header_data( s_air_device_id, s_connected_gs_device_id );
    s_fec_decoder.packetFilter.set_packet_filtering( s_connected_gs_device_id, s_air_device_id );

    LOG("Accepting connection to GS device ID: 0x%04x\n", s_connected_gs_device_id );
}

//===========================================================================================
//===========================================================================================
// Accepts configuration only from the GS associated with this camera.
static void handle_ground2air_config_packet(Ground2Air_Config_Packet& src)
{
    // The decoder filter rejects new packets from other devices after association,
    // while this check also rejects packets already queued before the filter changed.
    if ( src.gsDeviceId == 0 || src.airDeviceId != s_air_device_id ||
         ( s_connected_gs_device_id != 0 && src.gsDeviceId != s_connected_gs_device_id ) )
    {
        return;
    }

    if ( s_connected_gs_device_id == 0 ) 
    {
        // Accept the first GS addressing this camera and keep that association until reboot.
        acceptConnectionWithGS( src.gsDeviceId );
    }

    //handle settings not related to camera sensor setup.
    //camera sensor settings are processed in camera_data_available() callback
    handle_ground2air_config_packetEx1(src);
}

//===========================================================================================
//===========================================================================================
// Associates the first valid GS and ignores later connection requests until reboot.
IRAM_ATTR static void handle_ground2air_connect_packet(Ground2Air_Config_Packet& src)
{
    if ( src.gsDeviceId != 0 && s_connected_gs_device_id == 0 )
    {
        // Connect is broadcast during search; the first valid GS owns the camera until reboot.
        acceptConnectionWithGS( src.gsDeviceId );
    }
}

static void init_camera();

#ifdef UART_MAVLINK
//===================================================================================
//===================================================================================
// Writes the packets collected in mavlinkParserIn's output region to the UART in one
// piece and empties the region. The caller has checked the UART room for every packet.
static bool mavlink_write_parser_output()
{
    const int length = mavlinkParserIn.getOutputLength();
    bool ok = true;
    if ( length > 0 )
    {
        ok = uart_write_bytes(UART_MAVLINK, mavlinkParserIn.getOutputBytes(), length) == length;
    }
    mavlinkParserIn.clearOutput();
    return ok;
}

//===================================================================================
//===================================================================================
// Writes one RADIO_STATUS frame and schedules the next event after a successful send.
static bool send_mavlink_radio_status(size_t uart_free_size)
{
    uint8_t frame[MAVLINK_RADIO_STATUS_FRAME_SIZE];
    const uint32_t now = millis();
    const bool rcLinkActive = s_mavlink_rc_received &&
        now - s_mavlink_last_rc_received_ms <= MAVLINK_RC_LINK_TIMEOUT_MS;
    const uint8_t txBuffer = static_cast<uint8_t>(
        std::min<size_t>(100, uart_free_size * 100 / UART_TX_BUFFER_SIZE_MAVLINK));

    // INAV 9 ELRS mode reads RSSI dBm magnitude from remrssi and scales rssi
    // from 0..255 to link quality 0..100. Rounding up preserves the requested
    // 100 + dBm percentage after INAV's integer down-scaling. Report -100 dBm
    // and zero LQ after one second without a real MAVLink RC packet.
    const uint8_t linkQuality = rcLinkActive ? s_mavlink_radio_status_link_quality : 0;
    const uint8_t rssiDbmMagnitude = rcLinkActive ?
        s_mavlink_radio_status_rssi_dbm_magnitude : 100;
    const uint8_t encodedLinkQuality = static_cast<uint8_t>(
        std::min<int>(UINT8_MAX,
            (linkQuality * UINT8_MAX + 99) / 100));
    const size_t frameSize = HXMavlinkRCEncoder::buildRadioStatus(
        frame,
        sizeof(frame),
        s_mavlink_radio_status_sequence,
        encodedLinkQuality,
        txBuffer,
        rssiDbmMagnitude,
        0);

    if (frameSize == 0 || uart_write_bytes(UART_MAVLINK, frame, frameSize) != frameSize)
    {
        return false;
    }

    s_mavlink_radio_status_sequence++;
    s_mavlink_radio_status_next_send_ms = millis() + MAVLINK_RADIO_STATUS_INTERVAL_MS;
    return true;
}

//===================================================================================
//===================================================================================
// Sends a due RADIO_STATUS after input silence when its injection is enabled and MAVLink
// to MSP RC conversion is off.
static void send_mavlink_radio_status_if_idle()
{
    uint32_t now = millis();
    if (s_ground2air_config_packet2.misc.mavlinkInjectRadioStatus == 0 ||
        s_ground2air_config_packet2.misc.mavlink2mspRC != 0 ||
        static_cast<int32_t>(now - s_mavlink_radio_status_next_send_ms) < 0 ||
        now - s_mavlink_last_input_ms < MAVLINK_RADIO_STATUS_IDLE_MS)
    {
        return;
    }

    xSemaphoreTake(s_serial_mux, portMAX_DELAY);

    // Input processing uses the same mutex and may have sent the pending status
    // while this task was waiting, so recheck both deadlines under the lock.
    now = millis();
    if (s_ground2air_config_packet2.misc.mavlinkInjectRadioStatus != 0 &&
        s_ground2air_config_packet2.misc.mavlink2mspRC == 0 &&
        static_cast<int32_t>(now - s_mavlink_radio_status_next_send_ms) >= 0 &&
        now - s_mavlink_last_input_ms >= MAVLINK_RADIO_STATUS_IDLE_MS)
    {
        size_t free_size = 0;
        ESP_ERROR_CHECK(uart_get_tx_buffer_free_size(UART_MAVLINK, &free_size));
        // RADIO_STATUS injection means only whole packets are written to the UART (see
        // handle_ground2air_data_packet()), so the frame cannot land inside another packet.
        if (free_size >= MAVLINK_RADIO_STATUS_FRAME_SIZE)
        {
            send_mavlink_radio_status(free_size);
        }
    }

    xSemaphoreGive(s_serial_mux);
}
#endif

//===========================================================================================
//===========================================================================================
// Forwards ground-to-air telemetry to the UART and takes RC commands from it.
//
// Two ways, chosen by the settings:
// - Nothing is injected or converted (no CH16 RSSI, no RADIO_STATUS, no MAVLink to MSP
//   RC): the bytes go to the UART unchanged, whatever protocol they are. They are parsed
//   only if a camera stop channel is set, to read that channel.
// - Otherwise the stream is MAVLink (1 or 2) and only whole packets with a valid checksum
//   are written, RC_CHANNELS_OVERRIDE with CH16 replaced when that is enabled. Bytes that
//   are not part of a valid packet (after a lost radio packet, noise, or a message id
//   the parser has no CRC_EXTRA for) are dropped instead of being sent on to the flight
//   controller. A packet may span any number of radio packets and arrive at any speed;
//   only packet boundaries and checksums decide, there is no timer.
//   A packet normally goes out with the radio packet that brings its last byte. It is
//   found later when a false start (a start byte value inside lost-sync data) covered
//   its head: then it goes out when the false start is rejected, except RC, which is
//   dropped when it is old by then. A packet that does not fit the UART room is dropped.
//   CH16 cannot be replaced in a signed packet, in a MAVLink 2 packet trimmed below CH16
//   or in a MAVLink 1 packet (8 channels): those go out unchanged.
// No extra buffer is used: the packets of one radio packet are collected in the parser's
// own buffer (HXMavlinkParser output region) and written in one piece.
__attribute__((optimize("Os")))
IRAM_ATTR static void handle_ground2air_data_packet(Ground2Air_Data_Packet& src)
{
    if ( ( s_connected_gs_device_id == 0 ) ||
         ( src.gsDeviceId != s_connected_gs_device_id ) ||
         ( src.airDeviceId != s_air_device_id ) ) return;

    // A packet without telemetry bytes is not input (a negative size would also break the
    // unsigned UART room arithmetic below).
    const int s = static_cast<int>(src.size) - static_cast<int>(sizeof(Ground2Air_Header));
    if ( s <= 0 ) return;

    xSemaphoreTake(s_serial_mux, portMAX_DELAY);

    s_stats.in_telemetry_data += s;
#ifdef UART_MAVLINK
    s_mavlink_last_input_ms = millis();
#endif
    const bool mavlink2MspRcEnabled = s_ground2air_config_packet2.misc.mavlink2mspRC != 0;
    const uint8_t* payload = ((uint8_t*)&src) + sizeof(Ground2Air_Header);

#ifdef UART_MAVLINK
    int rc_packet_count = 0;
    const bool injectRssiCh16 = s_ground2air_config_packet2.misc.mavlinkInjectRssiCh16 != 0;
    const bool radio_status_due =
        s_ground2air_config_packet2.misc.mavlinkInjectRadioStatus != 0 &&
        !mavlink2MspRcEnabled &&
        static_cast<int32_t>(s_mavlink_last_input_ms - s_mavlink_radio_status_next_send_ms) >= 0;

    const bool filtering = injectRssiCh16 ||
        s_ground2air_config_packet2.misc.mavlinkInjectRadioStatus != 0 ||
        mavlink2MspRcEnabled;
    if ( filtering != s_mavlink_filtering )
    {
        // The settings changed the way: a packet begun in the other way is not continued.
        s_mavlink_filtering = filtering;
        mavlinkParserIn.reset();
    }

    // UART room, asked once before anything is written, as it always was; every packet
    // that goes out takes its size from it. A packet that does not fit is dropped whole,
    // the others still go out. uart_write_bytes() can still block for a short time
    // although the room was checked: the driver's free size (IDF 5.3 and 5.5) does not
    // describe exactly what its no-split ring buffer can take. That is a driver limitation
    // the original code had as well; no margin constant is invented here.
    // The TX buffer (UART_TX_BUFFER_SIZE_MAVLINK) is sized so that the longest MAVLink
    // packet fits an empty buffer; a shorter buffer could never forward such a packet.
    size_t uartRoom = 0;
    ESP_ERROR_CHECK( uart_get_tx_buffer_free_size(UART_MAVLINK, &uartRoom) );
    bool writeOk = true;
    const bool parsing = filtering || s_ground2air_config_packet2.misc.cameraStopChannel != 0;
#else
    const bool parsing = mavlink2MspRcEnabled || s_ground2air_config_packet2.misc.cameraStopChannel != 0;
#endif

    if ( !parsing )
    {
        // not used now; starts clean when a setting turns parsing on
        mavlinkParserIn.reset();
        // no camera stop channel is set (that would turn parsing on)
        s_camera_stopped_requested = false;
    }

    for ( int i = 0; parsing && i < s; i++ )
    {
#ifdef UART_MAVLINK
        if ( filtering && mavlinkParserIn.getRoom() == 0 )
        {
            // The collected packets and a long unfinished packet fill the parser's buffer:
            // the collected ones are written now (their UART room is already taken).
            if ( !mavlink_write_parser_output() )
            {
                writeOk = false;
            }
        }
#endif
        mavlinkParserIn.processByte(payload[i]);

        // After a rejected false start the parser parses buffered bytes again and can find
        // more than one packet behind this byte; all of them are handled before the next byte.
        for (;;)
        {
            if ( mavlinkParserIn.gotPacket())
            {
                const bool isRcPacket = mavlinkParserIn.getMessageId() == HX_MAXLINK_RC_CHANNELS_OVERRIDE;
                // A packet found late, behind a rejected false start, is an RC command
                // only if its last byte arrived with this radio packet. Otherwise it is
                // old (a long false start can be rejected any time later, MAVLink may
                // arrive at any speed): it must not act as a new command, refresh the RC
                // link state or be sent to the flight controller. This is decided by the
                // position of the packet in the input, not by a timer.
                const bool arrivedNow = mavlinkParserIn.getUnparsedLength() <= i;

                if ( isRcPacket && arrivedNow )
                {
#ifdef UART_MAVLINK
                    s_mavlink_last_rc_received_ms = s_mavlink_last_input_ms;
                    s_mavlink_rc_received = true;

                    if (injectRssiCh16)
                    {
                        // Replaced in the parser's copy, which is what is written to the
                        // UART and what the local RC use below (MSP RC) reads. Not possible
                        // for a signed packet, one trimmed below CH16 or a MAVLink 1 packet
                        // (8 channels); those go unchanged.
                        const uint16_t rssiChannelValue = static_cast<uint16_t>(
                            1000 + static_cast<uint16_t>(s_mavlink_radio_status_link_quality) * 10);
                        mavlinkParserIn.setRCChannelValue(16, rssiChannelValue);
                    }
#endif

#ifdef UART_MSP_OSD
                    if ( mavlink2MspRcEnabled )
                    {
                        uint16_t ch[MSP_RC_CHANNELS_COUNT];
                        for ( int k = 0; k < MSP_RC_CHANNELS_COUNT; k++ )
                        {
                            ch[k] = mavlinkParserIn.getRCChannelValue( k + 1 );
                        }
                        g_msp.setRCChannels(ch);
                    }
#endif                

                    if ( s_ground2air_config_packet2.misc.cameraStopChannel != 0 )
                    {
                        s_camera_stopped_requested =
                            mavlinkParserIn.getRCChannelValue( s_ground2air_config_packet2.misc.cameraStopChannel ) > 1700;
                    }
                    else
                    {
                        s_camera_stopped_requested = false;
                    }
                }

#ifdef UART_MAVLINK
                if ( !filtering )
                {
                    // bytes go out unchanged with the payload; counted for the RC statistics
                    if ( isRcPacket && arrivedNow )
                    {
                        rc_packet_count++;
                    }
                }
                else if ( !isRcPacket || arrivedNow )
                {
                    const size_t packetLength = static_cast<size_t>(mavlinkParserIn.getPacketLength());
                    if ( packetLength <= uartRoom )
                    {
                        uartRoom -= packetLength;
                        if ( isRcPacket )
                        {
                            rc_packet_count++;
                        }
                        mavlinkParserIn.movePacketToOutput();
                    }
                }
#endif
            }

            if ( !mavlinkParserIn.hasUnparsedBytes() )
            {
                break;
            }
            mavlinkParserIn.continueParsing();
        }
    }

#ifdef UART_MAVLINK
    bool mavlink_payload_queued;
    if ( filtering )
    {
        mavlink_payload_queued = mavlink_write_parser_output() && writeOk;
        // The UART holds whole packets only, so RADIO_STATUS can follow them directly.
        if ( radio_status_due && uartRoom >= MAVLINK_RADIO_STATUS_FRAME_SIZE )
        {
            send_mavlink_radio_status(uartRoom);
        }
    }
    else
    {
        mavlink_payload_queued = uartRoom >= static_cast<size_t>(s) &&
            uart_write_bytes(UART_MAVLINK, payload, s) == s;
    }

    if (!mavlink2MspRcEnabled && mavlink_payload_queued)
    {
        for (int i = 0; i < rc_packet_count; i++)
        {
            recordAirRcCommandSent();
        }
    }
#endif

    xSemaphoreGive(s_serial_mux);
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR void send_air2ground_video_packet(bool last)
{
    s_stats.video_data += s_video_frame_data_size;

    uint32_t size;
    uint8_t* packet_data = s_fec_encoder.get_encode_packet_data(true, &size);

    if(!packet_data)
    {
        LOG("no data buf!\n");
    }

    Air2Ground_Video_Packet& packet = *(Air2Ground_Video_Packet*)packet_data;
    packet.type = Air2Ground_Header::Type::Video;
    packet.resolution = s_ground2air_config_packet.camera.resolution;
    packet.frame_index = s_video_frame_index;
    packet.part_index = s_video_part_index;
    packet.last_part = last ? 1 : 0;
    packet.size = s_video_frame_data_size + sizeof(Air2Ground_Video_Packet);
    packet.pong = s_ground2air_config_packet.ping;
    packet.version = PACKET_VERSION;
    packet.airDeviceId = s_air_device_id;
    packet.gsDeviceId = s_connected_gs_device_id;
    packet.crc = 0;
    packet.crc = crc8(0, &packet, sizeof(Air2Ground_Video_Packet));
    if (!s_fec_encoder.flush_encode_packet(true))
    {
        LOG("Fec codec busy\n");
        s_stats.wlan_error_count++;
#ifdef PROFILE_CAMERA_DATA    
        s_profiler.toggle(PF_CAMERA_FEC_OVF);
#endif
    }
}

#ifdef UART_MAVLINK
//=============================================================================================
//=============================================================================================
//this currently called every frame: 50...11 fps
//30 fps: 30 * 128 = 3840 bytes/sec or 38400 baud
//11 fps: 11 * 128 - 1408 = 14080 baud
//todo: increase max mavlink payload size to AIR2GROUD_MIN_MTU-sizeof(Ait2Ground_Header). 
//With 128 bytes we can not push 115200 mavlink stream currently.
//also UART RX ring buffer of 512 can not handle 115200 at 11 fps
IRAM_ATTR void send_air2ground_data_packet()
{
    int avail = MAX_TELEMETRY_PAYLOAD_SIZE - s_mavlinkOutBufferCount;
    if ( avail > 0 )
    {
        size_t rs = 0;
        ESP_ERROR_CHECK( uart_get_buffered_data_len(UART_MAVLINK, &rs) );
        if ( rs > avail ) rs = avail;

        if ( rs > 0 )
        {
            int len = uart_read_bytes(UART_MAVLINK, &(s_mavlink_out_buffer[s_mavlinkOutBufferCount]),rs, 0);
            if ( len < 0 )
            {
                LOG("MAVLNK COM error\n");
            }
            else
            {
                s_mavlinkOutBufferCount += len;
            }
        }
    }

    if ( s_mavlinkOutBufferCount < MAX_TELEMETRY_PAYLOAD_SIZE ) return; //todo: or agregationtime

    uint32_t size;
    uint8_t* packet_data = s_fec_encoder.get_encode_packet_data(true, &size);
    if(!packet_data)
    {
        LOG("no data buf!\n");
        return;
    }

    Air2Ground_Data_Packet& packet = *(Air2Ground_Data_Packet*)packet_data;
    packet.type = Air2Ground_Header::Type::Telemetry;
    packet.size = s_mavlinkOutBufferCount + sizeof(Air2Ground_Data_Packet);
    packet.pong = s_ground2air_config_packet.ping;
    packet.version = PACKET_VERSION;
    packet.airDeviceId = s_air_device_id;
    packet.gsDeviceId = s_connected_gs_device_id;
    packet.crc = 0;
    packet.crc = crc8(0, &packet, sizeof(Air2Ground_Data_Packet));

    memcpy( packet_data + sizeof(Air2Ground_Data_Packet), s_mavlink_out_buffer, s_mavlinkOutBufferCount );

    if (!s_fec_encoder.flush_encode_packet(true))
    {
        LOG("Fec codec busy\n");
        s_stats.wlan_error_count++;
#ifdef PROFILE_CAMERA_DATA
        s_profiler.toggle(PF_CAMERA_FEC_OVF);
#endif
    }
    else
    {
        s_stats.out_telemetry_data += s_mavlinkOutBufferCount;
        s_mavlinkOutBufferCount = 0;
    }
}
#endif

//=============================================================================================
//=============================================================================================
__attribute__((optimize("Os")))
IRAM_ATTR uint16_t encodeOSDData(uint8_t* buffer)
{
	//RLE encoding
    //we hope that OSD content is sparse, and encoded data will fit into MAX_OSD_PAYLOAD_SIZE
	//no more than MAX_OSD_PAYLOAD_SIZE bytes output

	//0 and 255 are special symbols
	//255 [char_low] - font bank switch
	//0 [flags:2,count:6] [char_low] - font bank switch, blink switch and character repeat
    //original 0 is sent as 32
    //original 0xff, 0x100 and 0x1ff are forcibly sent inside command 0

	uint8_t osdPos_y = 0;
	uint8_t osdPos_x = 0;

    int bytesCount = 0;

    bool highBank = false;

    while (bytesCount < (MAX_OSD_PAYLOAD_SIZE - 3 - 2) ) 
    {
        uint16_t lastChar;
        int count = 0;

        while ( true )
        {
            uint16_t c = g_osd.getChar( osdPos_y, osdPos_x );
            if (c == 0) c = 32;

            if (count == 0)
            {
                lastChar = c;
            }
            else if ((lastChar != c) || (count == 127))
            {
                break;
            }

            count++;

            osdPos_x++;
            if (osdPos_x == OSD_COLS)
            {
                osdPos_x = 0;
                osdPos_y++;
                if (osdPos_y == OSD_ROWS)
                {
                    break;
                }
            }
        }

        uint8_t cmd = 0;
        uint8_t lastCharLow = (uint8_t)(lastChar & 0xff);

        bool highBank1 = lastChar > 255;
        if (highBank1 != highBank)
        {
            cmd |= 128;//switch bank attr
            highBank = highBank1;
        }

        if (count == 1 && cmd == 128)
        {
            *buffer++ = 255;  //short command for bank switch with char following
            *buffer++ = lastCharLow;
            bytesCount += 2;
        }
        else if ((count > 2) || (cmd != 0) || (lastCharLow == 0xff) || (lastCharLow == 0))
        {
            cmd |= count;  //long command for bank switch and symbol repeat
            *buffer++ = 0;
            *buffer++ = cmd;
            *buffer++ = lastCharLow;
            bytesCount += 3;
        }
        else if (count == 2)  //cmd == 0 here
        {
            *buffer++ = lastCharLow;
            *buffer++ = lastCharLow;
            bytesCount += 2;
        }
        else  //count = 1
        {
            *buffer++ = lastCharLow;
            bytesCount++;
        }

        if (osdPos_y == OSD_ROWS)
        {
            break;
        }
    }
    *buffer++ = 0;  //command 0 with length=0 -> stop
    *buffer++ = 0;

    return bytesCount + 2;
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR void send_air2ground_osd_packet()
{
    uint32_t size;
    uint8_t* packet_data = s_fec_encoder.get_encode_packet_data(true, &size);

    if(!packet_data)
    {
        LOG("no data buf!\n");
        return ;
    }

    Air2Ground_OSD_Packet& packet = *(Air2Ground_OSD_Packet*)packet_data;

    uint16_t osd_enc_size = encodeOSDData(&packet.osd_enc_start);

    packet.type = Air2Ground_Header::Type::OSD;
    packet.size = sizeof(Air2Ground_OSD_Packet) - 1 + osd_enc_size;
    packet.pong = s_ground2air_config_packet.ping;
    packet.version = PACKET_VERSION;
    packet.airDeviceId = s_air_device_id;
    packet.gsDeviceId = s_connected_gs_device_id;
    packet.crc = 0;

#ifdef DVR_SUPPORT
    packet.stats.SDDetected = s_sd_initialized ? 1: 0;
    packet.stats.SDSlow = s_last_stats.sd_drops ? 1: 0;
    packet.stats.SDError = SDError ? 1: 0;
#else
    packet.stats.SDDetected = 0;
    packet.stats.SDSlow = 0;
    packet.stats.SDError = 0;
#endif    
    packet.stats.curr_wifi_rate = (uint8_t)s_wlan_rate;

    packet.stats.wifi_queue_min = s_min_wlan_outgoing_queue_usage_seen;
    packet.stats.wifi_queue_max = s_max_wlan_outgoing_queue_usage;
    packet.stats.air_record_state = is_air_recording() ? 1 : 0;

    packet.stats.wifi_ovf = 0;
    if ( s_wifi_ovf_time > 0 )
    {
        int64_t t = esp_timer_get_time();
        t -= s_wifi_ovf_time;
        if ( t < 1000000 )
        {
            packet.stats.wifi_ovf = 1;
        }
        else
        {
            s_wifi_ovf_time = 0;
        }
    }
    
    packet.stats.SDFreeSpaceGB16 = SDFreeSpaceGB16;
    packet.stats.SDTotalSpaceGB16 = SDTotalSpaceGB16;
    packet.stats.curr_quality = s_quality;

    packet.stats.temperature = (uint8_t)(s_camera_temperature + 0.5f);
    packet.stats.overheatTrottling = 0;

    if ( s_last_stats.RCPeriodMaxMS < 0 )
    {
        packet.stats.RCPeriodMax = 0;
    }
    else if ( s_last_stats.RCPeriodMaxMS == 0 )
    {
        packet.stats.RCPeriodMax = 1;
    }
    else if ( s_last_stats.RCPeriodMaxMS <= 100 )
    {
        packet.stats.RCPeriodMax = s_last_stats.RCPeriodMaxMS;
    }
    else 
    {
        //s_last_stats.RCPeriodMaxMS can not be > 1000
        //1000/10 + 101 < 255
        packet.stats.RCPeriodMax = s_last_stats.RCPeriodMaxMS / 10 + 101;   
    }

    packet.stats.isOV5640 = camera_is_ov5640() ? 1 : 0;
    packet.stats.isOV3660 = camera_is_ov3660() ? 1 : 0;
#if defined(CONFIG_IDF_TARGET_ESP32)
    packet.stats.isEsp32 = 1;
#else
    packet.stats.isEsp32 = 0;
#endif

    packet.stats.outPacketRate = s_last_stats.outPacketCounter;
    packet.stats.inPacketRate = s_last_stats.inPacketCounter;
    packet.stats.inRejectedPacketRate = s_last_stats.inRejectedPacketCounter;
    packet.stats.rssiDbm = s_last_stats.rssiDbm;
    packet.stats.noiseFloorDbm = s_last_stats.noiseFloorDbm;
    packet.stats.captureFPS = s_actual_capture_fps;
    packet.stats.cam_frame_size_min = s_last_stats.camera_frame_size_min;
    packet.stats.cam_frame_size_max = s_last_stats.camera_frame_size_max;
    packet.stats.cam_ovf_count = cam_ovf_count;
    packet.stats.inMavlinkRate = s_last_stats.in_telemetry_data;
    packet.stats.outMavlinkRate = s_last_stats.out_telemetry_data;

    packet.stats.suspended = s_camera_stopped != 0;

    packet.stats.hq_dvr_mode = isHQDVRMode() ? 1 : 0;

    packet.crc = crc8(0, &packet, sizeof(Air2Ground_OSD_Packet));

    if (!s_fec_encoder.flush_encode_packet(true))
    {
        LOG("Fec codec busy\n");
        s_stats.wlan_error_count++;
#ifdef PROFILE_CAMERA_DATA    
        s_profiler.toggle(PF_CAMERA_FEC_OVF);
#endif
    }
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR void send_air2ground_config_packet()
{
    uint32_t size;
    uint8_t* packet_data = s_fec_encoder.get_encode_packet_data(true, &size);
    if( !packet_data )
    {
        LOG("no data buf!\n");
        return;
    }

    Air2Ground_Config_Packet& packet = *(Air2Ground_Config_Packet*)packet_data;
    packet.type = Air2Ground_Header::Type::Config;
    packet.size = sizeof(Air2Ground_Config_Packet);
    packet.dataChannel = s_ground2air_config_packet.dataChannel;
    packet.camera = s_ground2air_config_packet.camera;
    packet.misc = s_ground2air_config_packet.misc;
    packet.version = PACKET_VERSION;
    packet.airDeviceId = s_air_device_id;
    packet.gsDeviceId = s_connected_gs_device_id;

    packet.crc = 0;
    packet.crc = crc8(0, &packet, sizeof(Air2Ground_Config_Packet));

    if (!s_fec_encoder.flush_encode_packet(true))
    {
        LOG("Fec codec busy\n");
        s_stats.wlan_error_count++;
#ifdef PROFILE_CAMERA_DATA    
        s_profiler.toggle(PF_CAMERA_FEC_OVF);
#endif
    }
}

constexpr size_t MAX_VIDEO_DATA_PAYLOAD_SIZE = AIR2GROUND_MAX_MTU - sizeof(Air2Ground_Video_Packet);

static const int WifiRateBandwidth[] = 
{
    2*1024*125, // 0 - RATE_B_2M_CCK,
    2*1024*125, // 1 - RATE_B_2M_CCK_S,
    5*1024*125, // 2 - RATE_B_5_5M_CCK,
    5*1024*125, // 3 - RATE_B_5_5M_CCK_S,
    11*1024*125, // 4 - RATE_B_11M_CCK,
    11*1024*125, // 5 - RATE_B_11M_CCK_S,

    6*1024*125, // 6 - RATE_G_6M_ODFM,
    9*1024*125, // 7 - RATE_G_9M_ODFM,
    12*1024*125, // 8 - RATE_G_12M_ODFM,
    18*1024*125, // 9 - RATE_G_18M_ODFM,
    24*1024*125,  // 10 - RATE_G_24M_ODFM,
    36*1024*125,  // 11 - RATE_G_36M_ODFM,
    48*1024*125,  // 12 - RATE_G_48M_ODFM,
    54*1024*125,  // 13 - RATE_G_54M_ODFM,

    6*1024*125, // 14 - RATE_N_6_5M_MCS0,
    7*1024*125, // 15 - RATE_N_7_2M_MCS0_S,
    13*1024*125, // 16 - RATE_N_13M_MCS1,
    14*1024*125, // 17 - RATE_N_14_4M_MCS1_S,
    19*1024*125, // 18 - RATE_N_19_5M_MCS2,
    21*1024*125, // 19 - RATE_N_21_7M_MCS2_S,
    26*1024*125, // 20 - RATE_N_26M_MCS3,
    28*1024*125, // 21 - RATE_N_28_9M_MCS3_S,
    39*1024*125, // 22 - RATE_N_39M_MCS4,
    43*1024*125, // 23 - RATE_N_43_3M_MCS4_S,
    52*1024*125, // 24 - RATE_N_52M_MCS5,
    57*1024*125, // 25 - RATE_N_57_8M_MCS5_S,
    58*1024*125, // 26 - RATE_N_58M_MCS6,
    65*1024*125, // 27 - RATE_N_65M_MCS6_S,
    65*1024*125, // 28 - RATE_N_65M_MCS7,
    72*1024*125 // 29 - RATE_N_72M_MCS7_S,
};


IRAM_ATTR int getBandwidthForRate(WIFI_Rate rate)
{
    return WifiRateBandwidth[(int)rate];
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR int calculateAdaptiveQualityValue()
{
    int quality1 = (int)(8 + (63-8) * ( 1 - s_quality_framesize_K1 * s_quality_framesize_K2 * s_quality_framesize_K3));
    if ( quality1 < 8) quality1 = 8;
    if ( quality1 > 63) quality1 = 63;

    //recode due to non-linear frame size changes depending on quality
    //from 8 to 19 frame size decreases by half, from 20 to 63 frame size decreases by half
    //y=(x-8)^2.3/185 + 8
    static const uint8_t recode[64-8] = { 8, 8, 8, 8, 8, 8, 8, 8, 9, 9, 9, 9, 10, 10, 10, 11, 11, 12, 12, 13, 13, 14, 15, 15, 16, 17, 18, 19, 20, 20, 21, 23, 24, 25, 26, 27, 29, 30, 31, 33, 34, 36, 37, 39, 41, 42, 44, 46, 48, 50, 52, 54, 56, 58, 60, 63};

    return recode[quality1-8];
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR bool isHQDVRMode()
{
#ifdef BOARD_ESP32C5
    return false;
#else        
    return s_ground2air_config_packet2.camera.resolution == Resolution::HD;
#endif    
}

//=============================================================================================
//=============================================================================================
__attribute__((optimize("Os")))
IRAM_ATTR void recalculateFrameSizeQualityK(int video_full_frame_size)
{
    if ( video_full_frame_size > s_max_frame_size )
    {
        s_max_frame_size = video_full_frame_size;
    }
    if ( video_full_frame_size == 0 ) return;

    int fps = s_actual_capture_fps_expected > 1 ? s_actual_capture_fps_expected : 10;
    if (s_actual_capture_fps_expected < 15 ) s_actual_capture_fps_expected++;  //under low FPS mesaurements fluctuate. Enforce lower estimation.

    //K1 - wifi bandwidth
    //data rate available with current wifi rate
    int rateBandwidth = getBandwidthForRate(s_wlan_rate);

    rateBandwidth = rateBandwidth * 5 / 10;  //assume only  50% of theoretical maximum bandwidth is available in practice

#ifdef BOARD_XIAOS3SENSE        
    //2.9MB/sec is practical maximum limit which works
    if ( rateBandwidth > 2900*1024 ) rateBandwidth = 2900*1024;
#elif defined(BOARD_ESP32C5)
    //limit by 10.0MB/sec otherwise whole system is overloaded
    if ( rateBandwidth > 10000*1024 ) rateBandwidth = 10000*1024;
#else
    //2.3MB/sec is practical maximum limit which works
    if ( rateBandwidth > 2300*1024 ) rateBandwidth = 2300*1024;
#endif

    //decrease available data rate using FEC codec parameters
    int FECbandwidth = rateBandwidth * s_ground2air_config_packet.dataChannel.fec_codec_k / s_ground2air_config_packet.dataChannel.fec_codec_n;

    if ( is_air_recording() )
    {
#if defined(BOARD_XIAOS3SENSE)
        if ( FECbandwidth > MAX_SD_WRITE_SPEED_ESP32S3 ) FECbandwidth = MAX_SD_WRITE_SPEED_ESP32S3;
#elif defined(BOARD_ESP32C5)
        if ( FECbandwidth > MAX_SD_WRITE_SPEED_ESP32C5 ) FECbandwidth = MAX_SD_WRITE_SPEED_ESP32C5;
#else
        if ( FECbandwidth > MAX_SD_WRITE_SPEED_ESP32 ) FECbandwidth = MAX_SD_WRITE_SPEED_ESP32;
#endif
    }

    if ( isHQDVRMode() )
    {
#ifdef BOARD_XIAOS3SENSE
        FECbandwidth  = MAX_SD_WRITE_SPEED_ESP32S3;
#elif defined(BOARD_ESP32C5)
        FECbandwidth  = MAX_SD_WRITE_SPEED_ESP32C5;
#else
        FECbandwidth  = MAX_SD_WRITE_SPEED_ESP32;
#endif
    }
    
    int frameSize = FECbandwidth / fps;
    if ( frameSize < 1 ) frameSize = 1;

    float k = frameSize * 1.0f / video_full_frame_size;
    if ( k > 1.1f ) k = 1.1f;

    s_quality_framesize_K1 = s_quality_framesize_K1 * k;
    if ( s_quality_framesize_K1 < 0.05f ) s_quality_framesize_K1 = 0.05f;
    if ( s_quality_framesize_K1 > 1.0f ) s_quality_framesize_K1 = 1.0f;


    //k2 - max frame size which do not overload wifi output queue
    //wifi output queue should have space to hold frame data and fec data
    int safe_frame_size = getWlanOutgoingQueueCapacity() * s_ground2air_config_packet.dataChannel.fec_codec_k / s_ground2air_config_packet.dataChannel.fec_codec_n;
    //queue is emptied by tx thread constantly so we can assume virtually "larger buffer"
    safe_frame_size += FECbandwidth / fps; 
    safe_frame_size = safe_frame_size * 7 / 10;  //assume next frame can suddenly increase is size by 30%
    if ( video_full_frame_size > safe_frame_size )
    {
        s_quality_framesize_K2 -= (video_full_frame_size - safe_frame_size) / 100000.0f;// * 30 / fps;
    }
    else
    {
        s_quality_framesize_K2 += ( safe_frame_size - video_full_frame_size ) / 1000000.0f;// * 30 / fps;
    }
    if ( s_quality_framesize_K2 < 0.05f ) s_quality_framesize_K2 = 0.05f;
    if ( s_quality_framesize_K2 > 1.0f ) s_quality_framesize_K2 = 1.0f;


    /*
    s_quality_framesize_K2 = s_quality_framesize_K2 * safe_frame_size * 1.0f / video_full_frame_size;
    if ( s_quality_framesize_K2 < 0.05f ) s_quality_framesize_K2 = 0.05f;
    if ( s_quality_framesize_K2 > 1.0f ) s_quality_framesize_K2 = 1.0f;
    */

    if ( isHQDVRMode() )
    {
        s_quality_framesize_K2 = 1;
    }

    //K3 - wifi queue
    if ( (s_stats.wlan_error_count > 0) || (s_fec_spin_count > 0) || (s_fec_wlan_error_count > 0))
    {
        s_quality_framesize_K3 = 0; //we overloaded wifi buffer. drop quality immediatelly, we do not want to loose more frames
    }

    int min_wlan_outgoing_queue_usage_frame = getMinWlanOutgoingQueueUsageFrame(); //get the minimum wifi queue usage while sending frame

    //keep max wifi out queue usage below 80%
    //keep min wifi out queue usage in range 0...10%
    int max_wlan_outgoing_queue_usage_frame = getMaxWlanOutgoingQueueUsageFrame(); //get the maximum wifi queue usage while sending frame 
    if ( min_wlan_outgoing_queue_usage_frame > 10 )
    {
        s_quality_framesize_K3 -= (min_wlan_outgoing_queue_usage_frame - 10) / 100.0f;
        //make sure quality is dropped at least by 1 point
        while ( s_quality_framesize_K3 > 0 )
        {
            int quality1 = calculateAdaptiveQualityValue();
            if ( quality1 > s_quality ) break;
            s_quality_framesize_K3 -= 0.01;
        }
    }
    else if ( max_wlan_outgoing_queue_usage_frame > 80 )
    {
        s_quality_framesize_K3 -= (max_wlan_outgoing_queue_usage_frame - 60) / 100.0f;
    }
    else 
    {
        s_quality_framesize_K3 += ( 40 - max_wlan_outgoing_queue_usage_frame ) / 10000.0f;
    }
    if ( s_quality_framesize_K3 < 0) s_quality_framesize_K3 = 0;
    else if ( s_quality_framesize_K3 > 1) s_quality_framesize_K3 = 1;

    if ( isHQDVRMode() )
    {
        s_quality_framesize_K3 = 1;
    }
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR void applyAdaptiveQuality()
{
    if ( s_ground2air_config_packet.camera.quality != 0 ) return;

    int quality1 = calculateAdaptiveQualityValue();

    if (s_quality != quality1)
    {
        s_quality = quality1;
#ifdef USE_MOCK_CAMERA
        sensor_t* s = mock_camera_sensor_get();
#else
        sensor_t* s = esp_camera_sensor_get();
#endif
        s->set_quality(s, s_quality);

        int sharpness1 = s_ground2air_config_packet.camera.sharpness;

        if ( s_quality > 50 ) sharpness1 = -2; 
        else if ( s_quality > 45 ) sharpness1 = -1;
        else if ( s_quality > 40 ) sharpness1 = 0;

        if ( s_ground2air_config_packet.camera.sharpness < sharpness1 ) sharpness1 = s_ground2air_config_packet.camera.sharpness;

        if (s_sharpness != sharpness1 )
        {
            s->set_sharpness(s, sharpness1);
            s_sharpness = sharpness1;
        }
    }
}

/* 
'bool last' does not mark last JPEG block reliably.

ov2640: if VSYNC interrupt occurs near the end of the last block, we receive another 1Kb block of garbage.
Note that ov2460 sends up zero bytes after FF D9 till 16 byte boundary, then a garbage to the end of the block, 
so if we receive extra block, the end of proper 'last' block is filled by zeros after FF D9

ov5640: we always receive up to 3 more zero 1kb blocks (uncertain: can we receive +7 blocks if VSYNK interrupt occurs at the end of 4th block?)
The end of proper 'last' block is filled by zeros after FF D9 (up to 1 kb)

There are two problems:
1) As we may receive garbage block, searching for the end marker in garbage may lead to incorrect JPEG size calculation and inclusion of garbage bytes 
  (possibly with misleading JPEG markers) in the stream.
2) with 0v5640 we waste bandwidth for 1..3 1kb blocks, it's 10% video bandwidth wasted!

Proper solution - jpeg chunks parsing - is possible but waste of CPU resources, because jpeg has to be processed byte-by-byte.

We apply very fast workaround instead.

We always zero first 16 bytes in the DMA buffer after processing.

ov2640: instead of receiving garbage block, we receive block with 16 zeros at start. This way we know that the whole buffer has to be skipped; 
jpeg is terminated already in the previous block. We waste only few bytes at the end of the block, which are filled by zeros.

ov5640: we are able to finish frame at the first completely zero block,
and even on the block wich has 16 zeros at end
*/

//=============================================================================================
//=============================================================================================
// Returns the sample index of the first entropy-coded byte (after the SOS segment) of the
// JPEG frame that starts with FF D8 at src, walking the header segments by their length
// fields; count samples are stride bytes apart. Returns 0 when the header does not end
// within these samples or is malformed, so the caller searches from the frame start.
// FF D9 is the end marker only in the entropy-coded data, where every data 0xFF is
// stuffed as FF 00; the header's DQT tables contain raw FF D9 at low quality, and a
// search from the frame start cut such frames to ~79 bytes and dropped the real frame.
// (ESP32-C5 finds the frame end in cam_hal.c, which skips the header the same way.)
#if !defined(BOARD_ESP32C5)
static IRAM_ATTR size_t find_jpeg_scan_start(const uint8_t* src, size_t count, size_t stride)
{
    size_t i = 2; //after FF D8
    while (i + 3 < count)
    {
        if (src[i * stride] != 0xFF)
        {
            return 0;
        }
        const uint8_t marker = src[(i + 1) * stride];
        if (marker == 0xFF)
        {
            i++; //fill byte
            continue;
        }
        if ((marker == 0xD8) || (marker == 0x01) || ((marker >= 0xD0) && (marker <= 0xD7)))
        {
            i += 2; //marker without a length field
            continue;
        }
        if ((marker == 0x00) || (marker == 0xD9))
        {
            return 0;
        }
        const size_t length = ((size_t)src[(i + 2) * stride] << 8) | src[(i + 3) * stride];
        if (length < 2)
        {
            return 0;
        }
        i += 2 + length;
        if (marker == 0xDA)
        {
            return i < count ? i : 0;
        }
    }
    return 0;
}
#endif

//=============================================================================================
//=============================================================================================
IRAM_ATTR size_t camera_data_available(void * cam_obj,const uint8_t* data, size_t count, bool last)
{
    if ( !s_initialized ) return count;

#ifdef PROFILE_CAMERA_DATA    
    s_profiler.set(PF_CAMERA_DATA, 1);
#endif

    size_t stride = ((cam_obj_t *)cam_obj)->dma_bytes_per_item;

    if ( getOVFFlagAndReset() )
    {
#ifdef PROFILE_CAMERA_DATA    
        s_profiler.toggle(PF_CAMERA_OVF);
#endif
        s_quality_framesize_K3 = 0.05;
        cam_ovf_count++;
        s_stats.video_frames_expected++;
        applyAdaptiveQuality();
#ifdef DVR_SUPPORT
        //The driver has given up the picture without an end, so the next one is appended to it here. Not in the file.
        abandon_sd_picture();
#endif
    }

    if (data == nullptr) //start frame
    {
        if (  !s_video_frame_started )
        {
            //limit fps
            int64_t n = esp_timer_get_time();
            int64_t send_dt = n - s_video_last_sent_tp;
            if (send_dt >= s_video_target_frame_dt)
            {
                s_video_last_sent_tp = n;

                s_video_frame_started = true;

                s_video_frame_data_size = 0;
                s_video_part_index = 0;

                s_video_full_frame_size = 0;
                
                s_lastByte_ff = false;
            }

            if ( !isHQDVRMode() || (s_wlan_outgoing_queue_usage < 5))
            {
                s_encoder_output_ovf_flag = false;
            }
        }
    }
    else 
    {
        s_fec_encoder.lock();

#if defined(USE_MOCK_CAMERA) || defined(BOARD_XIAOS3SENSE) || defined(BOARD_ESP32C5)
        //sample offset: 0, stride: 1
        const uint8_t* src = (const uint8_t*)data;
#elif defined(BOARD_ESP32CAM)
        //ESP32 - sample offset: 2, stride: 4
        const uint8_t* src = (const uint8_t*)data + 2;  // jump to the sample1 of DMA element
#endif
        uint8_t* clrSrc = (uint8_t*)src;

        if ( s_video_frame_started && (s_video_full_frame_size == 0) )
        {
            //the driver of the C5 sends the 0xff alone when the 0xd8, which it has seen, is in the next block
            if (src[0] != 0xff || ((count > stride) && (src[stride] != 0xd8)))
            {
                //broken frame data, no start marker
                //we probably missed the start of the frame. Have to skip it.
                cam_ovf_count++; 
                s_stats.video_frames_expected++;
                s_video_frame_started = false;
            }
            else
            {
#ifdef DVR_SUPPORT
                s_sd_record_current_frame = begin_sd_picture();
#endif
            }
        }

        if (s_video_frame_started)
        {
            count /= stride;

//do not perform additional frame end check on C5. Frame boundary is precise on C5.
#if !defined(BOARD_ESP32C5)

            //check if we missed last block due to VSYNK near the end of prev (last) block
            // if block starts with 16 zero bytes - it is either not filled at all (ov2640)
            //or is fully filled with zeros(ov5640)
            const uint8_t* src1 = src;
            int i;
            for ( i = 0; i < 16; i++ )
            {
                if ( *src1 != 0 ) break;
                src1 += stride;
            }
            
            if ( i == 16 ) 
            {
                //we missed last block, this is next block after last
                //the whole block should be skipped
                last = true;
                count = 0;
            }
            else 
            {
#if defined(BOARD_XIAOS3SENSE)
                //ov5640: check if 16 bytes at the end of the block are zero
                const uint32_t* pTail = (const uint32_t*)(&(src[count - 16]));
                if ( (pTail[0] == 0 ) && ( pTail[1] == 0 ) && ( pTail[2] == 0 ) && ( pTail[3] == 0 ) )
                {
                    //zeros at the end - block has to contain end marker
                    last = true;
                }
#endif

                if (last) //find the end marker for JPEG. Data after that can be discarded
                {
                    //edge case - 0xFF at the end of prev block, 0xD9 on the start of this
                    if ( s_lastByte_ff && (*src == 0xD9))
                    {
                        count = 1;
                    }
                    else
                    {
                        //search from the start of the block
                        //tail of the block can contain end markers in garbage
                        //A block that also holds the frame start is searched only after the
                        //JPEG header: its DQT tables contain FF D9 at low quality (see
                        //find_jpeg_scan_start).
                        const uint8_t* dptr = src;
                        if (s_video_full_frame_size == 0)
                        {
                            dptr = src + find_jpeg_scan_start(src, count, stride) * stride;
                        }
                        const uint8_t* dptrEnd = src + (count - 2) * stride;
                        while (dptr <= dptrEnd)
                        {
                            if (dptr[0] == 0xFF && dptr[stride] == 0xD9)
                            {
                                count = (dptr - src) / stride + 2; //to include the 0xFFD9
                                if ((count & 0x1FF) == 0)
                                    count += 1; 
                                if ((count % 100) == 0)
                                    count += 1;
                                break;
                            }
                            dptr += stride;
                        }
                    }
                }
            }
#endif //BOARD_ESP32C5

            s_lastByte_ff = count > 0 ? src[count-1] == 0xFF : false;
            while (count > 0)
            {
                //fill the buffer
                uint32_t current_packet_size;
                uint8_t* packet_data = s_fec_encoder.get_encode_packet_data(true, &current_packet_size);
                uint8_t* start_ptr = packet_data + sizeof(Air2Ground_Video_Packet) + s_video_frame_data_size;
                uint8_t* ptr = start_ptr;
                size_t c = std::min((size_t)( current_packet_size - sizeof(Air2Ground_Video_Packet) - s_video_frame_data_size), count);

                count -= c;
                s_video_frame_data_size += c;
                s_video_full_frame_size += c;

#ifdef PROFILE_CAMERA_DATA    
                s_profiler.set(PF_CAMERA_DATA_SIZE, s_video_full_frame_size / 1024);
#endif

#if defined(USE_MOCK_CAMERA) || defined(BOARD_XIAOS3SENSE) || defined(BOARD_ESP32C5)
                //ESP32S3 - sample offset: 0, stride: 1
                memcpy( ptr, src, c);
                src += c;
#elif defined(BOARD_ESP32CAM)
                //ESP32 - sample offset: 2, stride: 4
                size_t c8 = c >> 3;
                
                for (size_t i = c8; i > 0; i--)
                {
                    const uint8_t* src1  = src + 3*4;
                    uint32_t temp;

                    temp = *src1; 
                    src1 -= 4;

                    temp = (temp << 8) | *src1;
                    src1 -= 4;

                    temp = (temp << 8) | *src1;
                    src1 -= 4;

                    temp = (temp << 8) | *src1;

                    *(uint32_t*)ptr = temp;
                    ptr += 4;

                    src1  = src + 7*4;

                    temp = *src1;
                    src1 -= 4;

                    temp = (temp << 8) | *src1;
                    src1 -= 4;

                    temp = (temp << 8) | *src1;
                    src1 -= 4;

                    temp = (temp << 8) | *src1;
                    
                    src += 8*4;

                    *(uint32_t*)ptr = temp;
                    ptr+=4;

                    /*
                    *ptr++ = *src; src += stride;
                    *ptr++ = *src; src += stride;
                    *ptr++ = *src; src += stride;
                    *ptr++ = *src; src += stride;
                    *ptr++ = *src; src += stride;
                    *ptr++ = *src; src += stride;
                    *ptr++ = *src; src += stride;
                    *ptr++ = *src; src += stride;
                    */
                }
                for (size_t i = c - (c8 << 3); i > 0; i--)
                {
                    *ptr++ = *src; src += stride;
                }
#endif

                if (s_video_frame_data_size == ( current_packet_size - sizeof(Air2Ground_Video_Packet)) ) 
                {
                    //LOG("Flush: %d %d\n", s_video_frame_index, s_video_frame_data_size);
                    //if wifi send queue was overloaded, do not send frame data till the end of the frame. 
                    //Frame is lost anyway. 
                    //Let fec_encoder and wifi to send leftover and start with emtpy queues at the next camera frame.
                    if (!s_encoder_output_ovf_flag)
                    { 
                        send_air2ground_video_packet(false);
                    }
                    s_video_frame_data_size = 0;
                    s_video_part_index++;
                }

                //LOG("Add: %d %d %d %d\n", s_video_frame_index, s_video_part_index, count, s_video_frame_data_size);

#ifdef DVR_SUPPORT
                if (s_sd_record_current_frame)
                {
#ifdef TEST_AVI_FRAMES
                    if ( s_video_full_frame_size == c )
                    {
                        s_framesCounter++;
                        start_ptr[14] = s_framesCounter & 0xff;
                        start_ptr[15] = s_framesCounter >> 8;
                    }
#endif            
                    send_to_sd(SdPiece::Data, start_ptr, c);
                }
#endif
            }  //while count>0
        }  //s_frame_started

        //////////////////

        if (last)  //note: can occur multiple times during frame on esp32 snd esp32s3
        {
            //end of frame - send leftover
            if ( s_video_frame_started )
            {
                s_video_frame_started = false;

#ifdef DVR_SUPPORT
                //before the camera settings below may ask for a new file: this picture still belongs to the old one
                if (s_sd_record_current_frame)
                {
                    send_to_sd(SdPiece::End, nullptr, 0);
                    s_sd_record_current_frame = false;
                    s_sd_picture_open = false;
                }
#endif

                s_stats.video_frames++;
                s_stats.video_frames_expected++;

                //LOG("Finish: %d %d\n", s_video_frame_index, s_video_frame_data_size);
                if ((s_video_frame_data_size > 0) && !s_encoder_output_ovf_flag) //left over
                {
                    send_air2ground_video_packet(true);
                }

                if ( s_video_full_frame_size  < 2000)
                {
                    //probably broken frame - too small
                    cam_ovf_count++;
                    s_stats.video_frames_expected++;
                }

                //end of frame - stats, camera settings, osd, mavlink
                if ( s_video_full_frame_size > 0)
                {
                    if ( (s_stats.camera_frame_size_min == 0) || (s_stats.camera_frame_size_min > s_video_full_frame_size) )
                    {
                        s_stats.camera_frame_size_min = s_video_full_frame_size;
                    } 

                    if ( s_stats.camera_frame_size_max < s_video_full_frame_size )
                    {
                        s_stats.camera_frame_size_max = s_video_full_frame_size;
                    } 

                    recalculateFrameSizeQualityK(s_video_full_frame_size);
                    applyAdaptiveQuality();
#ifdef PROFILE_CAMERA_DATA    
                    s_profiler.set(PF_CAMERA_FRAME_QUALITY, s_quality);
#endif
                    s_stats.fec_spin_count += s_fec_spin_count;
                    s_fec_spin_count = 0;
#ifdef PROFILE_CAMERA_DATA    
                    s_profiler.set(PF_CAMERA_DATA_SIZE, 0);
#endif
                    const bool forceCameraSettings = s_force_camera_settings_requested;
                    s_force_camera_settings_requested = false;
                    handle_ground2air_config_packetEx2(forceCameraSettings);

                    if ( !g_osd.isLocked() && (g_osd.isChanged() || (s_osdUpdateCounter == 15)) )
                    {
                        send_air2ground_osd_packet();
                        s_osdUpdateCounter = 0;
                    }
                    else
                    {
                        s_osdUpdateCounter++;
                    }

#ifdef UART_MAVLINK
                    send_air2ground_data_packet();
#endif

                    int64_t dt = millis() - s_last_config_packet_tp;
                    if ( dt > 500 ) 
                    {
                        s_last_config_packet_tp = millis();
                        send_air2ground_config_packet();
                    }

                }

                s_video_frame_index++;
            }
        }

//do no clear mock camera data
//do not clear buffer on C5. Frame detection is different onf C5.
#if !defined(USE_MOCK_CAMERA) && !defined(BOARD_ESP32C5)
        //zero start of the DMA block
        for ( int i = 0; i < 16; i++ )
        {
            *clrSrc = 0;
            clrSrc += stride;
        }
#endif
        s_fec_encoder.unlock();
    }

#ifdef PROFILE_CAMERA_DATA    
    s_profiler.set(PF_CAMERA_DATA, 0);
#endif

    return count;
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR static void parlio_data_callback(bool active)
{
#ifdef PROFILE_CAMERA_DATA
    s_profiler.set(PF_PARLIO_DATA, active ? 1 : 0);
#endif
}

//=============================================================================================
//=============================================================================================
IRAM_ATTR static void camera_event_callback(int eventType, int64_t timestamp)
{
#ifdef PROFILE_CAMERA_DATA
    s_profiler.toggle(PF_CAM_EVENT_DMA_EOF + eventType, timestamp);
#endif
}

//=============================================================================================
//=============================================================================================
// Blinks one Morse-code symbol and leaves a one-unit gap before the next symbol.
static void blink_status_led_morse_symbol(uint32_t duration_ms)
{
    static constexpr uint32_t MORSE_UNIT_MS = 150;

    set_status_led(true);
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    set_status_led(false);
    vTaskDelay(pdMS_TO_TICKS(MORSE_UNIT_MS));
}

//=============================================================================================
//=============================================================================================
// Blinks the SOS distress signal three times to indicate that camera initialization failed.
static void blink_camera_init_failure_sos()
{
    static constexpr uint32_t MORSE_UNIT_MS = 150;
    static constexpr uint32_t MORSE_DOT_MS = MORSE_UNIT_MS;
    static constexpr uint32_t MORSE_DASH_MS = MORSE_UNIT_MS * 3;

    for (int repeat = 0; repeat < 3; ++repeat)
    {
        for (int symbol = 0; symbol < 3; ++symbol)
        {
            blink_status_led_morse_symbol(MORSE_DOT_MS);
        }
        vTaskDelay(pdMS_TO_TICKS(MORSE_UNIT_MS * 2));

        for (int symbol = 0; symbol < 3; ++symbol)
        {
            blink_status_led_morse_symbol(MORSE_DASH_MS);
        }
        vTaskDelay(pdMS_TO_TICKS(MORSE_UNIT_MS * 2));

        for (int symbol = 0; symbol < 3; ++symbol)
        {
            blink_status_led_morse_symbol(MORSE_DOT_MS);
        }

        if (repeat < 2)
        {
            vTaskDelay(pdMS_TO_TICKS(MORSE_UNIT_MS * 6));
        }
    }
}

//=============================================================================================
//=============================================================================================
// Initializes the camera and reboots after signaling SOS if initialization fails.
static void init_camera()
{
    printf("Init camera...\n");

    camera_config_t config = {
        .pin_pwdn = PWDN_GPIO_NUM,
        .pin_reset = RESET_GPIO_NUM,
        .pin_xclk = XCLK_GPIO_NUM,
        .pin_sccb_sda = SIOD_GPIO_NUM,
        .pin_sccb_scl = SIOC_GPIO_NUM,
        .pin_d7 = Y9_GPIO_NUM,
        .pin_d6 = Y8_GPIO_NUM,
        .pin_d5 = Y7_GPIO_NUM,
        .pin_d4 = Y6_GPIO_NUM,
        .pin_d3 = Y5_GPIO_NUM,
        .pin_d2 = Y4_GPIO_NUM,
        .pin_d1 = Y3_GPIO_NUM,
        .pin_d0 = Y2_GPIO_NUM,
        .pin_vsync = VSYNC_GPIO_NUM,
        .pin_href = HREF_GPIO_NUM,
        .pin_pclk = PCLK_GPIO_NUM,
        // Use 12 MHz until SCCB probing identifies the sensor. The camera driver
        // switches to the matching sensor-specific XCLK before capture starts.
        .xclk_freq_hz = 12000000,
        .ov2640_xclk_freq_hz = 12000000,
#if defined(BOARD_ESP32C5)
        .ov3660_xclk_hz = 24000000,
        .ov5640_xclk_hz = 24000000,
#else
        .ov3660_xclk_hz = 20000000,
        .ov5640_xclk_hz = 20000000,
#endif
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        .frame_size = FRAMESIZE_SVGA,
        .jpeg_quality = 63,  //start from lowest quality to decrease pressure at startup
        .fb_count = 2,
        .fb_location = CAMERA_FB_IN_DRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
        .sccb_i2c_port = I2C_NUM_0,
        .data_available_callback = camera_data_available };

    //camera init
    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK)
    {
        //LOG("Camera init failed with error 0x%x", err);
        blink_camera_init_failure_sos();
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }

    sensor_t* sensor = esp_camera_sensor_get();
    s_camera_sensor_pid = sensor->id.PID;
    LOG("Detected camera sensor PID: 0x%04x\n", s_camera_sensor_pid);

    // Set camera event callback for profiling
    cam_set_camera_event_callback(camera_event_callback);

    // Set parlio data callback for profiling
    cam_set_parlio_data_callback(parlio_data_callback);
}

//#define SHOW_CPU_USAGE

//=============================================================================================
//=============================================================================================
static void print_cpu_usage()
{
#ifdef SHOW_CPU_USAGE
    TaskStatus_t* pxTaskStatusArray;
    volatile UBaseType_t uxArraySize, x;
    uint32_t ulTotalRunTime, ulStatsAsPercentage;

    // Take a snapshot of the number of tasks in case it changes while this
    // function is executing.
    uxArraySize = uxTaskGetNumberOfTasks();
    //LOG("%u tasks\n", uxArraySize);

    // Allocate a TaskStatus_t structure for each task.  An array could be
    // allocated statically at compile time.
    pxTaskStatusArray = (TaskStatus_t*)heap_caps_malloc(uxArraySize * sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM);

    if (pxTaskStatusArray != NULL)
    {
        // Generate raw status information about each task.
        uxArraySize = uxTaskGetSystemState(pxTaskStatusArray, uxArraySize, &ulTotalRunTime);
        //LOG("%u total usage\n", ulTotalRunTime);

        // For percentage calculations.
        ulTotalRunTime /= 100UL;

        // Avoid divide by zero errors.
        if (ulTotalRunTime > 0)
        {
            // For each populated position in the pxTaskStatusArray array,
            // format the raw data as human readable ASCII data
            for (x = 0; x < uxArraySize; x++)
            {
                // What percentage of the total run time has the task used?
                // This will always be rounded down to the nearest integer.
                // ulTotalRunTimeDiv100 has already been divided by 100.
                ulStatsAsPercentage = pxTaskStatusArray[x].ulRunTimeCounter / ulTotalRunTime;

                if (ulStatsAsPercentage > 0UL)
                {
                    LOG("%s\t\t%u\t\t%u%%\r\n", pxTaskStatusArray[x].pcTaskName, pxTaskStatusArray[x].ulRunTimeCounter, ulStatsAsPercentage);
                }
                else
                {
                    // If the percentage is zero here then the task has
                    // consumed less than 1% of the total run time.
                    LOG("%s\t\t%u\t\t<1%%\r\n", pxTaskStatusArray[x].pcTaskName, pxTaskStatusArray[x].ulRunTimeCounter);
                }
            }
        }

        // The array is no longer needed, free the memory it consumes.
        free(pxTaskStatusArray);
    }
#endif
}

//=============================================================================================
//=============================================================================================
uint16_t generateDeviceId() 
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA); // Read base MAC address
    uint16_t id = 0;

    // Fold MAC address into 16 bits
    id ^= (mac[0] << 8) | mac[1];
    id ^= (mac[2] << 8) | mac[3];
    id ^= (mac[4] << 8) | mac[5];

    return id;
}
//=============================================================================================
//=============================================================================================
void readConfig()
{
    s_air_device_id = (uint16_t)nvs_args_read( "deviceId", 0 );
    if( s_air_device_id == 0 )
    {
        s_air_device_id = generateDeviceId();
        nvs_args_set("deviceId", s_air_device_id);
    }
    LOG("Air Device ID: 0x%04x\n", (int)s_air_device_id);

#ifdef BOARD_ESP32C5
    constexpr uint16_t default_wifi_channel = DEFAULT_WIFI_CHANNEL_5_8_GHZ;
#else
    constexpr uint16_t default_wifi_channel = DEFAULT_WIFI_CHANNEL_2_4GHZ;
#endif
    s_ground2air_config_packet.dataChannel.wifi_channel = (uint16_t)nvs_args_read("channel", default_wifi_channel);
    if  ( (s_ground2air_config_packet.dataChannel.wifi_channel < MIN_WIFI_CHANNEL) || (s_ground2air_config_packet.dataChannel.wifi_channel >= MAX_WIFI_CHANNEL))
    {
        s_ground2air_config_packet.dataChannel.wifi_channel = default_wifi_channel;
        nvs_args_set("channel", s_ground2air_config_packet.dataChannel.wifi_channel);
    }

    s_ground2air_config_packet.dataChannel.wifi_rate = (WIFI_Rate)nvs_args_read( "rate", -1 );
    if( s_ground2air_config_packet.dataChannel.wifi_rate > WIFI_Rate::RATE_N_72M_MCS7_S )
    {
        s_ground2air_config_packet.dataChannel.wifi_rate = DEFAULT_WIFI_RATE;
        nvs_args_set("rate", (uint32_t)s_ground2air_config_packet.dataChannel.wifi_rate);
    }

    s_ground2air_config_packet.dataChannel.fec_codec_k = (uint8_t)nvs_args_read( "fec_k", 0 );
    s_ground2air_config_packet.dataChannel.fec_codec_n = (uint8_t)nvs_args_read( "fec_n", 0 );

    if( 
        (s_ground2air_config_packet.dataChannel.fec_codec_k == 0) ||
        (s_ground2air_config_packet.dataChannel.fec_codec_k > 12) || 
        (s_ground2air_config_packet.dataChannel.fec_codec_n == 0) ||
        (s_ground2air_config_packet.dataChannel.fec_codec_n > 12) ||
        (s_ground2air_config_packet.dataChannel.fec_codec_k >= s_ground2air_config_packet.dataChannel.fec_codec_n) 
        )
    {
        s_ground2air_config_packet.dataChannel.fec_codec_k = 6;
        s_ground2air_config_packet.dataChannel.fec_codec_n = 8;
        nvs_args_set("fec_k", s_ground2air_config_packet.dataChannel.fec_codec_k);
        nvs_args_set("fec_n", s_ground2air_config_packet.dataChannel.fec_codec_n);
    }

    s_ground2air_config_packet.camera.resolution = (Resolution)nvs_args_read("resolution", (uint32_t)Resolution::SVGA);
    if ( s_ground2air_config_packet.camera.resolution > Resolution::HD  )
    {
        s_ground2air_config_packet.camera.resolution = Resolution::SVGA;
        nvs_args_set("resolution", (uint32_t)s_ground2air_config_packet.camera.resolution);
    }

    s_ground2air_config_packet.camera.brightness = (int8_t)nvs_args_read("brightness", 10);
    if ( ( s_ground2air_config_packet.camera.brightness < -2 ) || ( s_ground2air_config_packet.camera.brightness > 2 ) )
    {
        s_ground2air_config_packet.camera.brightness = 0;
        nvs_args_set("brightness", s_ground2air_config_packet.camera.brightness);
    }

    s_ground2air_config_packet.camera.contrast = (int8_t)nvs_args_read("contrast", 10);
    if ((s_ground2air_config_packet.camera.contrast < -2) || (s_ground2air_config_packet.camera.contrast > 2))
    {
        s_ground2air_config_packet.camera.contrast = 0; // Default contrast
        nvs_args_set("contrast", s_ground2air_config_packet.camera.contrast);
    }

    s_ground2air_config_packet.camera.saturation = (int8_t)nvs_args_read("saturation", 10);
    if ((s_ground2air_config_packet.camera.saturation < -2) || (s_ground2air_config_packet.camera.saturation > 2))
    {
        s_ground2air_config_packet.camera.saturation = 1; // Default saturation
        nvs_args_set("saturation", s_ground2air_config_packet.camera.saturation);
    }

    s_ground2air_config_packet.camera.sharpness = (int8_t)nvs_args_read("sharpness", 10);
    if ((s_ground2air_config_packet.camera.sharpness < -2) || (s_ground2air_config_packet.camera.sharpness > 3))
    {
        s_ground2air_config_packet.camera.sharpness = 0; // Default sharpness
        nvs_args_set("sharpness", s_ground2air_config_packet.camera.sharpness);
    }

    s_ground2air_config_packet.camera.ae_level = (int8_t)nvs_args_read("ae_level", 10);
    if ((s_ground2air_config_packet.camera.ae_level < -2) || (s_ground2air_config_packet.camera.ae_level > 2))
    {
        s_ground2air_config_packet.camera.ae_level = 1; // Default ae_level
        nvs_args_set("ae_level", s_ground2air_config_packet.camera.ae_level);
    }

    s_ground2air_config_packet.camera.vflip = nvs_args_read( "vflip", 0 ) == 1;
    s_ground2air_config_packet.camera.ov2640HighFPS = nvs_args_read( "ov2640hfps", 0 ) == 1;
    s_ground2air_config_packet.camera.ov3660HighFPS = nvs_args_read( "ov3660hfps", 0 ) == 1;
    s_ground2air_config_packet.camera.ov5640HighFPS = nvs_args_read( "ov5640hfps", 0 ) == 1;

    LensCorrectionConfig lens_correction;
    if (nvs_args_read_blob("lens_corr", &lens_correction, sizeof(lens_correction)) == ESP_OK)
    {
        s_ground2air_config_packet.camera.lens_correction = lens_correction;
    }

    s_ground2air_config_packet.misc.autostartRecord = nvs_args_read( "autostartRecord", 1 );
    uint32_t mavlink_baudrate = nvs_args_read( NVS_KEY_MAVLINK_BAUDRATE, DEFAULT_MAVLINK_BAUDRATE );
    s_mavlink_baudrate = getValidMavlinkBaudrate(mavlink_baudrate);
    if ( mavlink_baudrate != s_mavlink_baudrate )
    {
        nvs_args_set(NVS_KEY_MAVLINK_BAUDRATE, s_mavlink_baudrate);
    }

    s_ground2air_config_packet.misc.cameraStopChannel = nvs_args_read( "cameraStopCH", 0 );
    if ( s_ground2air_config_packet.misc.cameraStopChannel > 18 )
    {
        s_ground2air_config_packet.misc.cameraStopChannel = 0;
    }

    s_ground2air_config_packet.misc.stabilizationChannel = nvs_args_read("stabilizationCH", 0);
    if (s_ground2air_config_packet.misc.stabilizationChannel > 18)
    {
        s_ground2air_config_packet.misc.stabilizationChannel = 0;
    }

    s_ground2air_config_packet.misc.mavlinkBaudrate = getMavlinkBaudrateSetting(s_mavlink_baudrate);
    s_ground2air_config_packet.misc.mavlinkInjectRadioStatus = nvs_args_read("mavInjectStat", 1) != 0;
    s_ground2air_config_packet.misc.mavlinkInjectRssiCh16 = nvs_args_read("mavRssiCh16", 0) != 0;
    s_ground2air_config_packet.misc.reserved = 0;

    s_ground2air_config_packet.misc.mavlink2mspRC = nvs_args_read( "mavlink2mspRC", 0 );

#ifdef APFPV_FIRMWARE
    s_ground2air_config_packet.misc.apfpv = nvs_args_read( "apfpv", 1 );
#else
    s_ground2air_config_packet.misc.apfpv = nvs_args_read( "apfpv", 0 );
#endif

#if CONFIG_IDF_TARGET_ESP32C5
    // Recover automatically if an older GS persisted a DFS channel that cannot host APFPV.
    if (s_ground2air_config_packet.misc.apfpv != 0 &&
        !isWifiChannelSupportedForApfpv(s_ground2air_config_packet.dataChannel.wifi_channel))
    {
        s_ground2air_config_packet.dataChannel.wifi_channel = DEFAULT_WIFI_CHANNEL_5_8_GHZ;
        nvs_args_set("channel", s_ground2air_config_packet.dataChannel.wifi_channel);
    }
#endif

    s_ground2air_config_packet.misc.osdFontCRC32 = (uint32_t)nvs_args_read( "osdFontCRC32", 0 );

    s_ground2air_config_packet2 = s_ground2air_config_packet;
}

#ifdef USB_DISK_SUPPORT

//=============================================================================================
//=============================================================================================
bool isUSBDiskMounted()
{
    return tud_mounted();
}

//=============================================================================================
//=============================================================================================
void mountUSBDisk()
{
    const esp_vfs_fat_mount_config_t mount_config =
    {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 0,
        .disk_status_check_enable = false,
        .use_one_fat = false
    };

    tinyusb_msc_sdmmc_config_t storage_cfg =
    {
        .card = card,
        .callback_mount_changed = nullptr,
        .callback_premount_changed = nullptr,
        .mount_config = mount_config
    };

    esp_err_t err = tinyusb_msc_storage_init_sdmmc(&storage_cfg);
    if (err != ESP_OK)
    {
        LOG("tinyusb_msc_storage_init_sdmmc failed: %s\n", esp_err_to_name(err));
        return;
    }

    // keep FAT accessible for the file server; ignore "already mounted" state
    err = tinyusb_msc_storage_mount("/sdcard");
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        LOG("tinyusb_msc_storage_mount failed: %s\n", esp_err_to_name(err));
    }

    const tinyusb_config_t tusb_cfg =
    {
        .device_descriptor = nullptr,
        .string_descriptor = nullptr,
        .string_descriptor_count = 0,
        .external_phy = false,
#if (TUD_OPT_HIGH_SPEED)
        .fs_configuration_descriptor = nullptr,
        .hs_configuration_descriptor = nullptr,
        .qualifier_descriptor = nullptr,
#else
        .configuration_descriptor = nullptr,
#endif
        .self_powered = false,
        .vbus_monitor_io = -1
    };

    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        LOG("tinyusb_driver_install failed: %s\n", esp_err_to_name(err));
        return;
    }

    LOG("USB MSC exposed for SD card\n");
}
#else
//=============================================================================================
//=============================================================================================
bool isUSBDiskMounted()
{
    return false;
}
#endif



//=============================================================================================
//=============================================================================================
// Initializes the firmware and selects normal transport or file-server startup mode.
extern "C" void app_main()
{
    //esp_task_wdt_init();

#ifdef SUPPRESS_LOGGING
    esp_log_level_set("*", ESP_LOG_NONE);
#endif

#if defined(BOARD_XIAOS3SENSE) || defined(BOARD_ESP32C5)
    vTaskDelay(5000 / portTICK_PERIOD_MS);  //to see init messages
#endif    

    printf("\nInitializing...\n");

    s_ground2air_data_packet.type = Ground2Air_Header::Type::Telemetry;
    s_ground2air_data_packet.size = sizeof(s_ground2air_data_packet);

    s_ground2air_config_packet.type = Ground2Air_Header::Type::Config;
    s_ground2air_config_packet.size = sizeof(s_ground2air_config_packet);
    s_ground2air_config_packet.dataChannel.wifi_rate = DEFAULT_WIFI_RATE;

    printf("\nMEMORY at start: \n");
    printHeapInfoTable();

    initialize_status_led();
#ifdef ESP32CAM_FLASH_LED_PIN
    initialize_esp32cam_flash_led_pin(true);
#endif    
#ifdef REC_BUTTON_PIN
    initialize_rec_button();
#endif    

#ifdef ENABLE_PROFILER
    s_profiler.init();
#endif

#ifdef DVR_SUPPORT
    //allocate big memory buffer for DVR recorder
    void* psb = heap_caps_malloc(SD_SLOW_BUFFER_SIZE_PSRAM, MALLOC_CAP_SPIRAM);
    if ( !!psb )
    {
        s_sd_slow_buffer = new Circular_Buffer( (uint8_t*)psb, SD_SLOW_BUFFER_SIZE_PSRAM);
    }
    else 
    {
        printf("SD Slow buffer not allocated\n");
        init_failure( );
    }
#endif

#ifdef INIT_UART_0
    printf("Init UART0...\n");
    uart_config_t uart_config0 =
    {
        .baud_rate = UART0_BAUDRATE == MAVLINK_BAUDRATE_SETTING ? (int)s_mavlink_baudrate : UART0_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 122,
#ifdef BOARD_ESP32C5
        .source_clk = UART_SCLK_RTC,
#else
        .source_clk = UART_SCLK_APB,
#endif
        .flags = 0
    };
    ESP_ERROR_CHECK(uart_param_config(UART_NUM_0, &uart_config0) );
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 512, 256, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM_0, TXD0_PIN, RXD0_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
#endif

    //reinitialize rec button after configuring uarts
#ifdef REC_BUTTON_PIN    
    initialize_rec_button();
#endif
    nvs_args_init();

    readConfig();

    if (s_ground2air_config_packet2.misc.autostartRecord != 0)
    {
        toggle_air_recording();
    }

    bool runFileServer = false;

#ifdef DVR_SUPPORT
    runFileServer = getButtonState();
#endif

    if ( !runFileServer )
    {
        // Allocate the normal transport only when this boot will use it. File-server
        // mode starts its own SoftAP and must not inherit an APFPV band or channel.
        int channel = getValidWifiChannel(s_ground2air_config_packet.dataChannel.wifi_channel);
        setup_wifi(s_ground2air_config_packet.dataChannel.wifi_rate,
                   channel,
                   s_ground2air_config_packet.dataChannel.wifi_power,
                   s_air_device_id,
                   s_ground2air_config_packet.misc.apfpv != 0,
                   transport_packet_received_cb);
        s_fec_encoder.packetFilter.set_packet_header_data(s_air_device_id, 0);

        //allocates 16kb dma buffer. Allocate ASAP before memory is fragmented.
#ifdef USE_MOCK_CAMERA
        init_mock_camera();
#else
        printf("\nMEMORY Before init_camera: \n");
        printHeapInfoTable();

        init_camera();

        printf("\nMEMORY After init_camera: \n");
        printHeapInfoTable();
#endif
    }

#ifdef DVR_SUPPORT

#ifdef WRITE_RAW_MJPEG_STREAM 
#else
    if (!prepAviBuffers())
    {
        s_sd_buffers_ok = false;
    }
#endif    
    if ((sd_write_block == nullptr) || (s_sd_fast_buffer.getBufferPtr() == nullptr))
    {
        LOG("SD buffers not allocated\n");
        s_sd_buffers_ok = false;
    }

    xSemaphoreGive(s_sd_fast_buffer_mux);
    xSemaphoreGive(s_sd_slow_buffer_mux);

    printf("\nMEMORY Before Init_SD: \n");
    printHeapInfoTable();

    init_sd();

    printf("\nMEMORY After Init_SD: \n");
    printHeapInfoTable();

    vTaskDelay(100 / portTICK_PERIOD_MS);

    //run file server if rec button is pressed on startup
    if ( runFileServer )
    {
        //============================================================================
        LOG("Starting file server...");

        // The normal Wi-Fi transport was intentionally never initialized on this boot.
        // Release only recorder buffers before starting the independent file-server AP.
        free(sd_write_block);
        heap_caps_free( s_sd_slow_buffer->getBufferPtr() );

        printf("\nMEMORY Before setup_wifi_file_server(): \n");
        printHeapInfoTable();

        setup_wifi_file_server();

#if defined(USB_DISK_SUPPORT)
        if (s_sd_initialized)
        {
            mountUSBDisk();
        }
        else
        {
            LOG("Skipping USB disk mount: SD init failed\n");
        }
#endif

        while (true)
        {
            vTaskDelay(1);

            update_status_led_file_server();
        }
        //============================================================================
    }

    {
        int core = tskNO_AFFINITY;
        BaseType_t enq = xTaskCreatePinnedToCore(&sd_enqueue_proc, "SD Enq", 1536, nullptr, 2, &s_sd_enqueue_task, core);
        if (enq != pdPASS)
        {
            LOG("Failed sd enqueue task: %d\n", enq);
        }
        //the task opens a file when the first picture of a recording comes
        BaseType_t res = xTaskCreatePinnedToCore(&sd_write_proc, "SD Write", 4096, nullptr, 1, &s_sd_write_task, core);
        if (res != pdPASS)
        {
            LOG("Failed sd write task: %d\n", res);
        }
        s_sd_ready = s_sd_initialized && s_sd_has_session && s_sd_buffers_ok && (enq == pdPASS) && (res == pdPASS);
        s_sd_init_done = true;
        const uint32_t recording = s_air_recording;
        if (((recording & 1U) != 0) && !s_sd_ready)
        {
            LOG("Can not record: no sd card or no memory\n");
            fail_sd_recording(recording);
        }
    }

#endif

#ifdef INIT_UART_1
    printf("Init UART1...\n");

    uart_config_t uart_config1 =
    {
        .baud_rate = UART1_BAUDRATE == MAVLINK_BAUDRATE_SETTING ? (int)s_mavlink_baudrate : UART1_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 122,
#ifdef BOARD_ESP32C5
        .source_clk = UART_SCLK_RTC,
#else
        .source_clk = UART_SCLK_APB,
#endif
        .flags = 0
    };

    ESP_ERROR_CHECK(uart_param_config(UART_NUM_1, &uart_config1) );
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_1, UART1_RX_BUFFER_SIZE, UART1_TX_BUFFER_SIZE, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM_1, TXD1_PIN, RXD1_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

#endif

//initialize UART2 after SD
#ifdef INIT_UART_2
    printf("Init UART2...\n");

    uart_config_t uart_config2 =
    {
        .baud_rate = UART2_BAUDRATE == MAVLINK_BAUDRATE_SETTING ? (int)s_mavlink_baudrate : UART2_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 122,
#ifdef BOARD_ESP32C5
        .source_clk = UART_SCLK_RTC,
#else
        .source_clk = UART_SCLK_APB,
#endif
        .flags = 0
    };

    ESP_ERROR_CHECK(uart_param_config(UART_NUM_2, &uart_config2) );
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_2, UART2_RX_BUFFER_SIZE, UART2_TX_BUFFER_SIZE, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM_2, TXD2_PIN, RXD2_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
#endif

#ifdef INIT_LP_UART_NUM_0
    printf("Init LP_UART_NUM_0...\n");

    uart_config_t uart_config_lp0 =
    {
        .baud_rate = LUART0_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, //This must be disabled for LP UART
        .rx_flow_ctrl_thresh = 0,              //This must be 0 when flow control is disabled
        .lp_source_clk = LP_UART_SCLK_DEFAULT,
        .flags = 0
    };

    ESP_ERROR_CHECK(uart_param_config(LP_UART_NUM_0, &uart_config_lp0));
    ESP_ERROR_CHECK(uart_driver_install(LP_UART_NUM_0, LP_UART0_RX_BUFFER_SIZE, LP_UART0_TX_BUFFER_SIZE, 0, NULL, 0));
#endif

    printf("\nMEMORY Before Loop: \n");
    printHeapInfoTable();

    handle_ground2air_config_packetEx1( s_ground2air_config_packet);
    handle_ground2air_config_packetEx2( true);
    set_ground2air_config_packet_handler(handle_ground2air_config_packet);
    set_ground2air_connect_packet_handler(handle_ground2air_connect_packet);
    set_ground2air_data_packet_handler(handle_ground2air_data_packet);

    LOG("WIFI channel: %d (raw=%d)\n", getValidWifiChannel( s_ground2air_config_packet.dataChannel.wifi_channel), s_ground2air_config_packet.dataChannel.wifi_channel );

    temperature_sensor_init();

    //run_file_benchmark();

    //here camera_data_available callback will start receiving data, adding to SD buffer etc.
    s_initialized = true;

    while (true)
    {
        int dt = millis() - s_stats_last_tp;
        if (dt >= 1000)
        {
            s_stats_last_tp = millis();

            s_actual_capture_fps = (int)(s_stats.video_frames)* 1000 / dt;
            s_actual_capture_fps_expected = (int)(s_stats.video_frames_expected)* 1000 / dt;
            s_max_wlan_outgoing_queue_usage = getMaxWlanOutgoingQueueUsage();
            s_min_wlan_outgoing_queue_usage_seen = getMinWlanOutgoingQueueUsageSeen();
            
            s_stats.wlan_error_count += s_fec_wlan_error_count;
            s_fec_wlan_error_count = 0;

            if (s_uart_verbose > 0 )
            {
                //LOG is busy wait for ~11ms
                //ESP_LOGI is task yeld for ~13ms
                ESP_LOGI( "Main", "WLAN S: %u, R: %u, E: %u, F: %u, D: %u, %%: %d...%d || FPS: %d(%d), D: %u || SD D: %u, E: %u || TLM IN: %u OUT: %u\nSK1: %d SK2: %d, SK3: %d, Q: %d s: %u ovf:%d || sbg: %d || AIR: 0x%04x || GS: 0x%04x\n ",
                    (unsigned int)s_stats.wlan_data_sent, (unsigned int)s_stats.wlan_data_received, (unsigned int)s_stats.wlan_error_count, (unsigned int)s_stats.fec_spin_count,
                    (unsigned int)s_stats.wlan_received_packets_dropped, s_min_wlan_outgoing_queue_usage_seen, s_max_wlan_outgoing_queue_usage, 
                    s_actual_capture_fps, s_actual_capture_fps_expected, (unsigned int)s_stats.video_data, (unsigned int)s_stats.sd_data, (unsigned int)s_stats.sd_drops,
                    (unsigned int)s_stats.in_telemetry_data, (unsigned int)s_stats.out_telemetry_data,
                    (int)(s_quality_framesize_K1*100),  (int)(s_quality_framesize_K2*100), (int)(s_quality_framesize_K3*100),
                    s_quality, (unsigned int)((s_stats.camera_frame_size_min + s_stats.camera_frame_size_max)/2), cam_ovf_count, (int)s_dbg,
                    s_air_device_id, s_connected_gs_device_id); 
                print_cpu_usage();
            }

            s_max_frame_size = 0;
            //s_dbg = 0;

            if ( s_stats.fec_spin_count > 0 )
            {
                s_wifi_ovf_time = esp_timer_get_time();
            }

            s_last_stats = s_stats;
            s_stats = Stats();

            temperature_sensor_read(&s_camera_temperature);

            if ( s_camera_stopped_requested != s_camera_stopped )
            {
                s_camera_stopped = s_camera_stopped_requested;
                if ( s_camera_stopped )
                {
                    LOG("Camera stopped\n");
#if !defined(USE_MOCK_CAMERA)
                    //This deletes the camera task. With the lock it is not in the middle of a picture part, whose lock
                    //nobody would give back.
                    s_fec_encoder.lock();
                    esp_camera_deinit();
                    if (s_video_frame_started)
                    {
                        //parts of the picture may be sent already
                        s_video_frame_started = false;
                        s_video_full_frame_size = 0;
                        s_video_frame_index++;
                    }
#ifdef DVR_SUPPORT
                    abandon_sd_picture();
#endif
                    s_fec_encoder.unlock();
#endif                    
                }
                else
                {
                    LOG("Camera started\n");
#if !defined(USE_MOCK_CAMERA)
#ifdef DVR_SUPPORT
                    //No picture is recorded before the settings are applied, which sets the time anew.
                    s_sd_record_from = INT64_MAX;
#endif
                    init_camera();
                    // Reinitialization restores the driver's default SVGA mode. Apply every
                    // configured sensor setting at the next completed frame, where camera
                    // settings are normally changed, to restore custom OV5640 modes safely.
                    s_force_camera_settings_requested = true;
#endif                    
                }
            }
        }

        dt = millis() - s_last_osd_packet_tp;
        if ( dt > 200 ) 
        {
            s_last_osd_packet_tp = millis();
            
            if ( s_camera_stopped )
            {
                s_fec_encoder.lock();

                // With no video frames, OSD packets are the air unit's only pong carrier.
                // Send one on every stopped-camera tick so GS does not report a false link loss.
                if ( !g_osd.isLocked() )
                {
                    send_air2ground_osd_packet();
                    s_osdUpdateCounter = 0;
                }
                else
                {
                    s_osdUpdateCounter++;
                }
                
                s_fec_encoder.unlock();
            }
        }

        vTaskDelay(10 / portTICK_PERIOD_MS);  //portTICK_PERIOD_MS = 10. Main task should call vTaskDelay(1) oherwise WDT will trigger in the idle task.

        //esp_task_wdt_reset();

        checkButton();

        update_status_led();

#ifdef ENABLE_PROFILER
        if ( s_profiler.full() || s_profiler.timedOut() )
        {
            LOG("Profiler stopped!\n");
            s_profiler.stop();
            s_profiler.save();
            s_profiler.clear();
        } 
#endif

/*
#ifdef UART_MAVLINK
        xSemaphoreTake(s_serial_mux, portMAX_DELAY);

        if ( s_video_frame_data_size == 0 &&  s_video_part_index == 0 )
        {
            while ( true )
            {
                size_t rs = 0;

                LOG("%d\n", rs);

                //if (rs >= MAX_TELEMETRY_PAYLOAD_SIZE) //TODO: or rs>0 and >agregation time
                if (rs >= 1) //TODO: or rs>0 and >agregation time
                {
                    if (!send_air2ground_data_packet()) break;
                }
                else
                {
                    break;
                }
            }
        }

        xSemaphoreGive(s_serial_mux);
#endif
*/

#ifdef UART_MSP_OSD
        //the msp.loop() should be called every ~10ms
        //115200 BAUD is 11520 bytes per second or 115 bytes per 10 ms
        //with UART RX buffer of 512 we are safe with periods 10...40ms
        g_msp.loop(s_ground2air_config_packet2.misc.mavlink2mspRC != 0);
#endif

#ifdef UART_MAVLINK
        send_mavlink_radio_status_if_idle();
#endif

        if ((s_restart_time!=0) && ( esp_timer_get_time()>s_restart_time))
        {
            esp_restart();
        }

#ifdef USE_MOCK_CAMERA
        mock_camera_process();
#endif


    }

}

/*
Air receive:
1) packet_received_cb()- called by Wifi library when wifi packet is received
  - feeds data to s_fec_decoder.decode_data(). No data type checking at all.

2) s_fec_decoder.decode_data()
 - allocates item in m_decoder.packet_pool
 - concatenates small packets until mtu size (because wifi packets may be broken to smaller parts by wifi layer)
 - enquees packets into m_decoder.packet_queue

3) decoder_task_proc()  
 - retrives item from m_decoder.packet_queue
 - inserts either in m_decoder.block_packets or m_decoder.block_fec_packets
 - inserts into s_wlan_incoming_queue either received or restored packets
 - signals s_wifi_rx_task

4) s_wifi_rx_task
  - parses packets: Ground2Air_Header::Type::Config, Ground2Air_Header::Type::Data
 

Air send:
1) camera_data_available callback from camera library
 - send_air2ground_video_packet() - passes Air2Ground_Video_Packet to s_fec_encode.
 - flush_encode_packet() - concatenates data until mtu size and passes to m_encoder.packet_queue
 
 2) encoder_task_proc()
  - gathers packets in m_encoder.block_packets
  - calls fec_encode(()
  - add_to_wlan_outgoing_queue() - places encoded packets into s_wlan_outgoing_queue

3) wifi_tx_proc
 - reads s_wlan_outgoing_queue
 - calls esp_wifi_80211_tx() 


//Here is a list of all tasks with their priorities:
// - Main task (app_main): Priority 1
// - SD Write task: Priority 1
// - SD Enqueue task: Priority 2
// - Wifi TX task: Priority 1
// - Wifi RX task: Priority 1
// - FEC Encoder task: Priority 1
// - FEC Decoder task: Priority 1

http://webgraphviz.com/

digraph G {
"camera_data_available" -> "s_fec_encoder"
"s_fec_encoder" -> "FEC Encoder task"
"FEC Encoder task" -> "Wifi TX task"
"camera_data_available" -> "send_to_sd"
"send_to_sd" -> "xTaskNotifyGive(s_sd_enqueue_task)"
"xTaskNotifyGive(s_sd_enqueue_task)" -> "ulTaskNotifyTake (SD Enqueue task)"
"ulTaskNotifyTake (SD Enqueue task)" -> "SD Enqueue task"
"SD Enqueue task" -> "xTaskNotifyGive(s_sd_write_task)"
"xTaskNotifyGive(s_sd_write_task)" -> "ulTaskNotifyTake (SD Write task)"
"ulTaskNotifyTake (SD Write task)" -> "SD Write task"
"SD Enqueue task" -> "s_sd_slow_buffer_mux"
"s_sd_slow_buffer_mux" -> "SD Write task"
"packet_received_cb" -> "s_fec_decoder"
"s_fec_decoder" -> "FEC Decoder task"
"FEC Decoder task" -> "Wifi RX task"
}
*/
