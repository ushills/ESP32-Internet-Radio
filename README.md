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
| **Audio Amplifier** | MAX98357A I2S 3W Class-D Mono Amp Breakout | Software-selectable `6dB` / `9dB` hardware gain |
| **Speaker** | 4 Ω 3 W or 8 Ω 3 W Full-Range Speaker | 4 Ω delivers up to 3.2 W at 5 V |
| **Display** | 0.96" or 1.3" SSD1306 I2C OLED (`128×64`, `0x3C`) | 4-pin (`VCC`, `GND`, `SCL`, `SDA`) |
| **Rotary Encoder** | KY-040 Rotary Encoder Module (or bare EC11) | Quadrature encoder with integrated push-switch (`SW`) |
| **Resistors (×3)** | `1 × 10 kΩ`, `1 × 20 kΩ`, and `1 × 100 kΩ` (1/4 W) | `10 kΩ` pull-down on `GAIN` (`6dB`/`9dB` mode); `100 kΩ` + `20 kΩ` divider on `SD` (`~0.55 V` `(L+R)/2` mono mix) |
| **Decoupling Capacitor** | `100 µF` – `470 µF` Electrolytic Capacitor (`≥ 10 V`) | Placed across `5V` and `GND` near the MAX98357A to prevent brownouts on bass peaks |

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
| | `SD` | `GPIO 7` | **`100 kΩ` + `20 kΩ` Divider** | `100 kΩ` from `GPIO 7` to `SD`, plus `20 kΩ` from `SD` to `GND` (`~0.55 V` = `(L+R)/2` mono mix; `0 V` = Shutdown) |
| | `GAIN` | `GPIO 13` | **Direct + `10 kΩ` to `GND`** | `GPIO 13` direct to `GAIN`, plus `10 kΩ` from `GAIN` to `GND` (`HIGH` / `3.3 V` = `6dB` default, `Hi-Z` / `~0.21 V` = `9dB` boost) |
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
Compact purple MAX98357A breakout clones leave the onboard `GAIN` bias pads unpopulated, so `GAIN` floats unless controlled externally:
* **Wiring:** Connect **`GPIO 13`** directly to **`GAIN`**, and connect a **`10 kΩ` resistor** between **`GAIN`** and **`GND`**.
* **How it works:**
  * **6 dB (Default):** Firmware sets `GPIO 13` to `OUTPUT HIGH` (`3.30 V`), selecting the quieter **6 dB** gain—ideal for fine volume control at desk or bedroom levels.
  * **9 dB (Boost):** Firmware sets `GPIO 13` to `INPUT` (High-Z), letting the `10 kΩ` pull-down hold `GAIN` at `~0.21 V` for the louder **9 dB** (+3 dB boost) mode.

### 3. MAX98357A `SD` Pin (`100 kΩ` / `20 kΩ` Voltage Divider for `(L+R)/2` Mono Mix)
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

### 5. Power Supply & Decoupling
* Power the MAX98357A `VIN` from the ESP32-S3 **`5V`** pin (rather than `3V3`) so sudden audio transients do not dip the 3.3 V rail and brown out the ESP32-S3 or Wi-Fi radio.
* Place a **`100 µF` to `470 µF` electrolytic capacitor** directly across `5V` and `GND` close to the amplifier breakout board (`+` stripe to `5V`, `-` stripe to `GND`).

---

## Flashing Firmware

This repository includes a pre-configured `platformio.ini` with all required library dependencies and LittleFS partition settings.

### Option A: Initial Flash via USB (PlatformIO)
1. Clone this repository and open the folder in **VS Code** with the **PlatformIO IDE** extension installed.
2. *(Important if `5V IN-OUT` is bridged)* Disconnect any external 5 V power supply from the `5V` pin before plugging the ESP32-S3 into your computer via USB-C.
3. Click **PlatformIO: Build** (`pio run`) to compile the firmware and automatically download dependencies.
4. Click **PlatformIO: Upload** (`pio run -t upload`) to flash the firmware over USB.
   * *Tip:* If the board does not enter bootloader mode automatically, hold the **`BOOT`** button on the ESP32-S3, tap **`RST`**, and release **`BOOT`** once upload begins.

### Option B: Wireless Browser OTA Update
Once the radio is running on your Wi-Fi network, future updates do not require a USB cable:
1. Build the firmware binary in PlatformIO (`pio run`), which outputs `.pio/build/<env>/firmware.bin`.
2. Open the radio's Web UI (`http://<hostname>.local` or its IP address) and expand **Settings**.
3. Under **Firmware Update (OTA)**, select `firmware.bin` and click **Upload & Flash firmware.bin**.
4. The OLED will display `OTA UPDATING...` and reboot automatically once flashing completes (preserving your saved Wi-Fi credentials, favorites, and settings).

---

## First-Time Wi-Fi Setup

1. On first boot (with no saved Wi-Fi credentials), the OLED displays **`WIFI SETUP MODE`** along with a unique AP SSID (e.g. `esp32-radio-7D3E`).
2. Connect your phone or PC to that Wi-Fi network; a captive portal opens automatically (or navigate to `http://192.168.4.1`).
3. Enter your **2.4 GHz Wi-Fi SSID**, **Password**, and an optional custom **mDNS Hostname** (e.g. `kitchen-radio`), then click **Save & Connect**.
4. Once connected, the radio boots into **Standby Clock** mode. Click the rotary knob once to start playing, and visit `http://kitchen-radio.local` (or the IP shown on the OLED) to manage stations and settings.