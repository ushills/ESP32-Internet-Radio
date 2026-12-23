# ESP32-S3 Internet Radio

A compact, low-flash-wear Wi-Fi Internet Radio built on the **ESP32-S3** featuring I2S audio output (PCM5102A line-out by default, with an optional MAX98357A Class-D mono amplifier), a 128×64 I2C OLED display, a single rotary encoder with multi-stage press-and-hold controls, and a responsive browser-based Web UI with live Radio-Browser directory search, `.m3u`/`.pls` resolution, and OTA firmware updates.

---

## Features

* **Single-Knob Multi-Stage Control:**
  * **Turn:** Adjust volume (`0–21`) or scroll menus.
  * **Push & Turn:** Skip directly to the Next / Previous station.
  * **Short Click:** Wake from Standby, open the **Favorites** menu (with 5-second auto-select), or select a menu item.
  * **Hold 1.0s – 2.9s:** Save or remove the active station from Favorites (or exit the current menu).
  * **Hold 3.0s – 9.9s:** Turn radio off into dimmed **Standby Clock** mode (burn-in protected with pixel-shifting clock & 30s auto-dim).
  * **Hold 10.0s+:** Full **Factory Hard Reset** (clears Wi-Fi, NVS settings, and saved stations, then boots into Captive Portal setup mode).
* **Minimal Flash Wear:** Volume and active channel index live strictly in RAM across Standby cycles and reset to a safe boot volume (`6/21`) on cold power-up. Only infrequent settings (Favorites, Channels, API URL, Timezone, MAX98357A gain when selected, Hostname, Wi-Fi) are written to NVS / LittleFS.
* **Resilient Audio Streaming:** Supports MP3, AAC/AAC+, M4A, and WAV streams, plus FLAC when PSRAM is available. OGG/Vorbis and Opus are filtered because the bundled decoder does not support them. Failed streams are retried with progressive backoff (`1.5s → 3s → 6s → 10s → 15s`) before advancing through the station list; `.m3u`/`.pls` playlist extraction and pop-free hardware muting are also supported.
* **Selectable Audio and Display Hardware:** Choose PCM5102A or MAX98357A audio output and SSD1306 or SH1106 OLED in `include/config.h`. Rotate the OLED by 180° from the web portal settings. Pin 7 mutes either audio device; hardware gain controls are available only for MAX98357A.
* **Zero-Reload AJAX Web Dashboard:** Accessible via `http://<hostname>.local` or IP address to manage favorites, search global verified streams, adjust MAX98357A gain (when selected) and timezone, back up/restore `stations.json`, reset Wi-Fi or perform a confirmed full factory reset, monitor SRAM/PSRAM/LittleFS health, and flash OTA updates. Station-list refreshes discover Radio Browser servers through its SRV record, randomize the order, and retry other servers if a request fails.

---

## Bill of Materials (BOM)

| Component | Specification | Notes |
| :--- | :--- | :--- |
| **Microcontroller** | ESP32-S3 DevKitC-1 (N8R8 or N16R8 recommended) | PSRAM is automatically utilized for large JSON directory syncs |
| **Audio Output** | PCM5102A I2S DAC (default) or MAX98357A I2S 3W Class-D Mono Amp | PCM5102A provides line-level output; MAX98357A drives a speaker and supports `6dB` / `9dB` hardware gain |
| **Speaker** | 4 Ω 3 W or 8 Ω 3 W Full-Range Speaker | Required only for MAX98357A; PCM5102A is line-out |
| **Display** | 0.96" or 1.3" SSD1306 or SH1106 I2C OLED (`128×64`, `0x3C`) | 4-pin (`VCC`, `GND`, `SCL`, `SDA`) |
| **Rotary Encoder** | KY-040 Rotary Encoder Module (or bare EC11) | Quadrature encoder with integrated push-switch (`SW`) |
| **Resistors (MAX98357A only)** | `1 × 10 kΩ`, `1 × 20 kΩ`, and `1 × 100 kΩ` (1/4 W) | `10 kΩ` pull-down on `GAIN`; `100 kΩ` + `20 kΩ` divider on `SD` for `(L+R)/2` mono mix |
| **Decoupling Capacitor (MAX98357A only)** | `100 µF` – `470 µF` Electrolytic Capacitor (`≥ 10 V`) | Place across `5V` and `GND` near the amplifier to reduce brownouts on bass peaks |

### Hardware Selection

Select the display and audio output with one of the PlatformIO build environments:

| PlatformIO environment | Display | Audio output |
| :--- | :--- | :--- |
| `esp32-s3-ssd1306-pcm5102a` | SSD1306 | PCM5102A |
| `esp32-s3-ssd1306-max98357a` | SSD1306 | MAX98357A |
| `esp32-s3-sh1106-pcm5102a` | SH1106 | PCM5102A |
| `esp32-s3-sh1106-max98357a` | SH1106 | MAX98357A |

The defaults are SSD1306 and PCM5102A. Both audio outputs use GPIO 4 (`DOUT`), GPIO 5 (`BCLK`), and GPIO 6 (`LRC`). GPIO 7 is the mute/enable control for either output (`LOW` mutes; `HIGH` enables). GPIO 13 and the gain controls apply only to MAX98357A.

---

## Wiring & Pinout Guide

### Master GPIO Pinout Table

| Peripheral | Module Pin | ESP32-S3 GPIO | Connection Type | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **SSD1306 / SH1106 OLED** | `VCC` | `3V3` | Power | 3.3 V logic & supply |
| | `GND` | `GND` | Ground | Common ground |
| | `SDA` | `GPIO 8` | Direct Wire | I2C Data |
| | `SCL` | `GPIO 9` | Direct Wire | I2C Clock |
| **PCM5102A / MAX98357A** | `DIN` | `GPIO 4` | Direct Wire | I2S Serial Data (`I2S_DOUT`) |
| | `BCK` / `BCLK` | `GPIO 5` | Direct Wire | I2S Bit Clock (`I2S_BCLK`) |
| | `LCK` / `LRC` | `GPIO 6` | Direct Wire | I2S Left/Right Word Clock (`I2S_LRC`) |
| **PCM5102A DAC** | `XSMT` | `GPIO 7` | Direct Wire | `LOW` = mute, `HIGH` = enabled; connect DAC line outputs to an amplifier or line input, not directly to a speaker |
| **MAX98357A Amp** | `VIN` | `5V` (`VBUS`) | Power | Connect to `5V` for full 3 W output (add `100–470 µF` cap to `GND`) |
| | `GND` | `GND` | Ground | Common ground |
| | `SD` | `GPIO 7` | **`100 kΩ` + `20 kΩ` Divider** | MAX98357A-only divider described below; `0 V` = shutdown |
| | `GAIN` | `GPIO 13` | **Direct + `10 kΩ` to `GND`** | MAX98357A-only: `HIGH` / `3.3 V` = `6dB`, `Hi-Z` / `~0.21 V` = `9dB` |
| | `SPK +` / `SPK -` | Speaker `+` / `-` | Direct Wire | Bridge-Tied Load (BTL) output — **never connect either speaker terminal to `GND`** |
| **KY-040 Encoder** | `+` (`VCC`) | `3V3` | Power | **Must use `3V3` (not `5V`)** to keep `CLK`/`DT` pull-ups at 3.3 V safe levels |
| | `GND` | `GND` | Ground | Common ground |
| | `CLK` (`A`) | `GPIO 10` | Direct Wire | Interrupt-driven quadrature channel A |
| | `DT` (`B`) | `GPIO 11` | Direct Wire | Interrupt-driven quadrature channel B |
| | `SW` | `GPIO 12` | Direct Wire | Pushbutton to `GND` (uses internal `INPUT_PULLUP` + 35 ms debounce) |

---

## Specific Circuit & Wiring Notes

### 1. Bridging the `5V IN-OUT` Solder Pads on the ESP32-S3
Many ESP32-S3 DevKitC-1 boards include a reverse-protection Schottky diode between the USB `VBUS` rail and the `5V` (`5VIN`) header pin, with a pair of exposed **`IN-OUT` (or `5V IN-OUT`) solder jumper pads** on the underside or edge of the PCB:
* **Why bridge it?** Without bridging `IN-OUT`, the `5V` pin is isolated from USB `VBUS` when powering externally—or experiences a voltage drop across the diode when powering the MAX98357A amplifier from USB.
* **How to connect:** Apply a small solder bridge across the **`5V IN-OUT`** pads on the ESP32-S3 board. This connects `VBUS` directly to the `5V` pin so you can either:
  * Power both the ESP32-S3 and the MAX98357A from a single USB-C cable at full 5 V, **or**
  * Feed a regulated external **5 V DC** supply directly into the `5V` header pin to power the entire radio without needing USB connected.
* **Safety Warning:** Because bridging `IN-OUT` bypasses the reverse-current protection diode, **never connect an external 5 V power supply to the `5V` pin at the same time as plugging in a USB-C cable to a PC**.

### 2. MAX98357A `GAIN` Pin (`6 dB` Default / `9 dB` Boost)
This section applies only when `AUDIO_OUTPUT_TYPE` is `AUDIO_OUTPUT_MAX98357A`. The PCM5102A line-out does not use GPIO 13 or hardware gain.
Compact purple MAX98357A breakout clones leave the onboard `GAIN` bias pads unpopulated, so `GAIN` floats unless controlled externally:
* **Wiring:** Connect **`GPIO 13`** directly to **`GAIN`**, and connect a **`10 kΩ` resistor** between **`GAIN`** and **`GND`**.
* **How it works:**
  * **6 dB (Default):** Firmware sets `GPIO 13` to `OUTPUT HIGH` (`3.30 V`), selecting the quieter **6 dB** gain—ideal for fine volume control at desk or bedroom levels.
  * **9 dB (Boost):** Firmware sets `GPIO 13` to `INPUT` (High-Z), letting the `10 kΩ` pull-down hold `GAIN` at `~0.21 V` for the louder **9 dB** (+3 dB boost) mode.

### 3. MAX98357A `SD` Pin (`100 kΩ` / `20 kΩ` Voltage Divider for `(L+R)/2` Mono Mix)
This divider is only for MAX98357A. For PCM5102A, connect `XSMT` directly to GPIO 7 for mute control and omit the MAX98357A `SD` divider and `GAIN` wiring.
The MAX98357A `SD` pin selects both shutdown state and audio channel mixing based on pin voltage:
* `< 0.16 V`: Amplifier shut down (`< 1 µA`)
* `0.16 V – 0.77 V`: **`(Left + Right) / 2` stereo-average mono output**
* `0.77 V – 1.40 V`: Right channel only
* `> 1.40 V`: Left channel only

Because purple MAX98357A clone boards omit the onboard `100 kΩ` pull-down resistor on `SD`, driving `GPIO 7` directly (`3.3 V`) selects Left channel only, while a symmetric `100 kΩ / 100 kΩ` divider outputs `~1.26 V` (Right channel only).
* **Wiring:** Place a **`100 kΩ` resistor** between **`GPIO 7`** (`3.3 V`) and **`SD`**, and a **`20 kΩ` resistor** between **`SD`** and **`GND`**.
* **Result:** Accounting for the MAX98357A's internal `~310 kΩ` input bias impedance, `SD` sits at **`~0.52 V – 0.55 V`** when `GPIO 7` is `HIGH`—squarely inside the `0.16 V – 0.77 V` `(Left + Right) / 2` mono-mix window—and drops to **`0.00 V`** in Standby to shut down the amplifier cleanly.

### 4. KY-040 Rotary Encoder Voltage Safety
* Connect the KY-040 `+` pin strictly to **`3V3`**, **never `5V`**. The KY-040 PCB includes onboard `10 kΩ` pull-up resistors to `+` on `CLK` and `DT`; powering it from `5V` would pull `GPIO 10` and `GPIO 11` above the ESP32-S3's 3.6 V maximum rating.
* Most KY-040 boards omit the pull-up resistor on `SW`; the firmware enables `INPUT_PULLUP` on `GPIO 12` automatically.

### 5. Power Supply & Decoupling (MAX98357A)
* Power the MAX98357A `VIN` from the ESP32-S3 **`5V`** pin (rather than `3V3`) so sudden audio transients do not dip the 3.3 V rail and brown out the ESP32-S3 or Wi-Fi radio.
* Place a **`100 µF` to `470 µF` electrolytic capacitor** directly across `5V` and `GND` close to the amplifier breakout board (`+` stripe to `5V`, `-` stripe to `GND`).

---

## Flashing Firmware

This repository includes a pre-configured `platformio.ini` with all required library dependencies and LittleFS partition settings.

### Option A: Initial Flash via USB (PlatformIO)
1. Clone this repository and open the folder in **VS Code** with the **PlatformIO IDE** extension installed.
2. *(Important if `5V IN-OUT` is bridged)* Disconnect any external 5 V power supply from the `5V` pin before plugging the ESP32-S3 into your computer via USB-C.
3. Run `pio run` to build all four hardware variants and automatically download dependencies. To build just one variant, use `pio run -e esp32-s3-sh1106-max98357a` (replace the environment with the desired row in the table above).
4. Upload a selected variant with `pio run -e esp32-s3-sh1106-max98357a -t upload`.
   * *Tip:* If the board does not enter bootloader mode automatically, hold the **`BOOT`** button on the ESP32-S3, tap **`RST`**, and release **`BOOT`** once upload begins.

### Option B: Wireless Browser OTA Update
Once the radio is running on your Wi-Fi network, future updates do not require a USB cable:
1. Build the desired variant in PlatformIO (`pio run -e <environment>`). Each environment contains the standard `.pio/build/<environment>/firmware.bin` and a descriptively named copy such as `.pio/build/esp32-s3-sh1106-max98357a/firmware_sh1106_max98357a.bin`.
2. Open the radio's Web UI (`http://<hostname>.local` or its IP address) and expand **Settings**.
3. Under **Firmware Update (OTA)**, select `firmware.bin` and click **Upload & Flash firmware.bin**.
4. The OLED will display `OTA UPDATING...` and reboot automatically once flashing completes (preserving your saved Wi-Fi credentials, favorites, and settings).
5. The new firmware must run its main loop for 30 seconds to be marked valid. If it crashes or resets before then, the ESP32-S3 OTA bootloader rolls back to the previous firmware. This requires the configured dual-OTA partition table and rollback-enabled bootloader.

---

## First-Time Wi-Fi Setup

1. On first boot (with no saved Wi-Fi credentials), the OLED displays **`WIFI SETUP MODE`** along with a unique AP SSID (e.g. `esp32-radio-7D3E`).
2. Connect your phone or PC to that Wi-Fi network; a captive portal opens automatically (or navigate to `http://192.168.4.1`).
3. Enter your **2.4 GHz Wi-Fi SSID**, **Password**, and an optional custom **mDNS Hostname** (e.g. `kitchen-radio`), then click **Save & Connect**.
4. Once connected, the radio boots into **Standby Clock** mode. Click the rotary knob once to start playing, and visit `http://kitchen-radio.local` (or the IP shown on the OLED) to manage stations and settings.