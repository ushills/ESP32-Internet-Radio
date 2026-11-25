# ESP32-S3 Internet Radio

A compact, low-flash-wear Wi-Fi Internet Radio built on the **ESP32-S3** featuring an I2S Class-D mono amplifier, a 128×64 I2C OLED display, a single rotary encoder with multi-stage press-and-hold controls, and a responsive browser-based Web UI with live Radio-Browser directory search, `.m3u`/`.pls` resolution, and OTA firmware updates.

---

## Features

* **Single-Knob Multi-Stage Control:**
  * **Turn:** Adjust volume (`0–21`) or scroll menus.
  * **Push & Turn:** Skip directly to the Next / Previous station.
  * **Short Click:** Wake from Standby, open the **Favorites** menu (with 5-second auto-select), or select a menu item.
  * **Hold 1.0s – 2.9s:** Save or remove the active station from Favorites (or exit the current menu).
  * **Hold 3.0s – 9.9s:** Turn radio off into dimmed **Standby Clock** mode (burn-in protected with pixel-shifting clock & 30s auto-dim).
  * **Hold 10.0s+:** Full **Factory Hard Reset** (clears Wi-Fi, NVS settings, and saved stations, then boots into Captive Portal setup mode).
* **Minimal Flash Wear:** Volume and active channel index live strictly in RAM across Standby cycles and reset to a safe boot volume (`6/21`) on cold power-up. Only infrequent settings (Favorites, Channels, API URL, Timezone, Gain, Hostname, Wi-Fi) are written to NVS / LittleFS.
* **Resilient Audio Streaming:** Supports MP3, AAC, OGG/Vorbis, Opus, FLAC, and WAV streams with progressive reconnect backoff (`1.5s → 3s → 6s → 10s → 15s`), `.m3u`/`.pls` playlist extraction, and pop-free hardware muting on channel changes.
* **Zero-Reload AJAX Web Dashboard:** Accessible via `http://<hostname>.local` or IP address to manage favorites, search global verified streams, adjust gain/timezone, back up/restore `stations.json`, monitor SRAM/PSRAM/LittleFS health, and flash OTA updates.

---

## Bill of Materials (BOM)

| Component | Specification | Notes |
| :--- | :--- | :--- |
| **Microcontroller** | ESP32-S3 DevKitC-1 (N8R8 or N16R8 recommended) | PSRAM is automatically utilized for large JSON directory syncs |
| **Audio Amplifier** | MAX98357A I2S 3W Class-D Mono Amp Breakout | Software-selectable `6dB` / `9dB` / `12dB` hardware gain |
| **Speaker** | 4 Ω 3 W or 8 Ω 3 W Full-Range Speaker | 4 Ω delivers up to 3.2 W at 5 V |
| **Display** | 0.96" or 1.3" SSD1306 I2C OLED (`128×64`, `0x3C`) | 4-pin (`VCC`, `GND`, `SCL`, `SDA`) |
| **Rotary Encoder** | KY-040 Rotary Encoder Module (or bare EC11 + 10kΩ pull-ups) | Quadrature encoder with integrated push-switch (`SW`) |
| **Decoupling Capacitor** | `100 µF` – `470 µF` Electrolytic Capacitor (`≥ 10 V`) | Recommended across `5V` and `GND` near the MAX98357A to prevent brownouts on bass peaks |
| **Optional Resistors** | `100 Ω` – `330 Ω` series resistors (optional) | Only needed if using a bare EC11 encoder without a KY-040 PCB (internal `INPUT_PULLUP` is enabled in firmware) |

---

## Wiring & Pinout Guide

### Master GPIO Pinout Table

| Peripheral | Module Pin | ESP32-S3 GPIO | Connection Type | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **SSD1306 OLED** | `VCC` | `3V3` | Power | 3.3 V logic & supply |
| | `GND` | `GND` | Ground | Common ground |
| | `SDA` | `GPIO 8` | Direct Wire | I2C Data |
| | `SCL` | `GPIO 9` | Direct Wire | I2C Clock |
| **MAX98357A Amp** | `VIN` | `5V` (`VBUS`) | Power | Connect to `5V` for full 3 W output (add `100–470 µF` cap to `GND`) |
| | `GND` | `GND` | Ground | Common ground |
| | `DIN` | `GPIO 4` | Direct Wire | I2S Serial Data (`I2S_DOUT`) |
| | `BCLK` | `GPIO 5` | Direct Wire | I2S Bit Clock (`I2S_BCLK`) |
| | `LRC` | `GPIO 6` | Direct Wire | I2S Left/Right Word Clock (`I2S_LRC`) |
| | `SD` | `GPIO 7` | Direct Wire | Shutdown / Mute (`LOW` = Amp Off, `HIGH` = Mono L/2 + R/2 Mix) |
| | `GAIN` | `GPIO 13` | **Direct Straight Wire** | **No resistor required** — firmware switches GPIO 13 between `HIGH` (`6dB`), `INPUT`/Hi-Z (`9dB`), and `LOW` (`12dB`) |
| | `SPK +` / `SPK -` | Speaker `+` / `-` | Direct Wire | Bridge-Tied Load (BTL) output — **never connect either speaker terminal to `GND`** |
| **KY-040 Encoder** | `+` (`VCC`) | `3V3` | Power | **Must use `3V3` (not `5V`)** to keep `CLK`/`DT` pull-ups at 3.3 V safe levels |
| | `GND` | `GND` | Ground | Common ground |
| | `CLK` (`A`) | `GPIO 10` | Direct Wire | Interrupt-driven quadrature channel A |
| | `DT` (`B`) | `GPIO 11` | Direct Wire | Interrupt-driven quadrature channel B |
| | `SW` | `GPIO 12` | Direct Wire | Pushbutton to `GND` (uses internal `INPUT_PULLUP` + 35 ms debounce) |

---

## Specific Circuit & Wiring Notes

### 1. MAX98357A `GAIN` Pin (Direct Connection — No Resistors Needed)
On the MAX98357A breakout board, the `GAIN` pin supports 5 gain modes, three of which require zero external resistors:
* **6 dB:** `GAIN` tied directly to `VDD` (`HIGH`)
* **9 dB:** `GAIN` left unconnected / floating (`Hi-Z`)
* **12 dB:** `GAIN` tied directly to `GND` (`LOW`)

By wiring `GPIO 13` **straight to `GAIN` with no voltage divider or pull-up/pull-down resistor**, the firmware dynamically toggles the pin state between `OUTPUT HIGH` (`6dB`), `INPUT` (`9dB`), and `OUTPUT LOW` (`12dB`) from either the OLED System Setup menu or the Web UI. *(Note: `6dB` is recommended as default so the full `0–21` software volume range is usable without clipping).*

### 2. MAX98357A `SD` (Shutdown) Pin
The MAX98357A `SD` pin uses internal threshold levels to select channel mixing when powered at 5 V:
* Pulling `GPIO 7` **`LOW`** places the amp into ultra-low-power shutdown (`< 1 µA`) during Standby and briefly during station switches to eliminate speaker pops.
* Driving `GPIO 7` **`HIGH` (`3.3 V`)** enables the amplifier in `(Left + Right) / 2` mono-mix mode automatically (no voltage divider is needed to achieve mono mix at 3.3 V logic).

### 3. KY-040 Rotary Encoder Voltage Safety
* Connect the KY-040 `+` pin strictly to **`3V3`**, **never `5V`**. The KY-040 PCB includes onboard `10 kΩ` pull-up resistors to `+` on `CLK` and `DT`; powering it from `5V` would pull `GPIO 10` and `GPIO 11` above the ESP32-S3's 3.6 V maximum rating.
* Most KY-040 boards omit the pull-up resistor on `SW`; the firmware enables `INPUT_PULLUP` on `GPIO 12` automatically.

### 4. Power Supply & Decoupling
* Power the MAX98357A `VIN` from the ESP32-S3 **`5V`** pin (rather than `3V3`) so sudden audio transients do not dip the 3.3 V rail and brown out the ESP32-S3 or Wi-Fi radio.
* Place a **`100 µF` to `470 µF` electrolytic capacitor** directly across `5V` and `GND` close to the amplifier breakout board (`+` stripe to `5V`, `-` stripe to `GND`).

---

## Building & Flashing (PlatformIO)

1. Install **VS Code** with the **PlatformIO IDE** extension.
2. Configure `platformio.ini` for your ESP32-S3 board and required libraries:
   ```ini
   [env:esp32-s3-devkitc-1]
   platform = espressif32
   board = esp32-s3-devkitc-1
   framework = arduino
   monitor_speed = 115200
   board_build.filesystem = littlefs
   lib_deps =
     bblanchon/ArduinoJson @ ^7.0.0
     adafruit/Adafruit GFX Library @ ^1.11.9
     adafruit/Adafruit SSD1306 @ ^2.5.9
     schreibfaul1/ESP32-audioI2S @ ^3.0.0