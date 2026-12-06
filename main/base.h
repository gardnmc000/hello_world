/*
 * base.h
 *  Created on: 7 Sept 2025
 *      Author: gardn
 */
 
#ifndef MAIN_BASE_H_
#define MAIN_BASE_H_

#include <stdio.h>
#include <inttypes.h>
#include "esp_modem_config.h"
#include "hal/uart_types.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_system.h"
#include "driver/uart.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_modem_api.h"
#include "lwip/sockets.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/time.h>
#include <time.h>
#include "driver/i2s_std.h"
#include "driver/i2s_types_legacy.h"

#define SERVER_IP   "31.125.133.237"
//  Was #define SERVER_PORT 3492
#define SERVER_PORT 3590
#define BW_INITIAL_START_WAIT      (5 * 1000)           /*  5 seconds       */
#define BW_BATCH_REPEAT_INTERVAL   (10 * 60 * 1000)     /*  10 Minutes      */
//#define BW_REPORTING_INTERVAL_MS   (60 * 60 * 1000)   /*  1 hour          */
#define BW_REPORTING_INTERVAL_MS   (120 * 1000)         /*  2 minutes; default for reporting_interval_s  */
#define BW_IP_EVENT_TIMEOUT        (2* 60 * 1000)       /*  2 Minutes       */
#define BW_INTERCLIP_INTERVAL      (500)                /*  500 millisec    */
#define BW_RESTART_INTERVAL        (1000)               /*  1 second        */


#define BW_MAX_FILE_ATTEMPTS       3                    /*  Failed cycles before a clip is deleted  */
#define BW_WDT_TIMEOUT_MS          (10 * 60 * 1000)     /*  10 Minutes; well above the longest modem start-up  */
#define BW_WDT_FEED_INTERVAL_MS    (60 * 1000)          /*  1 Minute, while the reporter waits  */
#define BW_MODEM_RESET_PULSE_MS    (500)                /*  PROVISIONAL: confirm against the EG915 hardware design guide  */
#define BW_MODEM_BOOT_WAIT_MS      (30 * 1000)          /*  PROVISIONAL: set above the measured boot time  */
#define BW_MODEM_SETTLE_MS         (8 * 1000)           /*  8 seconds after first AT response from boot  */
#define BW_MODEM_POWER_ATTEMPTS    2                    /*  Reset then PWRKEY rounds in ensure_modem_on  */

/*  socket_send() results  */
#define BW_SEND_OK                 0
#define BW_SEND_NO_SERVER          (-1)                 /*  Network problem, the file is not at fault  */
#define BW_SEND_FILE_FAILED        (-2)                 /*  Server was reachable, but this file failed  */


/*  Prototypes  */
void pulse_modem_power(void);
void pulse_modem_reset(void);
void init_dte();
//void init();
void esp32_init();
void on_ip_event(void *arg, esp_event_base_t event_base,int32_t event_id, void *event_data);
void on_ppp_status(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
void handle_dev_state (void *pvParameters);
void reporting_task(void *pvParameters);
void blip_led();
char * get_next_record(void);
int send_file(char * filename);


/**
 * Toggles the EG915 Power state.
 * Pulse duration of 1 second is standard for most EG915 carrier boards.
 */
time_t get_network_time(const char *hostname);

typedef enum    REPORTING_STATE {
    
    reporting_state_notime,
    reporting_state_gettingtime,
    reporting_state_syncingtime,
    reporting_state_idle,
    reporting_state_sampling,
    reporting_state_pending,
    reporting_state_connecting,
    reporting_state_connected,
    reporting_state_sending,
    reporting_state_onesent,    
    reporting_state_allsent,
    reporting_state_disconnecting,
    reporting_state_disconnected,
    reporting_state_nomodem,
    
} rep_state;

/* Sampling/capture and periodic reporting run as independent tasks. The
 * reporting task connects once per hour, sends all completed clips, then
 * powers down the modem. The sampler never waits for network activity.
 */


/*  MIC pins  for ESP32  */
//#define CONFIG_I2S_LRCK_PIN 25
//#define CONFIG_I2S_DATA_PIN 27
//#define CONFIG_I2S_BCK_PIN 26

/*  Microphone type, chosen at build time:
 *    0 = I2S microphone (ICS-43434): BCK, LRCK and DATA
 *    1 = PDM microphone (IM73D122V01): CLK on the BCK pin, DATA on the DATA pin, LRCK unused.
 *        Tie the mic's SEL pin to match MIC_PDM_SLOT below.                                   */
#define MIC_IS_PDM 0

/*  PDM only: which clock edge the mic drives data on, set by its SEL pin.
 *  If clips are silent, swap to I2S_PDM_SLOT_RIGHT.                       */
#define MIC_PDM_SLOT I2S_PDM_SLOT_LEFT

/*  PDM only: the 16-bit PCM is moved into the top of a 32-bit word, which puts it on the
 *  same scale as the ICS-43434's 24-bit data, so the detection settings carry over. If the
 *  IM73D122's sensitivity differs from the ICS-43434's -26 dBFS, correct it here
 *  (6 dB per step: 17 doubles the level, 15 halves it).                              */
#define MIC_PDM_GAIN_SHIFT 16

/*  MIC pins  for ESP32-S3  */
#define CONFIG_I2S_LRCK_PIN 38
#define CONFIG_I2S_DATA_PIN 3
#define CONFIG_I2S_BCK_PIN 15
#define CONFIG_BAT_MON_PIN 8
#define CONFIG_GNS_RXD 1
#define CONFIG_GNS_TXD 2


// Define the hardware pins for the EG915
//  CORRECT for wire mod:   #define MODEM_UART_TX_PIN  17
//  CORRECT for non mod:   #define MODEM_UART_TX_PIN  11

#define MODEM_UART_TX_PIN  17

#define MODEM_UART_RX_PIN  13
#define MODEM_UART_RTS_PIN 47
#define MODEM_UART_CTS_PIN 12
#define MODEM_UART_PORT    UART_NUM_1
/*  Modem serial link (1.9.2 on). Each session starts at the base rate, which is what the
 *  modem uses after power-up, then moves to the modem_baud setting (default the base, so
 *  no change) and goes back to the base before the modem is switched off. If the modem
 *  ever answers at another of these rates, it is found there rather than given up on.  */
#define BW_MODEM_BASE_BAUD     115200
#define BW_MODEM_BAUD_RATES    {115200, 230400, 460800, 921600}
#define BW_MODEM_FLOW_CONTROL  0       /*  1.9.3: RTS/CTS off unless the server's settings turn it on  */


/*  SD Card pins for ESP32-S3 */
#define CONFIG_MGEXAMPLE_SPI_MOSI_GPIO 4
#define CONFIG_MGEXAMPLE_SPI_MISO_GPIO 5
#define CONFIG_MGEXAMPLE_SPI_SCLK_GPIO 6
#define CONFIG_MGEXAMPLE_SPI_CS_GPIO 7

#define MODEM_PWRKEY_PIN    9
#define MODEM_RESET_PIN 10
#define MIC_EN      46
#define LED_RED     48
#define LED_GREEN   16
#define LED_BLUE    18
#define GSM_LVL_OE  45

#define MIC_ON 1
#define MIC_OFF 0
#define LED_ON 0
#define LED_OFF 1 


/*  SD Card pins for ESP32 */
//#define CONFIG_MGEXAMPLE_SPI_MOSI_GPIO 23
//#define CONFIG_MGEXAMPLE_SPI_MISO_GPIO 19
//#define CONFIG_MGEXAMPLE_SPI_SCLK_GPIO 18
//#define CONFIG_MGEXAMPLE_SPI_CS_GPIO 5

/*  Defaults for the settings the server can change (see bw_settings.c for the
 *  setting names and permitted ranges). Code reads g_settings, not these.  */
#define BW_MIN_BIRD_FREQ_HZ 2000.0f    /*  A block must read at least this frequency to be a bird */
#define BW_BIRD_LEVEL_RATIO 1.5f       /*  A block's slope RMS must be this multiple of the noise floor */
#define BW_MIN_NOISE_FLOOR  130000.0f  /*  Stops tiny sounds triggering at a very quiet site   */
#define BW_RECORD_INTERVAL 10000       /*  10 seconds' pause after recording a clip            */
#define BW_SAMPLE_INTERVAL 1000        /*  1 second between each test sample                   */
#define BW_DEFAULT_CLIP_LENGTH 5       /*  Clip length in seconds (up to 10: see send_file)    */
#define BW_MAX_CLIP_LENGTH  10         /*  Longest clip_length_s the server may set             */
#define BW_PRE_ROLL_MS      1000       /*  Audio kept before the triggering block, within the clip */
#define BW_CLIP_FLAC        1          /*  1.7.0: save clips as FLAC (lossless); 0 for WAV         */
#define BW_FLAC_LEVEL       5          /*  libFLAC compression level, 0 (fastest) to 8              */

/*  I2S DMA buffering: 6 buffers of 1023 frames (the driver's 4092-byte maximum at 32 bits)
 *  hold ~139 ms of audio, so a pause between reads (logging, file naming) loses nothing.  */
#define BW_I2S_DMA_DESC     6
#define BW_I2S_DMA_FRAMES   1023
/*  The longest wait for one DMA buffer to fill.  Must exceed a buffer's duration (23.2 ms at
 *  1023 frames), or every read that catches up with the live audio times out partway.       */
#define BW_I2S_READ_TIMEOUT_MS  100

#define BW_FLOOR_FALL_RATE  0.2f       /*  Fraction of the gap closed per block when the level is below the floor */
#define BW_FLOOR_RISE_RATE  1.005f     /*  Floor multiplier per block when the level is above the floor */
#define BW_FLOOR_RATE_BLOCKS_PER_S 1.83f /*  The scoring rate the two rates above were tuned at (2 blocks
                                            per ~1.09 s burst); listening continuously they are scaled  */
#define BW_DELAY_INTERVAL  1000        /*  1 Second general delay macro                        */
#define BW_HIT_INTERVAL    300         /*  300ms pulse indicates recording took place          */
#define BW_SYNC_INTERVAL    100        /*  100ms pulse indicates time synced ok                */

#define BW_REPORTING_START_HOUR     02  /*  The hour of day that the call-home starts (currently ignored) */       
#define BW_REPORTING_START_MINUTE   00  /*  The minute of the hour that the call-home starts    */       
#define BW_REPORTING_END_HOUR       22  /*  The hour of day that the call-home ends             */       
#define BW_REPORTING_END_MINUTE     05  /*  The minute at which the call home should expire     */

/*  Recording window defaults (GMT): the whole day, so nothing changes until the
 *  server sets active_start_hour / active_end_hour  */
#define BW_ACTIVE_START_HOUR        0   /*  Recording starts at this hour                      */
#define BW_ACTIVE_END_HOUR          24  /*  ...and stops at the start of this hour             */

/*  Upload window defaults (GMT): the whole day, as before 1.8.0. Outside the window the
 *  unit does not connect at all and clips wait on the card; inside it reporting_interval_s
 *  applies as usual. Set upload_start_hour / upload_end_hour to dusk and dawn to move
 *  the modem's transmissions (and their RF breakthrough) away from the dawn chorus.       */
#define BW_UPLOAD_START_HOUR        0   /*  Uploads may start at this hour                     */
#define BW_UPLOAD_END_HOUR          24  /*  ...and stop at the start of this hour              */
#define BW_DAILY_REPORT_HOUR        11  /*  1.9.4: the daily call outside the window; 24 = none */

#define BW_REPORTING_DAY_HOUR       03  /*  The hour that dawn breaks daylight starts           */       
#define BW_REPORTING_NIGHT_HOUR     25  /*  The hour that dusk breaks daylight end              */       

#define BW_TIME_PORT 37         // RFC 868 Time Protocol Port
#define BW_SECONDS_1900_TO_1970 2208988800ULL
#define BW_MAX_CONNECTION_TIMEOUT 30

#define SD_MOUNT_POINT      "/sdcard"
#define SAMPLE_BUFFER_SIZE  4096
#define HIST_BUFFER_SIZE  10
#define HIST_DEPTH        2         /*  Blocks tested per burst; one passing the bird test is a hit  */

#define CONFIG_EXAMPLE_SAMPLE_RATE 44100
#define BYTE_RATE CONFIG_EXAMPLE_SAMPLE_RATE * 2

//#define EXAMPLE_ESP_WIFI_SSID      "SmartSentry-Guest"
//#define EXAMPLE_ESP_WIFI_PASS      "NUCLEOF411RE"
//  #define EXAMPLE_ESP_WIFI_SSID "Grasmere"
//  #define EXAMPLE_ESP_WIFI_PASS "Sh1pstonesAles"
//#define EXAMPLE_ESP_WIFI_SSID "moorhome"
//#define EXAMPLE_ESP_WIFI_SSID "NTGR_388F"
//#define EXAMPLE_ESP_WIFI_SSID "4G-MIFI-B2C9"
//#define EXAMPLE_ESP_WIFI_SSID "4G-MIFI-B03D"
//#define EXAMPLE_ESP_WIFI_SSID "4G-MIFI-B541" (D_1d14)
//#define EXAMPLE_ESP_WIFI_SSID "4G-MIFI-5C21" (D_4c30)
//#define EXAMPLE_ESP_WIFI_SSID "dlink_DWR-932_3A54"        ORIGINAL FACTORY SHIPPED
//#define EXAMPLE_ESP_WIFI_PASS "Birdwatch"  ** NOTE: Odd one may be "BirdWatch"
//#define EXAMPLE_ESP_WIFI_PASS "BirdWatch"
//#define EXAMPLE_ESP_WIFI_PASS "NEPnp39476"                ORIGINAL FACTORY SHIPPED
//#define EXAMPLE_ESP_WIFI_PASS "Paradigm01"
//#define EXAMPLE_ESP_WIFI_PASS "UA23292u"

//        Name: EE internet
//        APN: everywhere
//        Proxy: Not Required
//        Port: Not Required
//        Username: eesecure
//        Password: secure
//        Server: Not Required
//        MMSC: http://mms/
//        
//        MMS proxy: 149.254.201.135
//        MMS port: 8080
//        MCC: 234
//        MNC: 30
//        Authentication type: Not Required or use the default value shown.

/*  NOTE:       DEVICE IDENTITIES                           
 * 
 *  dev_4454        Grasmere Shed
 *  dev_8a0c        Jason's house
 *  dev_45a4        Mobile Unit (ESP32) at Nick's Farm
 *  D_4a0c          Mobile Unit (S3) at Jason's House
 *  D_c28c          Mobile Unit (S3) at Mike's House
 *  D_4c30          Mobile Unit (S3) For Jason 16 Jan
 *  D_f308          Mobile Unit (S3) TBD
 *  D_1d14          Mobile Unit (S3) For Jason 16 Jan
 *
 */

#endif /* MAIN_BASE_H_ */
