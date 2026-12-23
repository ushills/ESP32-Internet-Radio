#pragma once

#include <stddef.h>
#include <stdint.h>

// Hardware pins and display dimensions
#define DISPLAY_TYPE_SSD1306 0
#define DISPLAY_TYPE_SH1106  1
#ifndef DISPLAY_TYPE
#define DISPLAY_TYPE DISPLAY_TYPE_SSD1306
#endif

#if DISPLAY_TYPE != DISPLAY_TYPE_SSD1306 && DISPLAY_TYPE != DISPLAY_TYPE_SH1106
#error "DISPLAY_TYPE must be DISPLAY_TYPE_SSD1306 or DISPLAY_TYPE_SH1106"
#endif

#define AUDIO_OUTPUT_MAX98357A 0
#define AUDIO_OUTPUT_PCM5102A  1
#ifndef AUDIO_OUTPUT_TYPE
#define AUDIO_OUTPUT_TYPE AUDIO_OUTPUT_PCM5102A
#endif

#if AUDIO_OUTPUT_TYPE != AUDIO_OUTPUT_MAX98357A && AUDIO_OUTPUT_TYPE != AUDIO_OUTPUT_PCM5102A
#error "AUDIO_OUTPUT_TYPE must be AUDIO_OUTPUT_MAX98357A or AUDIO_OUTPUT_PCM5102A"
#endif

#define DISPLAY_WHITE 1
#define DISPLAY_BLACK 0

#define I2C_SDA       8
#define I2C_SCL       9
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
#define OLED_ADDR     0x3C

#define I2S_DOUT      4
#define I2S_BCLK      5
#define I2S_LRC       6
#define AUDIO_MUTE    7   // MAX98357A SD / PCM5102A XSMT: LOW=mute, HIGH=enabled
#define AMP_GAIN      13  // Direct to MAX98357A GAIN + 10k to GND (HIGH/3.3V = 6dB, Hi-Z/0.21V = 9dB)

#define ENC_CLK       10
#define ENC_DT        11
#define ENC_SW        12

// Default station and playback settings
const char* const STATIONS_FILE   = "/stations.json";
const char* const DEFAULT_API_URL = "https://all.api.radio-browser.info/json/stations/search?limit=160&bitrateMin=128&order=votes&reverse=true&hidebroken=true";
const char* const DEFAULT_TZ      = "GMT0BST,M3.5.0/1,M10.5.0";
const int DEFAULT_BOOT_VOL        = 6;
const int MAX_VOL                 = 21;
const size_t MAX_STATIONS         = 200;
const size_t MAX_STATION_NAME_LENGTH = 48;
const size_t MAX_RESTORE_JSON_BYTES  = 96 * 1024;
const unsigned long REFRESH_INTERVAL_SEC = 86400UL;

// Memory thresholds
const uint32_t HEAP_WARN_BYTES      = 35840; // 35 KB minimum free SRAM
const uint32_t MAX_ALLOC_WARN_BYTES = 20480; // 20 KB minimum contiguous block
const uint32_t TLS_MIN_BLOCK_BYTES  = 28672; // 28 KB contiguous SRAM needed for mbedTLS

// Stream watchdog and reconnect settings
const uint16_t AUDIO_CONNECT_TIMEOUT_MS     = 5000;
const uint16_t AUDIO_CONNECT_TIMEOUT_SSL_MS = 8000;
const unsigned long CONNECT_TIMEOUT_MS = 10000; // 10s before marking stream offline
const unsigned long DROP_DETECT_MS     = 8000;  // 8s stall triggers auto-reconnect
const int MAX_RECONNECT_ATTEMPTS       = 5;
const unsigned long BACKOFF_DELAYS_MS[MAX_RECONNECT_ATTEMPTS] = { 1500, 3000, 6000, 10000, 15000 };

// Display and input timing settings
const unsigned long OLED_DIM_MS          = 30000; // Dim OLED after 30s inactivity
const unsigned long MARQUEE_STEP_MS      = 220;   // Scroll speed (ms per character)
const unsigned long FAV_AUTO_SELECT_MS   = 5000;
const unsigned long BTN_DEBOUNCE_MS      = 35;    // 35ms edge debounce for KY-040 switch
const unsigned long FAV_HOLD_MS          = 1000;  // 1.0s: Save/Remove Favorite (or Exit Menu)
const unsigned long STANDBY_HOLD_MS      = 3000;  // 3.0s: Turn Radio Off (Standby)
const unsigned long RESET_HOLD_MS        = 10000; // 10.0s: Full Factory Hard Reset
const int VISIBLE_ROWS                   = 5;
