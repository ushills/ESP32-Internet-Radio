#include <Arduino.h>
#include "config.h"
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Update.h>
#include <nvs_flash.h>
#include <esp_system.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>
#include <esp_heap_caps.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#if DISPLAY_TYPE == DISPLAY_TYPE_SH1106
#include <Adafruit_SH110X.h>
#else
#include <Adafruit_SSD1306.h>
#endif
#include "Audio.h"
#include <time.h>
#include <vector>

#if !defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE) || !CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#error "OTA rollback must be enabled in the ESP32 bootloader configuration"
#endif

// ==========================================
// 2. PSRAM Allocator for Large JSON Payloads
// ==========================================
struct PsramJsonAllocator : ArduinoJson::Allocator {
  void* allocate(size_t size) override {
    if (psramFound()) {
      void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (p) return p;
    }
    return malloc(size);
  }
  void deallocate(void* ptr) override {
    free(ptr);
  }
  void* reallocate(void* ptr, size_t new_size) override {
    if (psramFound()) {
      void* p = heap_caps_realloc(ptr, new_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (p) return p;
    }
    return realloc(ptr, new_size);
  }
};
PsramJsonAllocator psramAllocator;

// ==========================================
// 3. Data Structures & Global State
// ==========================================
struct Station {
  String name;
  String url;
  bool isFavorite;
  bool isCustom;
};

struct StreamCheckResult {
  bool ok;
  String resolvedUrl;
  String errorMsg;
};

std::vector<Station> stations;
#if DISPLAY_TYPE == DISPLAY_TYPE_SH1106
Adafruit_SH1106G display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
#else
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
#endif
Audio audio;
Preferences prefs;
WebServer server(80);
DNSServer dnsServer;

// RAM-only volatile playback state (persists across Standby, safe default on cold boot)
int currentIndex           = 0;
int currentVolume          = DEFAULT_BOOT_VOL;
int pendingTuneIdx         = -1;     // Deferred station index so HTTP handlers never block on I2S

// Flash-persisted infrequent configuration
bool apSetupMode   = false;
bool isStandby     = true;   // Start in Standby on power-up
bool standbyClock  = true;   // Show dimmed clock in Standby (toggleable)
bool displayRotated180 = false;
int gainMode       = 0;      // MAX98357A hardware gain mode; unused with PCM5102A
bool isLive        = false;
String currentTrack = "";
String ipAddressStr = "";
String hostnameStr  = "";
String apiUrlStr    = DEFAULT_API_URL;
String timezoneStr  = DEFAULT_TZ;

// Dynamic Heap Watchdog Thresholds & Telemetry
uint32_t memAutoReclaimCount        = 0;

// Stream Watchdog, Progressive Backoff & Dead-Stream Protection
unsigned long tuneStartTime      = 0;
unsigned long lastStreamDataTime = 0;
unsigned long reconnectAtTime    = 0;
int reconnectAttempts            = 0;
bool streamDead                  = false;
size_t failedStationCount        = 0;
bool pendingAdjacentTune         = false;
unsigned long adjacentTuneQueuedAt = 0;
const unsigned long ADJACENT_FAILOVER_NOTICE_MS = 1200;

// OLED Auto-Dimmer & Scrolling Marquee State
unsigned long lastUiActivityTime = 0;
bool oledIsDimmed                = false;

String lastMarqueeSource         = "";
int marqueeOffset                = 0;
unsigned long lastMarqueeStepMs  = 0;

// UI Menu State Machine
enum UiScreen {
  SCREEN_PLAYER,
  SCREEN_FAV_LIST,
  SCREEN_TOP100_LIST,
  SCREEN_SETUP_MENU
};

UiScreen currentScreen = SCREEN_PLAYER;
int menuCursor = 0;
std::vector<int> filteredIndices;

// 5-Second Auto-Select Timer for Favorites List
unsigned long favMenuLastActivity = 0;
// Multi-Stage Button Timing & Debounce Constants
bool btnIsPressed             = false;
bool turnedWhilePressed       = false;
bool mutedForHold             = false;
int lastRawSwState            = HIGH;
unsigned long lastSwEdgeTime  = 0;
unsigned long btnPressTime    = 0;
unsigned long lastHoldDrawMs  = 0;
int holdStage                 = 0;
int lastStandbyClockMinute    = -1;
bool firmwarePendingValidation = false;
unsigned long firmwareValidationStart = 0;
const unsigned long FIRMWARE_VALIDATION_DELAY_MS = 30000;

// Interrupt-Driven Quadrature Encoder Decoder (Gray-Code State Table)
const int8_t ENC_STATES[] = {
   0, -1,  1,  0,
   1,  0,  0, -1,
  -1,  0,  0,  1,
   0,  1, -1,  0
};
volatile uint8_t encPrevNext = 0;
volatile int8_t  encStore    = 0;
volatile int     encDelta    = 0;

void IRAM_ATTR readEncoderISR() {
  encPrevNext <<= 2;
  if (digitalRead(ENC_CLK)) encPrevNext |= 0x02;
  if (digitalRead(ENC_DT))  encPrevNext |= 0x01;
  encPrevNext &= 0x0F;

  int8_t step = ENC_STATES[encPrevNext];
  if (step != 0) {
    encStore += step;
    if (encStore >= 4) {
      encDelta++;
      encStore = 0;
    } else if (encStore <= -4) {
      encDelta--;
      encStore = 0;
    }
  }
}

// Forward Declarations
bool saveStationsToFS();
bool saveStationsToFS(const std::vector<Station>& entries);
void loadStationsFromFS();
void syncTop100IfDue(bool force = false);
void tuneToStation(int idx, bool isRetry = false);
void renderScreen(const char* toastMsg = nullptr);
void renderStandbyClock();
void enterStandby();
void wakeFromStandby();
void performHardReset();
void beginFirmwareValidation();
void validateFirmwareIfReady();
void openFavoritesMenu();
void applyHardwareGain(int mode);
void setOledDimmed(bool dim);
void wakeOledDisplay();
void optimizeMemory(bool aggressive = false);
void checkAndReclaimMemory();
StreamCheckResult validateAndResolveStream(const String& rawUrl);
String stationUrlKey(const String& rawUrl);
void markCurrentStationFailed(const char* reason);

class ScopedPlaybackPause {
public:
  ScopedPlaybackPause()
    : wasPlaying_(!isStandby && !stations.empty()),
      wasMuted_(digitalRead(AUDIO_MUTE) == LOW) {
    if (!wasPlaying_) return;

    if (currentIndex >= 0 && currentIndex < static_cast<int>(stations.size())) {
      savedUrl_ = stations[currentIndex].url;
    }
    digitalWrite(AUDIO_MUTE, LOW);
    audio.stopSong();
    isLive = false;
    reconnectAtTime = 0;
  }

  ~ScopedPlaybackPause() {
    if (!wasPlaying_ || isStandby || stations.empty()) return;

    int resumeIndex = -1;
    if (savedUrl_.length() > 0) {
      const String savedKey = stationUrlKey(savedUrl_);
      for (size_t i = 0; i < stations.size(); i++) {
        if (stationUrlKey(stations[i].url) == savedKey) {
          resumeIndex = static_cast<int>(i);
          break;
        }
      }
    }
    if (resumeIndex < 0) resumeIndex = 0;
    tuneToStation(resumeIndex, false);
    if (wasMuted_) digitalWrite(AUDIO_MUTE, LOW);
  }

private:
  bool wasPlaying_;
  bool wasMuted_;
  String savedUrl_;
};

// ==========================================
// 4. Stream Compatibility, Live URL Validator & Memory Helpers
// ==========================================
void optimizeMemory(bool aggressive) {
  for (auto& st : stations) {
    st.name.trim();
    st.url.trim();
  }
  stations.shrink_to_fit();

  if (currentScreen != SCREEN_FAV_LIST) {
    filteredIndices.clear();
    filteredIndices.shrink_to_fit();
  }

  if (isStandby || !isLive || aggressive) {
    currentTrack = String();
  }
}

void checkAndReclaimMemory() {
  uint32_t freeHeap = ESP.getFreeHeap();
  uint32_t maxBlock = ESP.getMaxAllocHeap();

  if (freeHeap < HEAP_WARN_BYTES || maxBlock < MAX_ALLOC_WARN_BYTES) {
    Serial.printf("[MEM] Low heap detected (Free: %u B, MaxBlock: %u B) -> reclaiming...\n", freeHeap, maxBlock);
    optimizeMemory(false);

    if (ESP.getFreeHeap() < HEAP_WARN_BYTES || ESP.getMaxAllocHeap() < MAX_ALLOC_WARN_BYTES) {
      optimizeMemory(true);
    }

    memAutoReclaimCount++;
    Serial.printf("[MEM] After reclaim -> Free: %u B, MaxBlock: %u B\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  }
}

bool isCompatibleCodec(const String& rawCodec) {
  String c = rawCodec;
  c.trim();
  c.toUpperCase();
  if (c.length() == 0 || c == "UNKNOWN") return false;
  return (
    c.indexOf("MP3") >= 0 ||
    c.indexOf("AAC") >= 0 ||
    c.indexOf("M4A") >= 0 ||
    (c.indexOf("FLAC") >= 0 && psramFound()) ||
    c.indexOf("WAV") >= 0
  );
}

bool isCompatibleStreamUrl(const String& url) {
  if (!url.startsWith("http://") && !url.startsWith("https://")) return false;
  if (url.length() < 11 || url.length() > 320) return false;
  if (url.indexOf(' ') >= 0) return false;

  String lower = url;
  lower.toLowerCase();
  int suffixPos = lower.indexOf('?');
  int fragmentPos = lower.indexOf('#');
  if (fragmentPos >= 0 && (suffixPos < 0 || fragmentPos < suffixPos)) suffixPos = fragmentPos;
  if (suffixPos >= 0) lower = lower.substring(0, suffixPos);

  if (lower.endsWith(".m3u8") || lower.endsWith(".pls") || lower.endsWith(".asx") ||
      lower.endsWith(".wma") || lower.endsWith(".ogg") || lower.endsWith(".opus") ||
      lower.endsWith(".oga") || lower.endsWith(".vorbis") ||
      (lower.endsWith(".flac") && !psramFound())) {
    return false;
  }
  return true;
}

String stationUrlKey(const String& rawUrl) {
  String url = rawUrl;
  url.trim();

  int fragmentStart = url.indexOf('#');
  if (fragmentStart >= 0) url.remove(fragmentStart);

  int schemeEnd = url.indexOf("://");
  if (schemeEnd < 0) {
    url.toLowerCase();
    return url;
  }

  String scheme = url.substring(0, schemeEnd);
  scheme.toLowerCase();
  const size_t authorityStart = schemeEnd + 3;
  size_t authorityEnd = url.length();
  for (char delimiter : {'/', '?', '#'}) {
    int delimiterIndex = url.indexOf(delimiter, authorityStart);
    if (delimiterIndex >= 0 && static_cast<size_t>(delimiterIndex) < authorityEnd) {
      authorityEnd = delimiterIndex;
    }
  }

  String authority = url.substring(authorityStart, authorityEnd);
  String userInfo;
  int userInfoEnd = authority.lastIndexOf('@');
  if (userInfoEnd >= 0) {
    userInfo = authority.substring(0, userInfoEnd + 1);
    authority.remove(0, userInfoEnd + 1);
  }

  String host;
  String port;
  if (authority.startsWith("[")) {
    int bracketEnd = authority.indexOf(']');
    if (bracketEnd >= 0) {
      host = authority.substring(0, bracketEnd + 1);
      port = authority.substring(bracketEnd + 1);
    } else {
      host = authority;
    }
  } else {
    int colon = authority.lastIndexOf(':');
    if (colon >= 0 && authority.indexOf(':') == colon) {
      host = authority.substring(0, colon);
      port = authority.substring(colon);
    } else {
      host = authority;
    }
  }
  host.toLowerCase();

  if ((scheme == "http" && port == ":80") ||
      (scheme == "https" && port == ":443")) {
    port = "";
  }

  String remainder = url.substring(authorityEnd);
  if (remainder.length() == 0 || remainder[0] == '?') {
    remainder = "/" + remainder;
  }

  return scheme + "://" + userInfo + host + port + remainder;
}

bool appendOrMergeStation(std::vector<Station>& list, const Station& incoming) {
  const String incomingKey = stationUrlKey(incoming.url);
  for (Station& existing : list) {
    if (stationUrlKey(existing.url) == incomingKey) {
      existing.isFavorite = existing.isFavorite || incoming.isFavorite;
      existing.isCustom = existing.isCustom || incoming.isCustom;
      return false;
    }
  }

  if (list.size() >= MAX_STATIONS) return false;
  list.push_back(incoming);
  return true;
}

bool isSupportedAudioMime(const String& rawMime) {
  String m = rawMime;
  m.trim();
  m.toLowerCase();
  if (m.length() == 0) return true; // Raw SHOUTcast/Icecast servers sometimes omit Content-Type

  // Reject HTML error pages, JSON API responses, or HLS playlists
  if (m.indexOf("text/html") >= 0 ||
      m.indexOf("application/json") >= 0 ||
      m.indexOf("application/xml") >= 0 ||
      m.indexOf("mpegurl") >= 0 ||
      m.indexOf("ogg") >= 0 ||
      m.indexOf("opus") >= 0 ||
      m.indexOf("vorbis") >= 0 ||
      m.indexOf("wma") >= 0 ||
      (m.indexOf("flac") >= 0 && !psramFound())) {
    return false;
  }

  return (
    m.indexOf("mpeg") >= 0 ||
    m.indexOf("mp3") >= 0 ||
    m.indexOf("aac") >= 0 ||
    m.indexOf("mp4") >= 0 ||
    m.indexOf("m4a") >= 0 ||
    m.indexOf("wav") >= 0 ||
    m.indexOf("flac") >= 0 ||
    m.indexOf("octet-stream") >= 0
  );
}

// Validates syntax, resolves .m3u/.pls playlists, and probes HTTP headers before saving/tuning
StreamCheckResult validateAndResolveStream(const String& rawUrl) {
  String clean = rawUrl;
  clean.trim();

  if (!clean.startsWith("http://") && !clean.startsWith("https://")) {
    return { false, "", "URL must start with http:// or https://" };
  }
  if (clean.indexOf(' ') >= 0 || clean.length() < 11 || clean.length() > 320) {
    return { false, "", "Malformed URL format" };
  }

  String lower = clean;
  lower.toLowerCase();
  int qPos = lower.indexOf('?');
  String base = (qPos >= 0) ? lower.substring(0, qPos) : lower;

  if (base.endsWith(".m3u8") || base.endsWith(".asx") || base.endsWith(".wma")) {
    return { false, "", "HLS (.m3u8) / WMA streams are not supported" };
  }

  // Step 1: If URL points to an .m3u or .pls playlist, extract the first direct stream URL
  if (base.endsWith(".m3u") || base.endsWith(".pls")) {
    esp_task_wdt_reset();
    HTTPClient plsHttp;
    WiFiClientSecure plsSecure;
    plsSecure.setInsecure();

    if (clean.startsWith("https://")) {
      if (ESP.getMaxAllocHeap() < TLS_MIN_BLOCK_BYTES) {
        return { false, "", "Low RAM for HTTPS playlist; use http:// URL" };
      }
      plsHttp.begin(plsSecure, clean);
    } else {
      plsHttp.begin(clean);
    }

    plsHttp.setUserAgent("ESP32S3-InternetRadio/5.4");
    plsHttp.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    plsHttp.setTimeout(4000);

    int code = plsHttp.GET();
    esp_task_wdt_reset();

    if (code != 200) {
      plsHttp.end();
      return { false, "", "Playlist unreachable (HTTP " + String(code) + ")" };
    }

    String body = plsHttp.getString();
    plsHttp.end();

    String extracted = "";
    int start = 0;
    while (start < (int)body.length()) {
      int end = body.indexOf('\n', start);
      if (end < 0) end = body.length();
      String line = body.substring(start, end);
      line.trim();
      start = end + 1;

      if (line.length() == 0 || line.startsWith("#")) continue;
      if (line.startsWith("File1=") || line.startsWith("file1=")) {
        line = line.substring(6);
        line.trim();
      }
      if (line.startsWith("http://") || line.startsWith("https://")) {
        extracted = line;
        break;
      }
    }

    if (extracted.length() == 0) {
      return { false, "", "No valid stream URL found inside playlist" };
    }
    clean = extracted;
  }

  if (!isCompatibleStreamUrl(clean)) {
    return { false, "", "Unsupported stream format inside playlist" };
  }

  // Step 2: Live header probe (connects, checks HTTP status + Content-Type, closes immediately)
  esp_task_wdt_reset();
  HTTPClient http;
  WiFiClientSecure secureClient;
  secureClient.setInsecure();

  if (clean.startsWith("https://")) {
    if (ESP.getMaxAllocHeap() < TLS_MIN_BLOCK_BYTES) {
      return { false, "", "Low RAM for HTTPS probe; try http:// URL" };
    }
    http.begin(secureClient, clean);
  } else {
    http.begin(clean);
  }

  const char* headerKeys[] = { "Content-Type", "icy-name", "icy-br" };
  http.collectHeaders(headerKeys, 3);
  http.setUserAgent("ESP32S3-InternetRadio/5.4");
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(4500);
  http.addHeader("Icy-MetaData", "1");

  int httpCode = http.GET();
  esp_task_wdt_reset();

  if (httpCode <= 0) {
    http.end();
    return { false, "", "Connection failed (" + http.errorToString(httpCode) + ")" };
  }

  if (httpCode != 200 && httpCode != 206) {
    http.end();
    return { false, "", "Stream rejected request (HTTP " + String(httpCode) + ")" };
  }

  String contentType = http.header("Content-Type");
  String icyName     = http.header("icy-name");
  http.end(); // Close socket immediately without downloading endless audio stream

  if (icyName.length() == 0 && !isSupportedAudioMime(contentType)) {
    return { false, "", "Not an audio stream (" + contentType + ")" };
  }

  Serial.printf("[CHECK] Verified stream OK: %s (Type: %s)\n", clean.c_str(), contentType.c_str());
  return { true, clean, "" };
}

String getDefaultHostname() {
  uint64_t mac = ESP.getEfuseMac();
  uint16_t suffix = (uint16_t)((mac >> 32) & 0xFFFF);
  char buf[24];
  snprintf(buf, sizeof(buf), "esp32-radio-%04X", suffix);
  return String(buf);
}

String sanitizeHostname(const String& raw) {
  String out = "";
  for (size_t i = 0; i < raw.length() && out.length() < 32; i++) {
    char c = raw[i];
    if (isalnum(c) || c == '-') {
      out += c;
    } else if (c == ' ' || c == '_') {
      out += '-';
    }
  }
  while (out.startsWith("-")) out.remove(0, 1);
  while (out.endsWith("-")) out.remove(out.length() - 1);
  if (out.length() == 0) out = getDefaultHostname();
  return out;
}

void setOledDimmed(bool dim) {
  if (oledIsDimmed == dim) return;
  oledIsDimmed = dim;
#if DISPLAY_TYPE == DISPLAY_TYPE_SH1106
  display.setContrast(dim ? 0x05 : 0xCF);
#else
  display.ssd1306_command(SSD1306_SETCONTRAST);
  display.ssd1306_command(dim ? 0x05 : 0xCF);
#endif
}

void wakeOledDisplay() {
  lastUiActivityTime = millis();
  if (oledIsDimmed) {
    setOledDimmed(false);
  }
}

const char* getGainLabel(int mode) {
#if AUDIO_OUTPUT_TYPE == AUDIO_OUTPUT_MAX98357A
  return (mode == 0) ? "6dB" : "9dB";
#else
  (void)mode;
  return "N/A";
#endif
}

// Requires external 10k resistor between MAX98357A GAIN and GND
void applyHardwareGain(int mode) {
#if AUDIO_OUTPUT_TYPE == AUDIO_OUTPUT_MAX98357A
  gainMode = constrain(mode, 0, 1);
  if (gainMode == 0) {
    // 6dB (Default, quieter): Drive HIGH (3.3V)
    pinMode(AMP_GAIN, OUTPUT);
    digitalWrite(AMP_GAIN, HIGH);
  } else {
    // 9dB (Boost, louder): Hi-Z input allows external 10k pull-down to GND (~0.21V)
    pinMode(AMP_GAIN, INPUT);
  }
#else
  (void)mode;
  gainMode = 0;
#endif
}

void renderStandbyClock() {
  if (!standbyClock) {
    display.clearDisplay();
    display.display();
    return;
  }

  setOledDimmed(true);
  display.clearDisplay();
  display.setTextColor(DISPLAY_WHITE);

  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 100)) {
    char timeStr[6];
    snprintf(timeStr, sizeof(timeStr), "%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min);

    int offsetX = 16 + (timeinfo.tm_min % 5) * 2;
    int offsetY = 16 + ((timeinfo.tm_min / 5) % 4) * 2;

    display.setTextSize(3);
    display.setCursor(offsetX, offsetY);
    display.print(timeStr);

    char dateStr[16];
    strftime(dateStr, sizeof(dateStr), "%a %d %b", &timeinfo);
    display.setTextSize(1);
    display.setCursor(offsetX + 12, offsetY + 28);
    display.print(dateStr);
  } else {
    display.setTextSize(2);
    display.setCursor(22, 18);
    display.print("STANDBY");
    display.setTextSize(1);
    display.setCursor(22, 42);
    display.print("Syncing clock...");
  }
  display.display();
}

void enterStandby() {
  isStandby = true;
  isLive = false;
  mutedForHold = false;
  pendingTuneIdx = -1;
  reconnectAtTime = 0;

  audio.stopSong();
  digitalWrite(AUDIO_MUTE, LOW);
  optimizeMemory(true);

  setOledDimmed(false);
  display.clearDisplay();
  display.setTextColor(DISPLAY_WHITE);
  display.setTextSize(1);
  display.setCursor(36, 28);
  display.println("RADIO OFF");
  display.display();
  delay(500);

  lastStandbyClockMinute = -1;
  renderStandbyClock();
}

void wakeFromStandby() {
  isStandby = false;
  mutedForHold = false;
  currentScreen = SCREEN_PLAYER;

  noInterrupts();
  encDelta = 0;
  encStore = 0;
  interrupts();

  wakeOledDisplay();
  applyHardwareGain(gainMode);
  audio.setVolume(currentVolume);
  digitalWrite(AUDIO_MUTE, HIGH);
  delay(25);
  tuneToStation(currentIndex, false);
}

void clearFactorySettings() {
  prefs.begin("wifi", false);
  prefs.clear();
  prefs.end();
  prefs.begin("radio", false);
  prefs.clear();
  prefs.end();
  LittleFS.remove(STATIONS_FILE);
}

void performHardReset() {
  setOledDimmed(false);
  display.clearDisplay();
  display.setTextColor(DISPLAY_WHITE);
  display.setTextSize(1);
  display.setCursor(10, 20);
  display.println("HARD FACTORY RESET");
  display.setCursor(10, 36);
  display.println("Restarting...");
  display.display();

  audio.stopSong();
  digitalWrite(AUDIO_MUTE, LOW);

  clearFactorySettings();

  delay(800);
  ESP.restart();
}

// ==========================================
// 5. LittleFS Station Persistence
// ==========================================
void seedDefaultStations() {
  stations.clear();
  stations.reserve(8);
  stations.push_back({ "BBC Radio 4",    "http://stream.live.vc.bbcmedia.co.uk/bbc_radio_fourfm",  true,  true });
  stations.push_back({ "BBC World Svc",  "http://stream.live.vc.bbcmedia.co.uk/bbc_world_service", true,  true });
  stations.push_back({ "Antenne Bayern", "http://stream.antenne.de/antenne",                       true,  true });
  stations.push_back({ "Paradise Main",  "http://stream.radioparadise.com/aac-128",                true,  true });
}

bool saveStationsToFS(const std::vector<Station>& entries) {
  const char* tempFile = "/stations.json.tmp";
  File f = LittleFS.open(tempFile, "w");
  if (!f) {
    Serial.println("[FS] Could not open temporary station file for writing.");
    return false;
  }

  JsonDocument doc(&psramAllocator);
  JsonArray arr = doc.to<JsonArray>();
  for (const auto& st : entries) {
    JsonObject obj = arr.add<JsonObject>();
    obj["n"] = st.name;
    obj["u"] = st.url;
    obj["f"] = st.isFavorite;
    obj["c"] = st.isCustom;
  }
  if (doc.overflowed()) {
    Serial.println("[FS] Not enough memory to serialize station data.");
    f.close();
    LittleFS.remove(tempFile);
    return false;
  }

  size_t expectedBytes = measureJson(doc);
  size_t writtenBytes = serializeJson(doc, f);
  f.flush();
  f.close();
  if (writtenBytes != expectedBytes) {
    Serial.printf("[FS] Station write incomplete (%u/%u bytes).\n",
                  static_cast<unsigned>(writtenBytes), static_cast<unsigned>(expectedBytes));
    LittleFS.remove(tempFile);
    return false;
  }

  File check = LittleFS.open(tempFile, "r");
  bool fileComplete = check && check.size() == expectedBytes;
  if (check) check.close();
  if (!fileComplete) {
    Serial.println("[FS] Temporary station file failed size verification.");
    LittleFS.remove(tempFile);
    return false;
  }

  if (!LittleFS.rename(tempFile, STATIONS_FILE)) {
    Serial.println("[FS] Could not atomically replace station file.");
    LittleFS.remove(tempFile);
    return false;
  }
  return true;
}

bool saveStationsToFS() {
  return saveStationsToFS(stations);
}

void loadStationsFromFS() {
  stations.clear();
  if (!LittleFS.exists(STATIONS_FILE)) {
    seedDefaultStations();
    saveStationsToFS();
    return;
  }

  File f = LittleFS.open(STATIONS_FILE, "r");
  if (!f) {
    seedDefaultStations();
    return;
  }

  JsonDocument doc(&psramAllocator);
  DeserializationError err = deserializeJson(doc, f);
  f.close();

  if (err || !doc.is<JsonArray>()) {
    Serial.printf("[FS] Station file is invalid (%s); keeping it for recovery and using defaults in RAM.\n",
                  err ? err.c_str() : "expected JSON array");
    seedDefaultStations();
    return;
  }

  JsonArray arr = doc.as<JsonArray>();
  const size_t reserveCount = arr.size() < MAX_STATIONS ? arr.size() : MAX_STATIONS;
  stations.reserve(reserveCount);
  bool normalized = false;
  size_t processed = 0;
  for (JsonObject obj : arr) {
    if (processed++ >= MAX_STATIONS) {
      normalized = true;
      break;
    }

    Station st;
    st.name       = obj["n"] | "Unknown";
    st.url        = obj["u"] | "";
    st.isFavorite = obj["f"] | false;
    st.isCustom   = obj["c"] | false;
    st.name.trim();
    if (st.name.length() > MAX_STATION_NAME_LENGTH) {
      st.name.remove(MAX_STATION_NAME_LENGTH);
      normalized = true;
    }
    if (isCompatibleStreamUrl(st.url)) {
      if (!appendOrMergeStation(stations, st)) normalized = true;
    } else {
      normalized = true;
    }
  }
  if (stations.empty()) {
    seedDefaultStations();
    Serial.println("[FS] No valid stations found; using defaults in RAM.");
    return;
  }
  if (normalized && !saveStationsToFS()) {
    Serial.println("[FS] Could not persist the normalized station list.");
  }
  stations.shrink_to_fit();
}

// ==========================================
// 6. NTP Time & Radio Browser Open API
// ==========================================
void applyTimezoneNTP() {
  configTzTime(timezoneStr.c_str(), "pool.ntp.org", "time.nist.gov");
}

unsigned long getCurrentEpoch() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 4000)) return 0;
  time_t now;
  time(&now);
  return (unsigned long)now;
}

bool readDnsName(const uint8_t* packet, size_t packetLength, size_t& offset, String& name) {
  size_t cursor = offset;
  bool jumped = false;
  int labelsRead = 0;
  name = "";

  while (cursor < packetLength && labelsRead < 128) {
    uint8_t labelLength = packet[cursor];
    if ((labelLength & 0xC0) == 0xC0) {
      if (cursor + 1 >= packetLength) return false;
      size_t pointer = ((labelLength & 0x3F) << 8) | packet[cursor + 1];
      if (pointer >= packetLength) return false;
      if (!jumped) offset = cursor + 2;
      cursor = pointer;
      jumped = true;
      labelsRead++;
      continue;
    }

    if ((labelLength & 0xC0) != 0) return false;
    cursor++;
    if (labelLength == 0) {
      if (!jumped) offset = cursor;
      return true;
    }
    if (labelLength > 63 || cursor + labelLength > packetLength) return false;

    if (name.length() > 0) name += '.';
    for (uint8_t i = 0; i < labelLength; i++) {
      name += static_cast<char>(packet[cursor + i]);
    }
    cursor += labelLength;
    labelsRead++;
  }
  return false;
}

std::vector<String> discoverRadioBrowserServers() {
  std::vector<String> servers;
  const char* queryName = "_api._tcp.radio-browser.info";
  std::vector<uint8_t> query(12, 0);
  uint16_t queryId = static_cast<uint16_t>(esp_random());
  query[0] = queryId >> 8;
  query[1] = queryId & 0xFF;
  query[2] = 0x01;
  query[5] = 0x01;

  const char* label = queryName;
  while (*label) {
    const char* end = strchr(label, '.');
    size_t labelLength = end ? static_cast<size_t>(end - label) : strlen(label);
    if (labelLength == 0 || labelLength > 63) return servers;
    query.push_back(static_cast<uint8_t>(labelLength));
    for (size_t i = 0; i < labelLength; i++) query.push_back(label[i]);
    if (!end) break;
    label = end + 1;
  }
  query.push_back(0);
  query.push_back(0);
  query.push_back(33); // SRV
  query.push_back(0);
  query.push_back(1);  // IN

  IPAddress dnsServerIp = WiFi.dnsIP(0);
  WiFiUDP dnsClient;
  if (!dnsClient.begin(0) || !dnsClient.beginPacket(dnsServerIp, 53) ||
      dnsClient.write(query.data(), query.size()) != query.size() || !dnsClient.endPacket()) {
    dnsClient.stop();
    Serial.println("[API] Could not send Radio Browser SRV DNS query.");
    return servers;
  }

  uint8_t response[1536];
  int responseLength = 0;
  unsigned long startedAt = millis();
  while (millis() - startedAt < 2000) {
    int packetLength = dnsClient.parsePacket();
    if (packetLength > 0) {
      responseLength = dnsClient.read(response, min(packetLength, static_cast<int>(sizeof(response))));
      break;
    }
    delay(10);
    esp_task_wdt_reset();
  }
  dnsClient.stop();

  if (responseLength < 12 ||
      response[0] != query[0] || response[1] != query[1] ||
      (response[2] & 0x80) == 0 || (response[2] & 0x02) != 0 ||
      (response[3] & 0x0F) != 0) {
    Serial.println("[API] Radio Browser SRV DNS query failed or timed out.");
    return servers;
  }

  uint16_t questionCount = (response[4] << 8) | response[5];
  uint16_t answerCount = (response[6] << 8) | response[7];
  size_t offset = 12;

  for (uint16_t i = 0; i < questionCount; i++) {
    String questionName;
    if (!readDnsName(response, responseLength, offset, questionName) || offset + 4 > responseLength) {
      return servers;
    }
    offset += 4;
  }

  for (uint16_t i = 0; i < answerCount; i++) {
    String recordName;
    if (!readDnsName(response, responseLength, offset, recordName) || offset + 10 > responseLength) {
      return servers;
    }
    uint16_t recordType = (response[offset] << 8) | response[offset + 1];
    uint16_t recordClass = (response[offset + 2] << 8) | response[offset + 3];
    uint16_t dataLength = (response[offset + 8] << 8) | response[offset + 9];
    offset += 10;
    if (offset + dataLength > responseLength) return servers;

    if (recordType == 33 && recordClass == 1 && dataLength >= 7) {
      size_t targetOffset = offset + 6; // priority, weight, and port precede the target name
      String target;
      if (readDnsName(response, responseLength, targetOffset, target) &&
          targetOffset <= offset + dataLength && target.length() > 0) {
        String baseUrl = "https://";
        baseUrl += target;
        bool duplicate = false;
        for (const String& existingServer : servers) {
          if (existingServer == baseUrl) {
            duplicate = true;
            break;
          }
        }
        if (!duplicate) servers.push_back(baseUrl);
      }
    }
    offset += dataLength;
  }

  for (size_t i = servers.size(); i > 1; i--) {
    size_t j = esp_random() % i;
    std::swap(servers[i - 1], servers[j]);
  }
  Serial.printf("[API] Discovered %u Radio Browser servers.\n", static_cast<unsigned>(servers.size()));
  return servers;
}

String radioBrowserUrlForServer(const String& url, const String& serverBaseUrl) {
  int schemeEnd = url.indexOf("://");
  if (schemeEnd < 0) return url;

  int authorityStart = schemeEnd + 3;
  int pathStart = url.indexOf('/', authorityStart);
  int queryStart = url.indexOf('?', authorityStart);
  if (pathStart < 0 || (queryStart >= 0 && queryStart < pathStart)) pathStart = queryStart;
  String authority = pathStart < 0 ? url.substring(authorityStart) : url.substring(authorityStart, pathStart);
  int portStart = authority.indexOf(':');
  if (portStart >= 0) authority = authority.substring(0, portStart);
  if (authority != "radio-browser.info" && !authority.endsWith(".radio-browser.info")) return url;

  String result = url.substring(0, schemeEnd + 3);
  result += serverBaseUrl.substring(serverBaseUrl.indexOf("://") + 3);
  if (pathStart >= 0) result += url.substring(pathStart);
  return result;
}

bool isRadioBrowserApiUrl(const String& url) {
  int schemeEnd = url.indexOf("://");
  if (schemeEnd < 0) return false;

  int authorityStart = schemeEnd + 3;
  int authorityEnd = url.length();
  for (char delimiter : {'/', '?', '#'}) {
    int delimiterIndex = url.indexOf(delimiter, authorityStart);
    if (delimiterIndex >= 0 && delimiterIndex < authorityEnd) authorityEnd = delimiterIndex;
  }
  String authority = url.substring(authorityStart, authorityEnd);
  int portStart = authority.indexOf(':');
  if (portStart >= 0) authority = authority.substring(0, portStart);
  return authority == "radio-browser.info" || authority.endsWith(".radio-browser.info");
}

void syncTop100IfDue(bool force) {
  ScopedPlaybackPause playbackPause;
  unsigned long nowEpoch = getCurrentEpoch();

  prefs.begin("radio", true);
  unsigned long lastFetch = prefs.getULong("lastFetch", 0);
  prefs.end();

  if (!force && stations.size() > 10 && nowEpoch > 0 && (nowEpoch - lastFetch) < REFRESH_INTERVAL_SEC) {
    Serial.println("[API] Top 100 cache still fresh (<24h).");
    return;
  }

  std::vector<String> apiUrls;
  if (isRadioBrowserApiUrl(apiUrlStr)) {
    std::vector<String> servers = discoverRadioBrowserServers();
    apiUrls.reserve(servers.size());
    for (const String& serverBaseUrl : servers) {
      apiUrls.push_back(radioBrowserUrlForServer(apiUrlStr, serverBaseUrl));
    }
  } else {
    apiUrls.push_back(apiUrlStr);
  }
  if (apiUrls.empty()) {
    Serial.println("[API] No Radio Browser servers are available; keeping the current station list.");
    return;
  }

  bool isHttps = apiUrls[0].startsWith("https://");

  optimizeMemory(true);
  if (isHttps && ESP.getMaxAllocHeap() < TLS_MIN_BLOCK_BYTES) {
    Serial.printf("[MEM] Skipping HTTPS API sync: max contiguous heap (%u B) < %u B required for TLS.\n",
                  ESP.getMaxAllocHeap(), TLS_MIN_BLOCK_BYTES);
    if (!isStandby) {
      wakeOledDisplay();
      renderScreen("Low RAM: Sync Skipped");
    }
    return;
  }

  if (!isStandby) {
    wakeOledDisplay();
    renderScreen("Updating Top 100...");
  }

  esp_task_wdt_reset();

  for (const String& requestUrl : apiUrls) {
    bool requestHttps = requestUrl.startsWith("https://");
    HTTPClient http;
    WiFiClientSecure secureClient;
    secureClient.setInsecure();

    bool started = requestHttps
      ? http.begin(secureClient, requestUrl)
      : http.begin(requestUrl);
    if (!started) {
      Serial.printf("[API] Could not start request for %s; trying next server.\n", requestUrl.c_str());
      http.end();
      continue;
    }

    http.useHTTP10(true);
    http.setUserAgent("ESP32S3-InternetRadio/5.4");
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.setTimeout(12000);

    int httpCode = http.GET();
    esp_task_wdt_reset();
    Serial.printf("[API] GET %s -> HTTP %d\n", requestUrl.c_str(), httpCode);
    if (httpCode != 200) {
      http.end();
      continue;
    }

    JsonDocument filter(&psramAllocator);
    filter[0]["name"]         = true;
    filter[0]["url_resolved"] = true;
    filter[0]["url"]          = true;
    filter[0]["codec"]        = true;
    filter[0]["lastcheckok"]  = true;
    filter[0]["hls"]          = true;
    filter[0]["ssl_error"]    = true;

    JsonDocument doc(&psramAllocator);
    DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
    http.end();
    esp_task_wdt_reset();

    if (err || !doc.is<JsonArray>()) {
      Serial.print("[API] Invalid station response: ");
      Serial.println(err ? err.c_str() : "expected a JSON array");
      continue;
    }

    std::vector<Station> kept;
    kept.reserve(min(stations.size(), MAX_STATIONS));
    size_t retainedCandidates = 0;
    for (const auto& st : stations) {
      if (st.isCustom || st.isFavorite) {
        retainedCandidates++;
        appendOrMergeStation(kept, st);
      }
    }
    bool removedDuplicateRecords = kept.size() < retainedCandidates;

    int added = 0;
    for (JsonObject obj : doc.as<JsonArray>()) {
      if (added >= 100) break;

      int lastCheckOk = obj["lastcheckok"] | 0;
      int hls         = obj["hls"] | 0;
      int sslError    = obj["ssl_error"] | 0;
      String codec    = obj["codec"] | "";

      if (lastCheckOk != 1 || sslError != 0 || hls != 0) continue;
      if (!isCompatibleCodec(codec)) continue;

      const char* name = obj["name"] | "";
      const char* url  = obj["url_resolved"] | "";
      if (strlen(url) == 0) {
        url = obj["url"] | "";
      }

      String sUrl = String(url);
      sUrl.trim();
      if (!isCompatibleStreamUrl(sUrl)) continue;

      String sName = String(name);
      sName.trim();
      if (sName.length() == 0) sName = "Station " + String(added + 1);
      if (sName.length() > MAX_STATION_NAME_LENGTH) {
        sName.remove(MAX_STATION_NAME_LENGTH);
      }
      if (appendOrMergeStation(kept, { sName, sUrl, false, false })) added++;
    }

    Serial.printf("[API] Synced %d verified compatible channels.\n", added);

    if (added > 0 || removedDuplicateRecords) {
      if (!saveStationsToFS(kept)) {
        Serial.println("[API] Keeping the existing station list because it could not be saved.");
        if (!isStandby) renderScreen("Station Save Failed");
        break;
      }
      stations = std::move(kept);
      stations.shrink_to_fit();
      if (nowEpoch > 1700000000UL) {
        prefs.begin("radio", false);
        prefs.putULong("lastFetch", nowEpoch);
        prefs.end();
      }
    }
    break;
  }
}

// ==========================================
// 7. OLED Rendering & Horizontal Marquee Helper
// ==========================================
String getMarqueeWindow(const String& text, int maxChars = 21) {
  if ((int)text.length() <= maxChars) {
    lastMarqueeSource = text;
    marqueeOffset = 0;
    return text;
  }
  if (text != lastMarqueeSource) {
    lastMarqueeSource = text;
    marqueeOffset = 0;
    lastMarqueeStepMs = millis();
  }
  String padded = text + "   *   ";
  int loopLen = padded.length();
  int start = marqueeOffset % loopLen;
  String win = "";
  win.reserve(maxChars);
  for (int i = 0; i < maxChars; i++) {
    win += padded[(start + i) % loopLen];
  }
  return win;
}

void drawScrollableList(const char* title, const std::vector<String>& items, int cursor, const char* rightBadge = nullptr) {
  display.clearDisplay();
  display.setTextColor(DISPLAY_WHITE);
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.print(title);
  if (rightBadge != nullptr) {
    int badgeX = 128 - (strlen(rightBadge) * 6);
    display.setCursor(max(0, badgeX), 0);
    display.print(rightBadge);
  }
  display.drawLine(0, 10, 127, 10, DISPLAY_WHITE);

  int total = items.size();
  if (total == 0) {
    display.setCursor(0, 26);
    display.println("List is empty");
    display.display();
    return;
  }

  int startIdx = max(0, cursor - VISIBLE_ROWS + 1);
  if (cursor < startIdx) startIdx = cursor;

  for (int row = 0; row < VISIBLE_ROWS && (startIdx + row) < total; row++) {
    int idx = startIdx + row;
    int y = 13 + row * 10;
    if (idx == cursor) {
      display.fillRect(0, y - 1, 128, 10, DISPLAY_WHITE);
      display.setTextColor(DISPLAY_BLACK);
    } else {
      display.setTextColor(DISPLAY_WHITE);
    }
    display.setCursor(2, y);
    display.print(items[idx].substring(0, 20));
  }
  display.display();
}

void drawHoldOverlay(unsigned long heldMs) {
  if (millis() - lastHoldDrawMs < 120) return;
  lastHoldDrawMs = millis();

  wakeOledDisplay();
  display.clearDisplay();
  display.setTextColor(DISPLAY_WHITE);
  display.setTextSize(1);

  if (heldMs >= STANDBY_HOLD_MS) {
    int secsLeft = max(1, (int)((RESET_HOLD_MS - heldMs + 999) / 1000));
    display.setCursor(0, 8);
    display.println("Release: TURN OFF");
    display.setCursor(0, 26);
    display.print("Hard Reset in ");
    display.print(secsLeft);
    display.println("s");

    int bar = map(constrain(heldMs, STANDBY_HOLD_MS, RESET_HOLD_MS), STANDBY_HOLD_MS, RESET_HOLD_MS, 0, 124);
    display.drawRect(0, 44, 128, 10, DISPLAY_WHITE);
    display.fillRect(2, 46, bar, 6, DISPLAY_WHITE);
  } else {
    int secsLeft = max(1, (int)((STANDBY_HOLD_MS - heldMs + 999) / 1000));
    display.setCursor(0, 8);
    if (currentScreen == SCREEN_PLAYER && !stations.empty()) {
      display.println(stations[currentIndex].isFavorite ? "Release: Remove Fav" : "Release: Save Fav *");
    } else {
      display.println("Release: Exit Menu");
    }
    display.setCursor(0, 26);
    display.print("Turn Off in ");
    display.print(secsLeft);
    display.println("s");

    int bar = map(constrain(heldMs, FAV_HOLD_MS, STANDBY_HOLD_MS), FAV_HOLD_MS, STANDBY_HOLD_MS, 0, 124);
    display.drawRect(0, 44, 128, 10, DISPLAY_WHITE);
    display.fillRect(2, 46, bar, 6, DISPLAY_WHITE);
  }
  display.display();
}

void renderScreen(const char* toastMsg) {
  if (apSetupMode) {
    setOledDimmed(false);
    display.clearDisplay();
    display.setTextColor(DISPLAY_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.println("WIFI SETUP MODE");
    display.drawLine(0, 10, 127, 10, DISPLAY_WHITE);
    display.setCursor(0, 16);
    display.println("1. Join WiFi:");
    display.print("   ");
    display.println(hostnameStr);
    display.setCursor(0, 42);
    display.println("2. Open Browser:");
    display.println("   192.168.4.1");
    display.display();
    return;
  }

  if (isStandby) {
    renderStandbyClock();
    return;
  }

  if (currentScreen == SCREEN_PLAYER) {
    display.clearDisplay();
    display.setTextColor(DISPLAY_WHITE);
    display.setTextSize(1);

    if (stations.empty()) {
      display.setCursor(0, 24);
      display.println("No stations loaded");
      display.display();
      return;
    }

    Station &st = stations[currentIndex];
    display.setCursor(0, 0);
    display.print("CH ");
    display.print(currentIndex + 1);
    display.print("/");
    display.print(stations.size());
    if (st.isFavorite) display.print(" *");

    display.setCursor(96, 0);
    if (streamDead) {
      display.print("DEAD");
    } else if (reconnectAtTime > 0) {
      display.print("RTRY");
    } else {
      display.print(isLive ? "LIVE" : "LOAD");
    }

    display.setCursor(0, 14);
    display.println(st.name.substring(0, 21));

    display.setCursor(0, 28);
    if (toastMsg != nullptr) {
      display.println(toastMsg);
    } else if (streamDead) {
      display.println("Stream Offline");
    } else if (reconnectAtTime > 0) {
      display.print("Reconnecting (");
      display.print(reconnectAttempts);
      display.print("/");
      display.print(MAX_RECONNECT_ATTEMPTS);
      display.println(")");
    } else if (currentTrack.length() > 0) {
      display.println(getMarqueeWindow(currentTrack, 21));
    } else if (isLive) {
      String fallbackScroll = st.name + " - Live Internet Radio (" + st.url + ")";
      display.println(getMarqueeWindow(fallbackScroll, 21));
    } else {
      display.println("Buffering stream...");
    }

    display.setCursor(0, 52);
    display.print("VOL:");
    display.print(currentVolume);
    int barWidth = map(currentVolume, 0, MAX_VOL, 0, 76);
    display.drawRect(48, 52, 78, 8, DISPLAY_WHITE);
    display.fillRect(49, 53, barWidth, 6, DISPLAY_WHITE);
    display.display();
    return;
  }

  if (currentScreen == SCREEN_FAV_LIST) {
    std::vector<String> labels;
    for (int idx : filteredIndices) {
      labels.push_back("* " + stations[idx].name);
    }
    labels.push_back("> Top 100 Channels");
    labels.push_back("> System Setup");
    labels.push_back("< Back to Player");

    char badge[8] = "";
    if (menuCursor < (int)filteredIndices.size()) {
      unsigned long elapsed = millis() - favMenuLastActivity;
      int secsLeft = max(1, (int)((FAV_AUTO_SELECT_MS - elapsed + 999) / 1000));
      snprintf(badge, sizeof(badge), "%ds", secsLeft);
    }
    drawScrollableList("FAVORITES", labels, menuCursor, badge);
  }
  else if (currentScreen == SCREEN_TOP100_LIST) {
    std::vector<String> labels;
    labels.reserve(stations.size() + 1);
    labels.push_back("< Back");
    for (size_t i = 0; i < stations.size(); i++) {
      String prefix = stations[i].isFavorite ? "*" : String(i + 1) + ".";
      labels.push_back(prefix + " " + stations[i].name);
    }
    drawScrollableList("TOP 100 CHANNELS", labels, menuCursor);
  }
  else if (currentScreen == SCREEN_SETUP_MENU) {
    std::vector<String> setupItems = {
      "< Back",
      String(AUDIO_OUTPUT_TYPE == AUDIO_OUTPUT_MAX98357A ? "Amp Gain: " : "Hardware Gain: ") + getGainLabel(gainMode),
      String("Off Clock: ") + (standbyClock ? "ON" : "OFF"),
      "Refresh Top 100",
      "Reset WiFi",
      "Factory Reset"
    };
    drawScrollableList("SYSTEM SETUP", setupItems, menuCursor);
  }
}

// ==========================================
// 8. Web Server (PROGMEM Static Assets, Instant AJAX API & OTA)
// ==========================================
const char ICON_SVG[] PROGMEM = R"rawliteral(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128">
<rect width="128" height="128" rx="26" fill="#2563eb"/>
<rect x="20" y="42" width="88" height="62" rx="12" fill="#18181b" stroke="#ffffff" stroke-width="5"/>
<line x1="34" y1="42" x2="92" y2="20" stroke="#ffffff" stroke-width="5" stroke-linecap="round"/>
<circle cx="48" cy="73" r="15" fill="none" stroke="#ffffff" stroke-width="4"/>
<circle cx="48" cy="73" r="4" fill="#ffffff"/>
<rect x="74" y="58" width="22" height="10" rx="3" fill="#2563eb"/>
<circle cx="85" cy="82" r="6" fill="#ffffff"/>
</svg>)rawliteral";

const char ADMIN_CSS[] PROGMEM = R"rawliteral(<style>
body{font-family:sans-serif;background:#121214;color:#e4e4e7;margin:0;padding:16px;max-width:760px;margin:auto}
h2,h3,h4{color:#fff;margin-bottom:8px;margin-top:0}
.subhead{font-size:12px;color:#a1a1aa;margin-top:-4px;margin-bottom:12px}
.card{background:#1e1e22;padding:14px;border-radius:8px;margin-bottom:16px;border:1px solid #2e2e34}
input,select{padding:10px;margin:4px 0;border-radius:6px;border:1px solid #3f3f46;background:#27272a;color:#fff;width:100%;box-sizing:border-box}
.btn{display:inline-block;padding:8px 12px;border-radius:6px;text-decoration:none;font-size:13px;font-weight:bold;border:none;cursor:pointer;margin-right:4px;margin-top:4px}
.btn-blue{background:#2563eb;color:#fff}.btn-gold{background:#d97706;color:#fff}.btn-gray{background:#3f3f46;color:#e4e4e7}.btn-red{background:#dc2626;color:#fff}.btn-green{background:#059669;color:#fff}
.btn-vol{padding:6px 11px;font-size:14px;margin-top:0}
.tabs{display:flex;gap:6px;margin:8px 0;flex-wrap:wrap}
.tab{padding:7px 12px;border-radius:6px;background:#27272a;color:#a1a1aa;border:1px solid #3f3f46;cursor:pointer;font-size:13px;font-weight:bold}
.tab.active{background:#2563eb;color:#fff;border-color:#2563eb}
.row{display:flex;justify-content:space-between;align-items:center;padding:9px 0;border-bottom:1px solid #2a2a30;gap:8px}
.st-num{color:#71717a;font-size:12px;margin-right:4px}
.st-meta{color:#a1a1aa;font-size:11px;margin-left:6px}
.st-name{font-weight:bold;font-size:14px}.st-url{font-size:11px;color:#a1a1aa;word-break:break-all}
.actions{white-space:nowrap}
.hint{font-size:12px;color:#a1a1aa;margin-top:4px}
.err-box{background:#450a0a;border:1px solid #dc2626;color:#fecaca;padding:8px 10px;border-radius:6px;font-size:12px;margin-top:8px;display:none}
.ok-box{background:#064e3b;border:1px solid #059669;color:#a7f3d0;padding:8px 10px;border-radius:6px;font-size:12px;margin-top:8px;display:none}
.track-line{font-size:12px;color:#93c5fd;margin-top:4px;min-height:16px}
.api-banner{background:#172554;border:1px solid #1d4ed8;color:#bfdbfe;padding:8px 12px;border-radius:6px;font-size:12px;margin:8px 0;display:flex;justify-content:space-between;align-items:center;gap:8px}
details.settings-fold{background:#1e1e22;border-radius:8px;margin-bottom:16px;border:1px solid #2e2e34;overflow:hidden}
details.settings-fold summary{padding:14px;font-size:16px;font-weight:bold;color:#fff;cursor:pointer;list-style:none;display:flex;justify-content:space-between;align-items:center;user-select:none}
details.settings-fold summary::-webkit-details-marker{display:none}
details.settings-fold summary::after{content:'\25BC';font-size:12px;color:#a1a1aa;transition:transform 0.2s}
details.settings-fold[open] summary::after{transform:rotate(180deg)}
.settings-body{padding:0 14px 14px 14px;border-top:1px solid #2a2a30}
.settings-section{padding-top:14px;margin-top:14px;border-top:1px solid #2a2a30}
.settings-section:first-child{padding-top:12px;margin-top:0;border-top:none}
.mem-grid{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin:8px 0}
.mem-box{background:#27272a;padding:10px;border-radius:6px;border:1px solid #3f3f46}
.mem-lbl{font-size:11px;color:#a1a1aa;margin-bottom:4px}
.mem-val{font-size:13px;font-weight:bold;color:#fff}
.bar-bg{height:6px;background:#3f3f46;border-radius:3px;overflow:hidden;margin-top:6px}
.bar-fill{height:100%;background:#2563eb;transition:width 0.3s}
.bar-warn{background:#d97706}.bar-crit{background:#dc2626}
</style></head><body>)rawliteral";

const char ADMIN_SCRIPT[] PROGMEM = R"rawliteral(<script>
let allStations = [];
let apiResults = [];
let currentIdx = -1;
let activeFilter = 'all';
let searchTimer = null;
let lastApiQuery = '';

const SUPPORTED_CODECS = ['MP3', 'AAC', 'AAC+', 'M4A', 'WAV'];
let flacSupported = false;

function esc(s) {
  return String(s || '').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/"/g,'&quot;');
}

function fmtKB(bytes) {
  return (bytes / 1024).toFixed(1) + ' KB';
}

function barClass(pct) {
  if (pct >= 85) return 'bar-fill bar-crit';
  if (pct >= 70) return 'bar-fill bar-warn';
  return 'bar-fill';
}

function showCustomFeedback(isErr, msg) {
  const errEl = document.getElementById('customErr');
  const okEl = document.getElementById('customOk');
  errEl.style.display = 'none';
  okEl.style.display = 'none';
  if (!msg) return;
  const target = isErr ? errEl : okEl;
  target.textContent = msg;
  target.style.display = 'block';
}

async function apiAction(url) {
  try {
    const res = await fetch(url);
    if (res.ok) await pollStatus();
  } catch (e) {}
}

async function playStation(idx) {
  try {
    const res = await fetch('/api/play?i=' + idx);
    if (res.ok) {
      currentIdx = idx;
      if (apiResults.length === 0) renderList();
      await pollStatus();
    }
  } catch (e) {}
}

async function deleteStation(idx) {
  try {
    const res = await fetch('/api/del?i=' + idx);
    if (res.ok) {
      await loadStations();
      await pollStatus();
    }
  } catch (e) {}
}

async function addCustomStation(ev) {
  ev.preventDefault();
  const nEl = document.getElementById('customName');
  const uEl = document.getElementById('customUrl');
  const btn = document.getElementById('customBtn');
  const name = nEl.value.trim();
  const url = uEl.value.trim();
  if (!name || !url) return;

  showCustomFeedback(false, '');
  if (!/^https?:\/\/\S+$/i.test(url)) {
    showCustomFeedback(true, 'Please enter a valid http:// or https:// stream URL.');
    return;
  }

  btn.disabled = true;
  btn.textContent = 'Verifying Stream & Adding...';
  const ctrl = new AbortController();
  const timer = setTimeout(() => ctrl.abort(), 12000);

  try {
    const body = new URLSearchParams({ name, url, play: '1', fav: '1' });
    const res = await fetch('/api/import', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: body.toString(),
      signal: ctrl.signal
    });
    const data = await res.json().catch(() => ({}));
    if (res.ok && data.ok) {
      nEl.value = '';
      uEl.value = '';
      showCustomFeedback(false, 'Verified & added "' + name + '"!');
      await loadStations();
      await pollStatus();
    } else {
      showCustomFeedback(true, 'Rejected: ' + (data.error || ('HTTP ' + res.status)));
    }
  } catch (e) {
    showCustomFeedback(true, e.name === 'AbortError'
      ? 'Stream verification timed out (host did not respond).'
      : 'Network error while verifying stream.');
  } finally {
    clearTimeout(timer);
    btn.disabled = false;
    btn.textContent = 'Add & Save to Favorites';
  }
}

async function saveTimezone(ev) {
  ev.preventDefault();
  const tz = document.getElementById('tzInput').value.trim();
  if (!tz) return;
  try {
    const body = new URLSearchParams({ tz });
    const res = await fetch('/api/tz', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: body.toString()
    });
    if (res.ok) {
      alert('Timezone saved and clock updated!');
    }
  } catch (e) {}
}

async function factoryReset() {
  if (!confirm('Factory reset will erase saved WiFi credentials, radio settings, and stations, then reboot into WiFi setup. Continue?')) return;
  const button = document.getElementById('factoryResetBtn');
  if (button) button.disabled = true;
  try {
    const res = await fetch('/api/factory-reset', { method: 'POST' });
    if (!res.ok) throw new Error('HTTP ' + res.status);
    alert('Factory reset started. Reconnect to the radio WiFi setup network after it reboots.');
  } catch (e) {
    if (button) button.disabled = false;
    alert('Factory reset request failed: ' + e.message);
  }
}

async function restoreBackup(ev) {
  ev.preventDefault();
  const fileInput = document.getElementById('backupFile');
  if (!fileInput.files || !fileInput.files[0]) return;
  try {
    const text = await fileInput.files[0].text();
    const res = await fetch('/api/restore', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: text
    });
    if (res.ok) {
      fileInput.value = '';
      await loadStations();
      await pollStatus();
      alert('Backup restored!');
    } else {
      alert('Invalid backup JSON file.');
    }
  } catch (e) {
    alert('Failed to read backup file.');
  }
}

async function pollStatus() {
  try {
    const res = await fetch('/api/status');
    if (!res.ok) return;
    const st = await res.json();
    flacSupported = st.flacSupported === true;
    document.getElementById('volVal').textContent = st.vol;
    const gainVal = document.getElementById('gainVal');
    if (gainVal) gainVal.textContent = st.gain;
    const gainBtn = document.getElementById('gainBtn');
    if (gainBtn) gainBtn.textContent = 'Gain: ' + st.gain;
    document.getElementById('clkBtn').textContent = 'Standby Clock: ' + (st.clock ? 'ON' : 'OFF');
    const rotationBtn = document.getElementById('rotationBtn');
    if (rotationBtn) rotationBtn.textContent = 'Display: ' + (st.rotation180 ? '180°' : '0°');
    document.getElementById('pwrBtn').textContent = st.standby ? 'Turn Radio On' : 'Turn Radio Off';

    let statusHtml = esc(st.station);
    if (!st.standby && st.dead) {
      statusHtml += " <span style='color:#ef4444'>(Offline)</span>";
    }
    document.getElementById('statusStation').innerHTML = statusHtml;
    document.getElementById('trackLine').textContent = (!st.standby && st.track) ? ('\u266B ' + st.track) : '';

    if (st.current !== currentIdx) {
      currentIdx = st.current;
      if (apiResults.length === 0) renderList();
    }
  } catch (e) {}
}

async function loadMemory(opt) {
  try {
    const res = await fetch(opt ? '/api/mem?opt=1' : '/api/mem');
    if (!res.ok) return;
    const m = await res.json();

    const sramUsed = m.heapTotal - m.heapFree;
    const sramPct = m.heapTotal > 0 ? Math.round((sramUsed / m.heapTotal) * 100) : 0;
    const psramUsed = m.psramTotal - m.psramFree;
    const psramPct = m.psramTotal > 0 ? Math.round((psramUsed / m.psramTotal) * 100) : 0;
    const fsPct = m.fsTotal > 0 ? Math.round((m.fsUsed / m.fsTotal) * 100) : 0;
    const sketchTotal = m.sketchUsed + m.sketchFree;
    const sketchPct = sketchTotal > 0 ? Math.round((m.sketchUsed / sketchTotal) * 100) : 0;

    document.getElementById('memStats').innerHTML = `
      <div class="mem-grid">
        <div class="mem-box">
          <div class="mem-lbl">Internal RAM (SRAM)</div>
          <div class="mem-val">${fmtKB(sramUsed)} / ${fmtKB(m.heapTotal)} (${sramPct}%)</div>
          <div class="bar-bg"><div class="${barClass(sramPct)}" style="width:${sramPct}%"></div></div>
          <div class="hint">Free: ${fmtKB(m.heapFree)} &bull; Min: ${fmtKB(m.heapMin)}</div>
        </div>
        <div class="mem-box">
          <div class="mem-lbl">PSRAM</div>
          <div class="mem-val">${m.psramTotal > 0 ? fmtKB(psramUsed) + ' / ' + fmtKB(m.psramTotal) + ' (' + psramPct + '%)' : 'Not Present'}</div>
          <div class="bar-bg"><div class="${barClass(psramPct)}" style="width:${psramPct}%"></div></div>
          <div class="hint">${m.psramTotal > 0 ? 'Free: ' + fmtKB(m.psramFree) : 'Using Internal SRAM'}</div>
        </div>
        <div class="mem-box">
          <div class="mem-lbl">Storage (LittleFS)</div>
          <div class="mem-val">${fmtKB(m.fsUsed)} / ${fmtKB(m.fsTotal)} (${fsPct}%)</div>
          <div class="bar-bg"><div class="${barClass(fsPct)}" style="width:${fsPct}%"></div></div>
          <div class="hint">Stations &amp; Favorites JSON</div>
        </div>
        <div class="mem-box">
          <div class="mem-lbl">Firmware Flash</div>
          <div class="mem-val">${fmtKB(m.sketchUsed)} / ${fmtKB(sketchTotal)} (${sketchPct}%)</div>
          <div class="bar-bg"><div class="${barClass(sketchPct)}" style="width:${sketchPct}%"></div></div>
          <div class="hint">Max Block: ${fmtKB(m.maxAlloc)} &bull; Auto-GC: ${m.reclaims}</div>
        </div>
      </div>`;
  } catch (e) {}
}

function isStreamCompatible(st) {
  if (!st || st.lastcheckok !== 1) return false;
  if (st.ssl_error && st.ssl_error !== 0) return false;
  if (st.hls && st.hls !== 0) return false;

  const codec = (st.codec || '').toUpperCase().trim();
  if (!codec || codec === 'UNKNOWN') return false;
  if (!(SUPPORTED_CODECS.some(c => codec.includes(c)) ||
        (flacSupported && codec.includes('FLAC')))) return false;

  const url = (st.url_resolved || st.url || '').trim();
  if (!url.startsWith('http://') && !url.startsWith('https://')) return false;
  const baseUrl = url.split('?')[0].toLowerCase();
  if (baseUrl.endsWith('.m3u8') || baseUrl.endsWith('.pls') || baseUrl.endsWith('.asx') || baseUrl.endsWith('.wma')) {
    return false;
  }
  return true;
}

async function changeVol(delta) {
  try {
    const res = await fetch('/api/vol?d=' + delta);
    if (res.ok) {
      const data = await res.json();
      document.getElementById('volVal').textContent = data.vol;
    }
  } catch (e) {}
}

function getApiBase() {
  try {
    const u = new URL(document.getElementById('apiUrlInput').value.trim());
    return u.origin;
  } catch (e) {
    return 'https://all.api.radio-browser.info';
  }
}

function setFilter(f) {
  activeFilter = f;
  ['all','fav','top'].forEach(id => {
    document.getElementById('tab-' + id).classList.toggle('active', id === f);
  });
  renderList();
}

function onSearchInput() {
  apiResults = [];
  lastApiQuery = '';
  renderList();

  clearTimeout(searchTimer);
  const q = document.getElementById('searchBox').value.trim();
  if (q.length < 2) return;

  const localMatches = getLocalMatches(q.toLowerCase());
  if (localMatches.length === 0) {
    searchTimer = setTimeout(() => searchRadioBrowserAPI(q), 450);
  }
}

function getLocalMatches(qLower) {
  return allStations.filter(s => {
    if (activeFilter === 'fav' && !s.f) return false;
    if (activeFilter === 'top' && s.c) return false;
    if (qLower && !s.n.toLowerCase().includes(qLower) && !s.u.toLowerCase().includes(qLower)) return false;
    return true;
  });
}

async function searchRadioBrowserAPI(q) {
  const container = document.getElementById('channelList');
  lastApiQuery = q;
  container.innerHTML = `<div class="api-banner"><span>Searching verified compatible streams for "<b>${esc(q)}</b>"...</span></div>`;

  try {
    const base = getApiBase();
    const url = `${base}/json/stations/search?name=${encodeURIComponent(q)}&limit=50&order=clickcount&reverse=true&hidebroken=true`;
    const res = await fetch(url);
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const data = await res.json();

    if (document.getElementById('searchBox').value.trim() !== q) return;

    const seenUrls = new Set();
    apiResults = (data || [])
      .filter(isStreamCompatible)
      .map(st => ({
        name: (st.name || '').trim(),
        url: (st.url_resolved || st.url || '').trim(),
        country: st.countrycode || '',
        codec: (st.codec || '').toUpperCase(),
        bitrate: st.bitrate || 0
      }))
      .filter(st => {
        if (!st.name || seenUrls.has(st.url)) return false;
        seenUrls.add(st.url);
        return true;
      })
      .slice(0, 25);

    renderApiResults(q);
  } catch (e) {
    container.innerHTML = `<div class="hint" style="padding:12px 0">No local match and API search failed (${esc(e.message)}).</div>`;
  }
}

function renderApiResults(q) {
  const container = document.getElementById('channelList');
  if (apiResults.length === 0) {
    container.innerHTML = `<div class="hint" style="padding:12px 0">No live, compatible streams found for "<b>${esc(q)}</b>" (dead/unsupported streams hidden).</div>`;
    return;
  }

  const header = `<div class="api-banner">
    <span>Showing <b>${apiResults.length}</b> verified online stream(s) for "<b>${esc(q)}</b>"</span>
  </div>`;

  const rows = apiResults.map((s, idx) => {
    const meta = [s.country, s.codec, s.bitrate ? s.bitrate + 'k' : ''].filter(Boolean).join(' • ');
    return `<div class="row">
      <div>
        <div class="st-name">${esc(s.name)}<span class="st-meta">${esc(meta)}</span></div>
        <div class="st-url">${esc(s.url)}</div>
      </div>
      <div class="actions">
        <button class="btn btn-blue" onclick="importStation(${idx}, true, false)">Play</button>
        <button class="btn btn-gold" onclick="importStation(${idx}, false, true)">&#9733; Fav</button>
      </div>
    </div>`;
  }).join('');

  container.innerHTML = header + rows;
}

async function importStation(apiIdx, playNow, favNow) {
  const s = apiResults[apiIdx];
  if (!s) return;

  const body = new URLSearchParams({
    name: s.name,
    url: s.url,
    play: playNow ? '1' : '0',
    fav: favNow ? '1' : '0'
  });

  try {
    const res = await fetch('/api/import', {
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: body.toString()
    });
    const data = await res.json().catch(() => ({}));
    if (res.ok && data.ok) {
      await loadStations();
      await pollStatus();
      if (!playNow) {
        renderApiResults(lastApiQuery);
      }
    } else {
      alert('Cannot add station: ' + (data.error || ('HTTP ' + res.status)));
    }
  } catch (e) {}
}

async function toggleFav(idx) {
  try {
    const res = await fetch('/api/fav?i=' + idx);
    if (res.ok) {
      const data = await res.json();
      const st = allStations.find(s => s.i === idx);
      if (st) st.f = data.f;
      updateCounts();
      renderList();
    }
  } catch (e) {}
}

function updateCounts() {
  document.getElementById('cnt-all').textContent = allStations.length;
  document.getElementById('cnt-fav').textContent = allStations.filter(s => s.f).length;
  document.getElementById('cnt-top').textContent = allStations.filter(s => !s.c).length;
}

function renderList() {
  const rawQ = document.getElementById('searchBox').value.trim();
  const q = rawQ.toLowerCase();
  const filtered = getLocalMatches(q);

  const container = document.getElementById('channelList');
  if (filtered.length === 0) {
    if (rawQ.length >= 2) {
      container.innerHTML = `<div class="api-banner">
        <span>No local match for "<b>${esc(rawQ)}</b>"</span>
        <button class="btn btn-green" onclick="searchRadioBrowserAPI('${esc(rawQ)}')">Search API Now</button>
      </div>`;
    } else {
      container.innerHTML = '<div class="hint" style="padding:12px 0">No matching channels found.</div>';
    }
    return;
  }

  let extraBar = '';
  if (rawQ.length >= 2) {
    extraBar = `<div class="api-banner">
      <span>Showing ${filtered.length} stored match(es)</span>
      <button class="btn btn-gray" onclick="searchRadioBrowserAPI('${esc(rawQ)}')">Search Global API Instead</button>
    </div>`;
  }

  container.innerHTML = extraBar + filtered.map(s => {
    const playing = (s.i === currentIdx) ? '&#9654; ' : '';
    const favCls = s.f ? 'btn-gold' : 'btn-gray';
    const favTxt = s.f ? '&#9733; Fav' : '&#9734; Fav';
    return `<div class="row">
      <div>
        <div class="st-name"><span class="st-num">#${s.i + 1}</span>${playing}${esc(s.n)}</div>
        <div class="st-url">${esc(s.u)}</div>
      </div>
      <div class="actions">
        <button class="btn btn-blue" onclick="playStation(${s.i})">Play</button>
        <button class="btn ${favCls}" onclick="toggleFav(${s.i})">${favTxt}</button>
        <button class="btn btn-red" onclick="deleteStation(${s.i})">X</button>
      </div>
    </div>`;
  }).join('');
}

async function loadStations() {
  try {
    const res = await fetch('/api/stations');
    const data = await res.json();
    allStations = data.stations || [];
    currentIdx = data.current;
    updateCounts();
    renderList();
  } catch (e) {
    document.getElementById('channelList').innerHTML = '<div class="hint">Failed to load channel list.</div>';
  }
}

loadStations();
loadMemory(false);
pollStatus();
setInterval(pollStatus, 3000);
</script></body></html>)rawliteral";

// Single-pass HTML attribute/text escaper (avoids 4x String reallocations)
String htmlEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&')      out += F("&amp;");
    else if (c == '<') out += F("&lt;");
    else if (c == '>') out += F("&gt;");
    else if (c == '"') out += F("&quot;");
    else               out += c;
  }
  return out;
}

void handleIconSvg() {
  server.send_P(200, "image/svg+xml", ICON_SVG);
}

void handleWifiSetupPage() {
  String html = F(
"<!DOCTYPE html><html><head><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>ESP32 Radio WiFi Setup</title>"
"<style>body{font-family:sans-serif;background:#18181b;color:#f4f4f5;padding:20px;max-width:420px;margin:auto}"
"input,button{width:100%;padding:12px;margin:8px 0;border-radius:6px;border:1px solid #3f3f46;box-sizing:border-box;font-size:16px}"
"input{background:#27272a;color:#fff}button{background:#2563eb;color:#fff;border:none;font-weight:bold;cursor:pointer}</style>"
"</head><body><h2>ESP32 Radio WiFi Setup</h2>"
"<p>Enter your home 2.4 GHz Wi-Fi credentials and optional device hostname:</p>"
"<form action=\"/savewifi\" method=\"POST\">"
"<label>Wi-Fi Name (SSID)</label><input name=\"ssid\" required placeholder=\"Your WiFi SSID\">"
"<label>Password</label><input name=\"pass\" type=\"password\" placeholder=\"WiFi Password\">"
"<label>Device Hostname (.local)</label><input name=\"host\" value=\"");
  html += htmlEscape(hostnameStr);
  html += F("\" placeholder=\"e.g. esp32-radio-7D3E\">"
"<button type=\"submit\">Save & Connect</button></form></body></html>");
  server.send(200, "text/html", html);
}

void handleSaveWifi() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  String host = server.arg("host");
  ssid.trim();
  if (ssid.length() > 0) {
    prefs.begin("wifi", false);
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    prefs.end();

    if (host.length() > 0) {
      hostnameStr = sanitizeHostname(host);
      prefs.begin("radio", false);
      prefs.putString("host", hostnameStr);
      prefs.end();
    }

    server.send(200, "text/html", "<html><body style='font-family:sans-serif;background:#18181b;color:#fff;padding:20px'><h2>Saved!</h2><p>Rebooting and connecting to <b>" + htmlEscape(ssid) + "</b> as <b>http://" + htmlEscape(hostnameStr) + ".local</b>...</p></body></html>");
    delay(1500);
    server.stop();
    delay(500);
    ESP.restart();
  } else {
    server.send(400, "text/plain", "SSID required");
  }
}

void handleStatusJson() {
  JsonDocument doc;
  doc["standby"] = isStandby;
  doc["current"] = isStandby ? -1 : currentIndex;
  doc["station"] = isStandby ? "STANDBY (OFF)" : (stations.empty() ? "Idle" : stations[currentIndex].name);
  doc["track"]   = (!isStandby && currentTrack.length() > 0) ? currentTrack : "";
  doc["vol"]     = currentVolume;
  doc["gain"]    = getGainLabel(gainMode);
  doc["clock"]   = standbyClock;
  doc["rotation180"] = displayRotated180;
  doc["live"]    = isLive;
  doc["dead"]    = streamDead;
  doc["flacSupported"] = psramFound();

  char out[384];
  serializeJson(doc, out, sizeof(out));
  server.send(200, "application/json", out);
}

// Zero-heap-allocation chunked JSON streamer using fixed stack buffer
void handleStationsJson() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");

  char hdr[48];
  snprintf(hdr, sizeof(hdr), "{\"current\":%d,\"stations\":[", isStandby ? -1 : currentIndex);
  server.sendContent(hdr);

  JsonDocument doc;
  char buf[384];

  for (size_t i = 0; i < stations.size(); i++) {
    doc.clear();
    doc["i"] = i;
    doc["n"] = stations[i].name;
    doc["u"] = stations[i].url;
    doc["f"] = stations[i].isFavorite;
    doc["c"] = stations[i].isCustom;

    if (i > 0) server.sendContent(",");
    size_t len = serializeJson(doc, buf, sizeof(buf));
    if (len > 0 && len < sizeof(buf)) {
      server.sendContent(buf);
    }
  }
  server.sendContent("]}");
  server.sendContent("");
}

void handleMemJson() {
  if (server.hasArg("opt") && server.arg("opt") == "1") {
    optimizeMemory(true);
  }

  JsonDocument doc;
  doc["heapTotal"]  = ESP.getHeapSize();
  doc["heapFree"]   = ESP.getFreeHeap();
  doc["heapMin"]    = ESP.getMinFreeHeap();
  doc["maxAlloc"]   = ESP.getMaxAllocHeap();
  doc["psramTotal"] = ESP.getPsramSize();
  doc["psramFree"]  = ESP.getFreePsram();
  doc["fsTotal"]    = LittleFS.totalBytes();
  doc["fsUsed"]     = LittleFS.usedBytes();
  doc["sketchUsed"] = ESP.getSketchSize();
  doc["sketchFree"] = ESP.getFreeSketchSpace();
  doc["reclaims"]   = memAutoReclaimCount;

  char out[320];
  serializeJson(doc, out, sizeof(out));
  server.send(200, "application/json", out);
}

void handleAdminPage() {
  String lowerHost = hostnameStr;
  lowerHost.toLowerCase();

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");

  String head = F("<!DOCTYPE html><html><head><meta charset=\"UTF-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                  "<meta name=\"theme-color\" content=\"#121214\">"
                  "<link rel=\"icon\" type=\"image/svg+xml\" href=\"/icon.svg\">"
                  "<link rel=\"apple-touch-icon\" href=\"/icon.svg\"><title>");
  head += htmlEscape(hostnameStr) + F("</title>");
  server.sendContent(head);
  server.sendContent_P(ADMIN_CSS);

  String body = F("<h2>ESP32-S3 Internet Radio</h2><div class=\"subhead\">http://");
  body += htmlEscape(lowerHost) + ".local &nbsp;&bull;&nbsp; " + htmlEscape(ipAddressStr) + F("</div><div class=\"card\"><div><b>Status:</b> <span id=\"statusStation\">");
  body += (isStandby ? "STANDBY (OFF)" : (stations.empty() ? "Idle" : htmlEscape(stations[currentIndex].name)));
  if (!isStandby && streamDead) body += F(" <span style='color:#ef4444'>(Offline)</span>");
  body += "</span> &nbsp;|&nbsp; <b>Vol:</b> <span id='volVal'>" + String(currentVolume) + "</span>/" + String(MAX_VOL);
#if AUDIO_OUTPUT_TYPE == AUDIO_OUTPUT_MAX98357A
  body += " &nbsp;|&nbsp; <b>Gain:</b> <span id='gainVal'>" + String(getGainLabel(gainMode)) + "</span>";
#endif
  body += F("</div><div class=\"track-line\" id=\"trackLine\">");
  if (!isStandby && currentTrack.length() > 0) {
    body += "&#9835; " + htmlEscape(currentTrack);
  }
  body += F("</div><div style=\"margin-top:8px\"><button id=\"pwrBtn\" class=\"btn btn-blue\" onclick=\"apiAction('/api/power')\">");
  body += (isStandby ? "Turn Radio On" : "Turn Radio Off");
  body += F("</button> <button class=\"btn btn-gray btn-vol\" onclick=\"changeVol(-1)\">Vol &minus;</button>"
            " <button class=\"btn btn-gray btn-vol\" onclick=\"changeVol(1)\">Vol +</button>");
#if AUDIO_OUTPUT_TYPE == AUDIO_OUTPUT_MAX98357A
  body += F(" <button id=\"gainBtn\" class=\"btn btn-gray\" onclick=\"apiAction('/api/gain')\">Gain: ");
  body += String(getGainLabel(gainMode)) + F("</button> <button id=\"clkBtn\" class=\"btn btn-gray\" onclick=\"apiAction('/api/clock')\">Standby Clock: ");
#else
  body += F(" <button id=\"clkBtn\" class=\"btn btn-gray\" onclick=\"apiAction('/api/clock')\">Standby Clock: ");
#endif
  body += String(standbyClock ? "ON" : "OFF") + F("</button> <a class=\"btn btn-gray\" href=\"/refresh\">Refresh Top 100</a></div></div>");

  body += F("<div class=\"card\"><h3 id=\"listHeader\">Channels</h3>"
            "<input id=\"searchBox\" placeholder=\"Search stored channels or type any station name to query verified streams...\" oninput=\"onSearchInput()\">"
            "<div class=\"tabs\">"
            "<button class=\"tab active\" id=\"tab-all\" onclick=\"setFilter('all')\">All (<span id=\"cnt-all\">0</span>)</button>"
            "<button class=\"tab\" id=\"tab-fav\" onclick=\"setFilter('fav')\">&#9733; Favorites (<span id=\"cnt-fav\">0</span>)</button>"
            "<button class=\"tab\" id=\"tab-top\" onclick=\"setFilter('top')\">Top 100 Directory (<span id=\"cnt-top\">0</span>)</button>"
            "</div><div id=\"channelList\"><div class=\"hint\">Loading channels...</div></div></div>");

  body += F("<div class=\"card\"><h3>Add Custom Station</h3><form onsubmit=\"addCustomStation(event)\">"
            "<input id=\"customName\" placeholder=\"Station Name (e.g. BBC World Service)\" required>"
            "<input id=\"customUrl\" placeholder=\"Stream or Playlist URL (.mp3, .aac, .m3u, .pls)\" required>"
            "<button id=\"customBtn\" class=\"btn btn-blue\" style=\"width:100%;margin-top:6px;padding:10px\" type=\"submit\">Add &amp; Save to Favorites</button>"
            "<div id=\"customErr\" class=\"err-box\"></div>"
            "<div id=\"customOk\" class=\"ok-box\"></div></form></div>");

  body += F("<details class=\"settings-fold\" ontoggle=\"if(this.open)loadMemory(false)\"><summary>Settings</summary><div class=\"settings-body\">"
            "<div class=\"settings-section\"><h4>Memory &amp; Storage</h4>"
            "<div id=\"memStats\"><div class=\"hint\">Loading memory stats...</div></div>"
            "<div style=\"display:flex;gap:8px;margin-top:6px\">"
            "<button class=\"btn btn-gray\" style=\"flex:1;padding:9px\" onclick=\"loadMemory(false)\">Refresh Stats</button>"
            "<button class=\"btn btn-blue\" style=\"flex:1;padding:9px\" onclick=\"loadMemory(true)\">Optimize RAM</button>"
            "</div></div>");

  body += F("<div class=\"settings-section\"><h4>Timezone (POSIX)</h4><form onsubmit=\"saveTimezone(event)\">"
            "<select onchange=\"if(this.value)document.getElementById('tzInput').value=this.value\">"
            "<option value=\"\">-- Select Regional Preset --</option>"
            "<option value=\"GMT0BST,M3.5.0/1,M10.5.0\">UK / London (GMT / BST)</option>"
            "<option value=\"CET-1CEST,M3.5.0,M10.5.0/3\">Central Europe (CET / CEST)</option>"
            "<option value=\"EET-2EEST,M3.5.0/3,M10.5.0/4\">Eastern Europe (EET / EEST)</option>"
            "<option value=\"EST5EDT,M3.2.0,M11.1.0\">US Eastern (EST / EDT)</option>"
            "<option value=\"CST6CDT,M3.2.0,M11.1.0\">US Central (CST / CDT)</option>"
            "<option value=\"MST7MDT,M3.2.0,M11.1.0\">US Mountain (MST / MDT)</option>"
            "<option value=\"PST8PDT,M3.2.0,M11.1.0\">US Pacific (PST / PDT)</option>"
            "<option value=\"AEST-10AEDT,M10.1.0,M4.1.0/3\">Australia Sydney (AEST / AEDT)</option>"
            "<option value=\"JST-9\">Japan (JST)</option>"
            "<option value=\"UTC0\">UTC</option>"
            "</select>"
            "<input id=\"tzInput\" value=\"");
  body += htmlEscape(timezoneStr) + F("\" placeholder=\"e.g. GMT0BST,M3.5.0/1,M10.5.0\" required>"
            "<button class=\"btn btn-blue\" style=\"width:100%;margin-top:4px;padding:9px\" type=\"submit\">Save Timezone</button>"
            "</form><div class=\"hint\">Stored in NVS flash; controls the Standby OLED clock and 24h sync timer.</div></div>");

  body += F("<div class=\"settings-section\"><h4>Backup &amp; Restore Stations</h4>"
            "<div style=\"display:flex;gap:8px;margin-bottom:6px\">"
            "<a class=\"btn btn-gray\" style=\"flex:1;text-align:center;padding:9px\" href=\"/api/backup\" download=\"radio-stations-backup.json\">Download Backup JSON</a>"
            "</div>"
            "<form onsubmit=\"restoreBackup(event)\">"
            "<input type=\"file\" id=\"backupFile\" accept=\".json\" required>"
            "<button class=\"btn btn-gray\" style=\"width:100%;margin-top:4px;padding:9px\" type=\"submit\">Restore from Backup JSON</button>"
            "</form></div>");

  body += F("<div class=\"settings-section\"><h4>Device Hostname (.local)</h4><form action=\"/savehost\" method=\"POST\">"
            "<input name=\"host\" value=\"");
  body += htmlEscape(hostnameStr) + F("\" placeholder=\"e.g. kitchen-radio or esp32-radio-7D3E\" required>"
            "<div style=\"display:flex;gap:8px;margin-top:6px\">"
            "<button class=\"btn btn-blue\" style=\"flex:1;padding:10px\" type=\"submit\">Save Hostname &amp; Reboot</button>"
            "<a class=\"btn btn-gray\" style=\"padding:10px;text-align:center\" href=\"/resethost\">Auto Suffix</a>"
            "</div></form><div class=\"hint\">Accessible via mDNS at <code>http://");
  body += htmlEscape(lowerHost) + F(".local</code>. Use letters, numbers, and hyphens only.</div></div>");

  body += F("<div class=\"settings-section\"><h4>Radio Directory API URL</h4><form action=\"/saveapi\" method=\"POST\">"
            "<input name=\"apiurl\" id=\"apiUrlInput\" value=\"");
  body += htmlEscape(apiUrlStr) + F("\" placeholder=\"https://all.api.radio-browser.info/json/stations/search?...\" required>"
            "<div style=\"display:flex;gap:8px;margin-top:6px\">"
            "<button class=\"btn btn-blue\" style=\"flex:1;padding:10px\" type=\"submit\">Save API &amp; Sync Now</button>"
            "<a class=\"btn btn-gray\" style=\"padding:10px;text-align:center\" href=\"/resetapi\">Reset Default</a>"
            "</div></form><div class=\"hint\">The station refresh discovers Radio Browser servers, randomizes their order, and retries on failure. Dead streams, SSL errors, HLS, and unsupported codecs are filtered out.</div></div>");

  body += F("<div class=\"settings-section\"><h4>Firmware Update (OTA)</h4>"
            "<form method=\"POST\" action=\"/update\" enctype=\"multipart/form-data\">"
            "<input type=\"file\" name=\"firmware\" accept=\".bin\" required>"
            "<button class=\"btn btn-gray\" style=\"width:100%;margin-top:6px;padding:10px\" type=\"submit\">Upload &amp; Flash firmware.bin</button></form></div>");

  body += F("<div class=\"settings-section\"><h4>Display</h4>"
            "<button id=\"rotationBtn\" class=\"btn btn-gray\" style=\"width:100%;padding:10px\" onclick=\"apiAction('/api/rotation')\">Display: ");
  body += displayRotated180 ? F("180°") : F("0°");
  body += F("</button><div class=\"hint\">Toggle the OLED orientation by 180 degrees.</div></div>");

  body += F("<div class=\"settings-section\"><h4>Network</h4>"
            "<a class=\"btn btn-red\" style=\"width:100%;box-sizing:border-box;text-align:center;padding:10px\" href=\"/resetwifi\" onclick=\"return confirm('Clear WiFi and reboot into Setup AP?')\">Reset WiFi</a>"
            "<div class=\"hint\">Clears saved Wi-Fi credentials and reboots into captive setup mode.</div>"
            "<button id=\"factoryResetBtn\" class=\"btn btn-red\" style=\"width:100%;box-sizing:border-box;margin-top:8px;padding:10px\" onclick=\"factoryReset()\">Factory Reset</button>"
            "<div class=\"hint\">Erases saved Wi-Fi, radio settings, and stations, then reboots into setup mode.</div></div></div></details>");

  server.sendContent(body);
  server.sendContent_P(ADMIN_SCRIPT);
  server.sendContent("");
}

void setupWebServer() {
  server.on("/icon.svg", handleIconSvg);

  if (apSetupMode) {
    server.on("/", handleWifiSetupPage);
    server.on("/savewifi", HTTP_POST, handleSaveWifi);
    server.onNotFound(handleWifiSetupPage);
  } else {
    server.on("/", handleAdminPage);
    server.on("/api/status", handleStatusJson);
    server.on("/api/stations", handleStationsJson);
    server.on("/api/mem", handleMemJson);

    // Volume adjusts RAM state only (zero NVS flash wear)
    server.on("/api/vol", []() {
      if (server.hasArg("d")) {
        int delta = server.arg("d").toInt();
        currentVolume = constrain(currentVolume + delta, 0, MAX_VOL);
      } else if (server.hasArg("v")) {
        currentVolume = constrain(server.arg("v").toInt(), 0, MAX_VOL);
      }
      audio.setVolume(currentVolume);
      if (!isStandby && currentScreen == SCREEN_PLAYER) {
        wakeOledDisplay();
        renderScreen();
      }
      server.send(200, "application/json", "{\"vol\":" + String(currentVolume) + "}");
    });

    server.on("/api/power", []() {
      if (isStandby) wakeFromStandby();
      else enterStandby();
      server.send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/rotation", []() {
      displayRotated180 = !displayRotated180;
      prefs.begin("radio", false);
      prefs.putBool("rot180", displayRotated180);
      prefs.end();
      display.setRotation(displayRotated180 ? 2 : 0);
      renderScreen();
      server.send(200, "application/json", "{\"ok\":true}");
    });

#if AUDIO_OUTPUT_TYPE == AUDIO_OUTPUT_MAX98357A
    server.on("/api/gain", []() {
      applyHardwareGain((gainMode + 1) % 2);
      prefs.begin("radio", false);
      prefs.putInt("gain", gainMode);
      prefs.end();
      if (!isStandby) {
        wakeOledDisplay();
        renderScreen();
      }
      server.send(200, "application/json", "{\"ok\":true}");
    });
#endif

    server.on("/api/clock", []() {
      standbyClock = !standbyClock;
      prefs.begin("radio", false);
      prefs.putBool("clk", standbyClock);
      prefs.end();
      lastStandbyClockMinute = -1;
      renderScreen();
      server.send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/api/tz", HTTP_POST, []() {
      String tz = server.arg("tz");
      tz.trim();
      if (tz.length() > 0 && tz.length() < 64) {
        timezoneStr = tz;
        prefs.begin("radio", false);
        prefs.putString("tz", timezoneStr);
        prefs.end();
        applyTimezoneNTP();
        lastStandbyClockMinute = -1;
        if (isStandby) renderStandbyClock();
        server.send(200, "application/json", "{\"ok\":true}");
      } else {
        server.send(400, "application/json", "{\"error\":\"invalid timezone\"}");
      }
    });

    // Defer tuning to main loop so HTTP response returns immediately without blocking
    server.on("/api/play", []() {
      int i = server.arg("i").toInt();
      if (i >= 0 && i < (int)stations.size() && isCompatibleStreamUrl(stations[i].url)) {
        pendingTuneIdx = i;
        server.send(200, "application/json", "{\"ok\":true}");
      } else {
        server.send(400, "application/json", "{\"error\":\"invalid station\"}");
      }
    });

    server.on("/api/del", []() {
      int i = server.arg("i").toInt();
      if (i >= 0 && i < (int)stations.size() && stations.size() > 1) {
        int previousCurrentIndex = currentIndex;
        bool deletedPlayingStation = !isStandby && i == currentIndex;
        Station removed = stations[i];
        if (deletedPlayingStation) {
          digitalWrite(AUDIO_MUTE, LOW);
          audio.stopSong();
        }
        stations.erase(stations.begin() + i);
        if (i < previousCurrentIndex) {
          currentIndex = previousCurrentIndex - 1;
        } else if (i == previousCurrentIndex) {
          currentIndex = min(i, static_cast<int>(stations.size()) - 1);
        }
        if (!saveStationsToFS()) {
          stations.insert(stations.begin() + i, std::move(removed));
          currentIndex = previousCurrentIndex;
          if (deletedPlayingStation) tuneToStation(currentIndex, false);
          server.send(500, "application/json", "{\"error\":\"could not save station list\"}");
          return;
        }
        stations.shrink_to_fit();
        if (deletedPlayingStation) tuneToStation(currentIndex, false);
        else renderScreen();
        server.send(200, "application/json", "{\"ok\":true}");
      } else {
        server.send(400, "application/json", "{\"error\":\"cannot delete\"}");
      }
    });

    server.on("/api/fav", []() {
      int i = server.arg("i").toInt();
      if (i >= 0 && i < (int)stations.size()) {
        bool previousFavorite = stations[i].isFavorite;
        stations[i].isFavorite = !stations[i].isFavorite;
        if (!saveStationsToFS()) {
          stations[i].isFavorite = previousFavorite;
          server.send(500, "application/json", "{\"error\":\"could not save favorite\"}");
          return;
        }
        if (!isStandby) {
          wakeOledDisplay();
          renderScreen();
        }
        server.send(200, "application/json", String("{\"f\":") + (stations[i].isFavorite ? "true" : "false") + "}");
      } else {
        server.send(400, "application/json", "{\"error\":\"invalid index\"}");
      }
    });

    // Validates stream reachability & audio MIME type BEFORE saving to flash or tuning
    server.on("/api/import", HTTP_POST, []() {
      String n = server.arg("name");
      String rawU = server.arg("url");
      bool playNow = (server.arg("play") == "1");
      bool favNow  = (server.arg("fav") == "1");
      n.trim();
      rawU.trim();

      if (n.length() == 0 || rawU.length() == 0) {
        server.send(400, "application/json", "{\"error\":\"Station name and URL are required\"}");
        return;
      }

      if (n.length() > MAX_STATION_NAME_LENGTH) {
        n.remove(MAX_STATION_NAME_LENGTH);
      }

      // Pause active stream briefly during validation probe to free bandwidth & heap
      bool wasActive = (!isStandby && isLive);
      if (wasActive) {
        digitalWrite(AUDIO_MUTE, LOW);
        audio.stopSong();
      }

      StreamCheckResult check = validateAndResolveStream(rawU);

      if (!check.ok) {
        if (wasActive) {
          digitalWrite(AUDIO_MUTE, HIGH);
          pendingTuneIdx = currentIndex;
        }
        JsonDocument errDoc;
        errDoc["error"] = check.errorMsg;
        char errBuf[256];
        serializeJson(errDoc, errBuf, sizeof(errBuf));
        server.send(400, "application/json", errBuf);
        return;
      }

      String u = check.resolvedUrl;
      const String newUrlKey = stationUrlKey(u);
      int foundIdx = -1;
      for (size_t i = 0; i < stations.size(); i++) {
        if (stationUrlKey(stations[i].url) == newUrlKey) {
          foundIdx = (int)i;
          break;
        }
      }

      if (foundIdx < 0 && stations.size() >= MAX_STATIONS) {
        if (wasActive) {
          digitalWrite(AUDIO_MUTE, HIGH);
          pendingTuneIdx = currentIndex;
        }
        server.send(400, "application/json", "{\"error\":\"station limit reached\"}");
        return;
      }

      const int previousCurrentIndex = currentIndex;
      Station previousStation;
      bool inserted = false;
      if (foundIdx < 0) {
        stations.insert(stations.begin(), { n, u, favNow, true });
        foundIdx = 0;
        inserted = true;
        if (!isStandby && currentIndex >= 0) currentIndex++;
      } else {
        previousStation = stations[foundIdx];
        stations[foundIdx].name = n;
        if (favNow) stations[foundIdx].isFavorite = true;
      }

      if (!saveStationsToFS()) {
        if (inserted) {
          stations.erase(stations.begin());
        } else {
          stations[foundIdx] = std::move(previousStation);
        }
        currentIndex = previousCurrentIndex;
        if (wasActive) {
          digitalWrite(AUDIO_MUTE, HIGH);
          pendingTuneIdx = currentIndex;
        }
        server.send(500, "application/json", "{\"error\":\"could not save station\"}");
        return;
      }

      if (playNow) {
        pendingTuneIdx = foundIdx;
      } else if (wasActive) {
        digitalWrite(AUDIO_MUTE, HIGH);
        pendingTuneIdx = currentIndex;
      } else {
        renderScreen();
      }

      server.send(200, "application/json", "{\"ok\":true,\"index\":" + String(foundIdx) + "}");
    });

    server.on("/api/backup", []() {
      File f = LittleFS.open(STATIONS_FILE, "r");
      if (!f) {
        server.send(404, "text/plain", "No stations file");
        return;
      }
      ScopedPlaybackPause playbackPause;
      server.streamFile(f, "application/json");
      f.close();
    });

    server.on("/api/restore", HTTP_POST, []() {
      if (!server.hasArg("plain")) {
        server.send(400, "application/json", "{\"error\":\"empty body\"}");
        return;
      }
      String json = server.arg("plain");
      if (json.length() > MAX_RESTORE_JSON_BYTES) {
        server.send(413, "application/json", "{\"error\":\"backup file is too large\"}");
        return;
      }

      ScopedPlaybackPause playbackPause;
      JsonDocument doc(&psramAllocator);
      if (deserializeJson(doc, json) || !doc.is<JsonArray>()) {
        server.send(400, "application/json", "{\"error\":\"invalid json\"}");
        return;
      }
      JsonArray source = doc.as<JsonArray>();
      if (source.size() > MAX_STATIONS) {
        server.send(400, "application/json", "{\"error\":\"too many stations\"}");
        return;
      }

      std::vector<Station> restored;
      restored.reserve(source.size());
      for (JsonVariant entry : source) {
        if (!entry.is<JsonObject>()) continue;
        JsonObject obj = entry.as<JsonObject>();
        String name = obj["n"] | obj["name"] | "";
        String url  = obj["u"] | obj["url"]  | "";
        name.trim();
        url.trim();
        if (name.length() > 0 && isCompatibleStreamUrl(url)) {
          if (name.length() > MAX_STATION_NAME_LENGTH) {
            name.remove(MAX_STATION_NAME_LENGTH);
          }

          bool fav = false;
          if (obj["f"].is<bool>()) {
            fav = obj["f"].as<bool>();
          } else if (obj["isFavorite"].is<bool>()) {
            fav = obj["isFavorite"].as<bool>();
          }

          bool cust = false;
          if (obj["c"].is<bool>()) {
            cust = obj["c"].as<bool>();
          } else if (obj["isCustom"].is<bool>()) {
            cust = obj["isCustom"].as<bool>();
          }

          appendOrMergeStation(restored, { name, url, fav, cust });
        }
      }
      if (restored.empty()) {
        server.send(400, "application/json", "{\"error\":\"no valid compatible stations\"}");
        return;
      }
      if (!saveStationsToFS(restored)) {
        server.send(500, "application/json", "{\"error\":\"could not save restored stations\"}");
        return;
      }
      stations = std::move(restored);
      stations.shrink_to_fit();
      currentIndex = 0;
      renderScreen();
      server.send(200, "application/json", "{\"ok\":true}");
    });

    server.on("/savehost", HTTP_POST, []() {
      String rawHost = server.arg("host");
      rawHost.trim();
      if (rawHost.length() > 0) {
        hostnameStr = sanitizeHostname(rawHost);
        prefs.begin("radio", false);
        prefs.putString("host", hostnameStr);
        prefs.end();
        String lowerHost = hostnameStr;
        lowerHost.toLowerCase();
        server.send(200, "text/html", "<html><body style='font-family:sans-serif;background:#121214;color:#fff;padding:20px'><h2>Hostname Updated!</h2><p>Rebooting as <b>http://" + htmlEscape(lowerHost) + ".local</b>...</p></body></html>");
        delay(1500);
        ESP.restart();
      } else {
        server.sendHeader("Location", "/");
        server.send(303);
      }
    });

    server.on("/resethost", []() {
      hostnameStr = getDefaultHostname();
      prefs.begin("radio", false);
      prefs.putString("host", hostnameStr);
      prefs.end();
      String lowerHost = hostnameStr;
      lowerHost.toLowerCase();
      server.send(200, "text/html", "<html><body style='font-family:sans-serif;background:#121214;color:#fff;padding:20px'><h2>Hostname Reset!</h2><p>Rebooting as <b>http://" + htmlEscape(lowerHost) + ".local</b>...</p></body></html>");
      delay(1500);
      ESP.restart();
    });

    server.on("/saveapi", HTTP_POST, []() {
      String newApi = server.arg("apiurl");
      newApi.trim();
      if (newApi.startsWith("http://") || newApi.startsWith("https://")) {
        apiUrlStr = newApi;
        prefs.begin("radio", false);
        prefs.putString("apiUrl", apiUrlStr);
        prefs.end();
        syncTop100IfDue(true);
        currentIndex = constrain(currentIndex, 0, max(0, (int)stations.size() - 1));
        renderScreen();
      }
      server.sendHeader("Location", "/");
      server.send(303);
    });

    server.on("/resetapi", []() {
      apiUrlStr = DEFAULT_API_URL;
      prefs.begin("radio", false);
      prefs.putString("apiUrl", apiUrlStr);
      prefs.end();
      syncTop100IfDue(true);
      currentIndex = constrain(currentIndex, 0, max(0, (int)stations.size() - 1));
      renderScreen();
      server.sendHeader("Location", "/");
      server.send(303);
    });

    server.on("/refresh", []() {
      syncTop100IfDue(true);
      currentIndex = constrain(currentIndex, 0, max(0, (int)stations.size() - 1));
      renderScreen();
      server.sendHeader("Location", "/");
      server.send(303);
    });

    server.on("/resetwifi", []() {
      server.send(200, "text/html", "<h3>WiFi cleared. Rebooting into Setup AP...</h3>");
      delay(1000);
      prefs.begin("wifi", false);
      prefs.clear();
      prefs.end();
      ESP.restart();
    });

    server.on("/api/factory-reset", HTTP_POST, []() {
      server.send(200, "application/json", "{\"ok\":true}");
      audio.stopSong();
      digitalWrite(AUDIO_MUTE, LOW);
      clearFactorySettings();
      delay(800);
      ESP.restart();
    });

    // Browser OTA Firmware Update Endpoint
    server.on("/update", HTTP_POST,
      []() {
        bool ok = !Update.hasError();
        server.send(200, "text/html", ok
          ? "<html><body style='font-family:sans-serif;background:#121214;color:#fff;padding:20px'><h2>Update Complete!</h2><p>Rebooting radio...</p></body></html>"
          : "<html><body style='font-family:sans-serif;background:#121214;color:#ef4444;padding:20px'><h2>Update Failed</h2></body></html>");
        delay(1000);
        if (ok) ESP.restart();
      },
      []() {
        esp_task_wdt_reset();
        HTTPUpload& upload = server.upload();
        if (upload.status == UPLOAD_FILE_START) {
          audio.stopSong();
          digitalWrite(AUDIO_MUTE, LOW);
          setOledDimmed(false);
          display.clearDisplay();
          display.setTextColor(DISPLAY_WHITE);
          display.setTextSize(1);
          display.setCursor(12, 26);
          display.println("OTA UPDATING...");
          display.display();
          Update.begin(UPDATE_SIZE_UNKNOWN);
        } else if (upload.status == UPLOAD_FILE_WRITE) {
          Update.write(upload.buf, upload.currentSize);
        } else if (upload.status == UPLOAD_FILE_END) {
          Update.end(true);
        }
      }
    );
  }
  server.begin();
}

// ==========================================
// 9. Playback & Menu Navigation Logic
// ==========================================
void markCurrentStationFailed(const char* reason) {
  if (stations.empty()) return;

  Serial.printf("[STREAM] Station %d failed (%s): %s\n",
                currentIndex + 1, reason, stations[currentIndex].url.c_str());
  isLive = false;
  streamDead = true;
  reconnectAtTime = 0;
  digitalWrite(AUDIO_MUTE, LOW);

  if (failedStationCount < stations.size()) failedStationCount++;
  pendingAdjacentTune = failedStationCount < stations.size();
  adjacentTuneQueuedAt = pendingAdjacentTune ? millis() : 0;
  if (currentScreen == SCREEN_PLAYER) {
    renderScreen(pendingAdjacentTune ? "Stream Invalid - Skipping" : "No Working Stations");
  }
}

void tuneToStation(int idx, bool isRetry) {
  if (stations.empty()) return;
  currentIndex = (idx + stations.size()) % stations.size();
  isLive = false;
  streamDead = false;
  reconnectAtTime = 0;

  if (!isRetry) {
    failedStationCount = 0;
    pendingAdjacentTune = false;
    adjacentTuneQueuedAt = 0;
  }

  if (!isCompatibleStreamUrl(stations[currentIndex].url)) {
    markCurrentStationFailed("unsupported or invalid URL");
    return;
  }

  if (!isRetry) {
    reconnectAttempts = 0;
    currentTrack = "";
    marqueeOffset = 0;
  }
  tuneStartTime = millis();
  lastStreamDataTime = millis();
  wakeOledDisplay();
  renderScreen();

  // Brief hardware mute during stream teardown to eliminate speaker click/pop
  digitalWrite(AUDIO_MUTE, LOW);
  audio.stopSong();
  delay(20);
  digitalWrite(AUDIO_MUTE, HIGH);

  if (!audio.connecttohost(stations[currentIndex].url.c_str())) {
    markCurrentStationFailed("connection start rejected");
  }
}

void openFavoritesMenu() {
  wakeOledDisplay();
  filteredIndices.clear();
  menuCursor = 0;
  for (size_t i = 0; i < stations.size(); i++) {
    if (stations[i].isFavorite) {
      if ((int)i == currentIndex) {
        menuCursor = filteredIndices.size();
      }
      filteredIndices.push_back(i);
    }
  }
  favMenuLastActivity = millis();
  currentScreen = SCREEN_FAV_LIST;
  renderScreen();
}

void handleMenuSelect() {
  wakeOledDisplay();
  if (currentScreen == SCREEN_FAV_LIST) {
    int favCount = filteredIndices.size();
    if (menuCursor < favCount) {
      int actualIdx = filteredIndices[menuCursor];
      currentScreen = SCREEN_PLAYER;
      tuneToStation(actualIdx, false);
    } else if (menuCursor == favCount) {
      menuCursor = currentIndex + 1;
      currentScreen = SCREEN_TOP100_LIST;
      renderScreen();
    } else if (menuCursor == favCount + 1) {
      menuCursor = 0;
      currentScreen = SCREEN_SETUP_MENU;
      renderScreen();
    } else {
      currentScreen = SCREEN_PLAYER;
      renderScreen();
    }
  }
  else if (currentScreen == SCREEN_TOP100_LIST) {
    if (menuCursor == 0) {
      openFavoritesMenu();
    } else {
      int actualIdx = menuCursor - 1;
      currentScreen = SCREEN_PLAYER;
      tuneToStation(actualIdx, false);
    }
  }
  else if (currentScreen == SCREEN_SETUP_MENU) {
    if (menuCursor == 0) {
      openFavoritesMenu();
    } else if (menuCursor == 1) {
#if AUDIO_OUTPUT_TYPE == AUDIO_OUTPUT_MAX98357A
      applyHardwareGain((gainMode + 1) % 2);
      prefs.begin("radio", false);
      prefs.putInt("gain", gainMode);
      prefs.end();
#endif
      renderScreen();
    } else if (menuCursor == 2) {
      standbyClock = !standbyClock;
      prefs.begin("radio", false);
      prefs.putBool("clk", standbyClock);
      prefs.end();
      renderScreen();
    } else if (menuCursor == 3) {
      syncTop100IfDue(true);
      currentScreen = SCREEN_PLAYER;
      renderScreen();
    } else if (menuCursor == 4) {
      renderScreen("Clearing WiFi...");
      prefs.begin("wifi", false);
      prefs.clear();
      prefs.end();
      delay(800);
      ESP.restart();
    } else if (menuCursor == 5) {
      performHardReset();
    }
  }
}

int getCurrentMenuMaxItems() {
  if (currentScreen == SCREEN_FAV_LIST)    return filteredIndices.size() + 3;
  if (currentScreen == SCREEN_TOP100_LIST) return stations.size() + 1;
  if (currentScreen == SCREEN_SETUP_MENU)  return 6;
  return 0;
}

// ==========================================
// 10. Debounced Pushbutton State Reader
// ==========================================
bool updateDebouncedButton() {
  int rawSw = digitalRead(ENC_SW);
  if (rawSw != lastRawSwState) {
    lastSwEdgeTime = millis();
    lastRawSwState = rawSw;
  }
  if ((millis() - lastSwEdgeTime) >= BTN_DEBOUNCE_MS) {
    btnIsPressed = (rawSw == LOW);
  }
  return btnIsPressed;
}

void beginFirmwareValidation() {
  const esp_partition_t* runningPartition = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  esp_err_t err = runningPartition
    ? esp_ota_get_state_partition(runningPartition, &state)
    : ESP_ERR_NOT_FOUND;
  if (err != ESP_OK) {
    Serial.printf("[OTA] Could not inspect running image state: %s\n", esp_err_to_name(err));
    return;
  }

  firmwarePendingValidation = state == ESP_OTA_IMG_PENDING_VERIFY;
  if (firmwarePendingValidation) {
    firmwareValidationStart = millis();
    Serial.println("[OTA] New firmware pending validation; allowing 30 seconds for startup checks.");
  }
}

void validateFirmwareIfReady() {
  if (!firmwarePendingValidation ||
      millis() - firmwareValidationStart < FIRMWARE_VALIDATION_DELAY_MS) {
    return;
  }

  esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
  if (err != ESP_OK) {
    Serial.printf("[OTA] Could not mark firmware valid: %s\n", esp_err_to_name(err));
    firmwarePendingValidation = false;
    return;
  }

  firmwarePendingValidation = false;
  Serial.println("[OTA] Firmware startup validation passed.");
}

// ==========================================
// 11. Setup & Main Loop
// ==========================================
void setup() {
  Serial.begin(115200);

  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }

  // Initialize 15-second hardware task watchdog
  esp_task_wdt_init(15, true);
  esp_task_wdt_add(NULL);

  isStandby = true;
  pinMode(AUDIO_MUTE, OUTPUT);
  digitalWrite(AUDIO_MUTE, LOW);

  String defaultHost = getDefaultHostname();

  // Read only infrequently changed settings from NVS; volume & channel default safely in RAM
  prefs.begin("radio", true);
#if AUDIO_OUTPUT_TYPE == AUDIO_OUTPUT_MAX98357A
  gainMode     = constrain(prefs.getInt("gain", 0), 0, 1);
#else
  gainMode     = 0;
#endif
  standbyClock = prefs.getBool("clk", true);
  displayRotated180 = prefs.getBool("rot180", false);
  apiUrlStr    = prefs.getString("apiUrl", DEFAULT_API_URL);
  hostnameStr  = sanitizeHostname(prefs.getString("host", defaultHost));
  timezoneStr  = prefs.getString("tz", DEFAULT_TZ);
  prefs.end();

  currentVolume = DEFAULT_BOOT_VOL;
  currentIndex  = 0;

  applyHardwareGain(gainMode);

  pinMode(ENC_CLK, INPUT_PULLUP);
  pinMode(ENC_DT, INPUT_PULLUP);
  pinMode(ENC_SW, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(ENC_CLK), readEncoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(ENC_DT),  readEncoderISR, CHANGE);

  Wire.begin(I2C_SDA, I2C_SCL);
#if DISPLAY_TYPE == DISPLAY_TYPE_SH1106
  display.begin(OLED_ADDR, true);
#else
  display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
#endif
  display.setRotation(displayRotated180 ? 2 : 0);
  display.clearDisplay();
  display.display();

  if (!LittleFS.begin(false)) {
    Serial.println("[FS] LittleFS mount failed; preserving existing flash contents.");
  }
  loadStationsFromFS();

  prefs.begin("wifi", true);
  String savedSsid = prefs.getString("ssid", "");
  String savedPass = prefs.getString("pass", "");
  prefs.end();

  if (savedSsid.length() > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(hostnameStr.c_str());
    WiFi.setSleep(false);
    WiFi.begin(savedSsid.c_str(), savedPass.c_str());

    unsigned long startAttempt = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - startAttempt) < 20000) {
      esp_task_wdt_reset();
      delay(250);
    }
  }

  if (WiFi.status() != WL_CONNECTED) {
    apSetupMode = true;
    isStandby = false;
    WiFi.disconnect(true);
    delay(100);
    WiFi.mode(WIFI_AP);
    WiFi.softAP(hostnameStr.c_str());
    dnsServer.start(53, "*", WiFi.softAPIP());
    setupWebServer();
    renderScreen();
    beginFirmwareValidation();
    return;
  }

  ipAddressStr = WiFi.localIP().toString();
  String mdnsName = hostnameStr;
  mdnsName.toLowerCase();
  MDNS.begin(mdnsName.c_str());
  MDNS.addService("http", "tcp", 80);
  Serial.printf("[NET] Ready at http://%s.local (%s)\n", mdnsName.c_str(), ipAddressStr.c_str());

  setupWebServer();

  applyTimezoneNTP();
  syncTop100IfDue(false);

  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  audio.setConnectionTimeout(AUDIO_CONNECT_TIMEOUT_MS, AUDIO_CONNECT_TIMEOUT_SSL_MS);
  audio.setVolume(currentVolume);
  audio.setTone(-3, 0, 2); // Gentle low-end trim (-3dB) & vocal presence (+2dB) for speech clarity

  Serial.printf("[MEM] Free Heap: %u / %u bytes (Min free: %u, Max block: %u)\n",
                ESP.getFreeHeap(), ESP.getHeapSize(), ESP.getMinFreeHeap(), ESP.getMaxAllocHeap());
  Serial.printf("[MEM] PSRAM: %u / %u bytes free\n",
                ESP.getFreePsram(), ESP.getPsramSize());
  Serial.printf("[FS]  LittleFS: %u / %u bytes used\n",
                LittleFS.usedBytes(), LittleFS.totalBytes());

  renderScreen();
  beginFirmwareValidation();
}

void loop() {
  esp_task_wdt_reset();
  validateFirmwareIfReady();
  bool pressed = updateDebouncedButton();

  // Periodic Dynamic RAM & Fragmentation Watchdog (every 10s)
  static unsigned long lastMemWatch = 0;
  if (millis() - lastMemWatch >= 10000) {
    lastMemWatch = millis();
    checkAndReclaimMemory();
  }

  // ------------------------------------------
  // A. Wi-Fi Setup AP Mode (with 10s Hard Reset)
  // ------------------------------------------
  if (apSetupMode) {
    dnsServer.processNextRequest();
    server.handleClient();

    if (pressed) {
      if (btnPressTime == 0) btnPressTime = millis();
      else if (millis() - btnPressTime >= RESET_HOLD_MS) {
        performHardReset();
      }
    } else {
      btnPressTime = 0;
    }
    return;
  }

  server.handleClient();

  // Process deferred Web UI tune requests safely outside the HTTP handler
  if (pendingTuneIdx >= 0) {
    int targetIdx = pendingTuneIdx;
    pendingTuneIdx = -1;
    if (targetIdx < (int)stations.size()) {
      if (isStandby) {
        isStandby = false;
        applyHardwareGain(gainMode);
        audio.setVolume(currentVolume);
        digitalWrite(AUDIO_MUTE, HIGH);
        delay(25);
      }
      currentScreen = SCREEN_PLAYER;
      tuneToStation(targetIdx, false);
    }
  }

  if (pendingAdjacentTune && !isStandby && !stations.empty() &&
      millis() - adjacentTuneQueuedAt >= ADJACENT_FAILOVER_NOTICE_MS) {
    pendingAdjacentTune = false;
    adjacentTuneQueuedAt = 0;
    reconnectAttempts = 0;
    currentTrack = "";
    marqueeOffset = 0;
    tuneToStation(currentIndex + 1, true);
  }

  // ------------------------------------------
  // B. Standby (Soft Off) Mode + Dimmed Clock
  // ------------------------------------------
  if (isStandby) {
    if (pressed) {
      if (btnPressTime == 0) {
        btnPressTime = millis();
        holdStage = 0;
      } else {
        unsigned long held = millis() - btnPressTime;
        if (held >= RESET_HOLD_MS) {
          performHardReset();
        } else if (held >= STANDBY_HOLD_MS) {
          setOledDimmed(false);
          int secsLeft = max(1, (int)((RESET_HOLD_MS - held + 999) / 1000));
          display.clearDisplay();
          display.setTextColor(DISPLAY_WHITE);
          display.setTextSize(1);
          display.setCursor(10, 26);
          display.print("Hard Reset in ");
          display.print(secsLeft);
          display.println("s...");
          display.display();
        }
      }
    } else if (btnPressTime > 0) {
      unsigned long held = millis() - btnPressTime;
      btnPressTime = 0;
      if (held < STANDBY_HOLD_MS) {
        wakeFromStandby();
      } else {
        lastStandbyClockMinute = -1;
        renderStandbyClock();
      }
    } else if (standbyClock) {
      static unsigned long lastClockPoll = 0;
      if (millis() - lastClockPoll >= 1000) {
        lastClockPoll = millis();
        struct tm timeinfo;
        if (getLocalTime(&timeinfo, 10) && timeinfo.tm_min != lastStandbyClockMinute) {
          lastStandbyClockMinute = timeinfo.tm_min;
          renderStandbyClock();
        }
      }
    }
    return;
  }

  // ------------------------------------------
  // C. Active Radio, Stream Watchdog & Menu Mode
  // ------------------------------------------
  audio.loop();

  if (audio.isRunning()) {
    lastStreamDataTime = millis();
  }

  // Auto-dim OLED after 30s of inactivity to prevent burn-in
  if (!oledIsDimmed && !pressed && currentScreen == SCREEN_PLAYER && (millis() - lastUiActivityTime >= OLED_DIM_MS)) {
    setOledDimmed(true);
  }

  // Smooth horizontal marquee scroll tick for Now Playing / Station Info
  if (!pressed && currentScreen == SCREEN_PLAYER && lastMarqueeSource.length() > 21 && (millis() - lastMarqueeStepMs >= MARQUEE_STEP_MS)) {
    lastMarqueeStepMs = millis();
    marqueeOffset++;
    renderScreen();
  }

  // Stream Auto-Reconnect with Progressive Backoff & Dead-Stream Watchdog
  if (!stations.empty()) {
    if (reconnectAtTime > 0 && millis() >= reconnectAtTime) {
      reconnectAtTime = 0;
      tuneToStation(currentIndex, true);
    } else if (!streamDead && reconnectAtTime == 0) {
      if (!isLive && (millis() - tuneStartTime > CONNECT_TIMEOUT_MS)) {
        Serial.printf("[STREAM] No audio data from %s within %lu ms; stopping.\n",
                      stations[currentIndex].url.c_str(), CONNECT_TIMEOUT_MS);
        audio.stopSong();
        markCurrentStationFailed("no audio data before startup timeout");
      }
      else if (isLive && !audio.isRunning() && (millis() - lastStreamDataTime > DROP_DETECT_MS)) {
        isLive = false;
        if (reconnectAttempts < MAX_RECONNECT_ATTEMPTS) {
          unsigned long delayMs = BACKOFF_DELAYS_MS[reconnectAttempts];
          reconnectAttempts++;
          reconnectAtTime = millis() + delayMs;
        } else {
          markCurrentStationFailed("stream dropped after reconnect retries");
        }
        if (currentScreen == SCREEN_PLAYER) renderScreen();
      }
    }
  }

  // 1. Rotary Encoder Rotation (RAM-only Volume, Menu Scroll, or Push-and-Turn Station Skip)
  noInterrupts();
  int dir = encDelta;
  encDelta = 0;
  interrupts();

  if (dir != 0) {
    wakeOledDisplay();
    if (currentScreen == SCREEN_PLAYER) {
      if (pressed && !stations.empty()) {
        // Push-and-Turn: skip directly to Next / Previous station
        turnedWhilePressed = true;
        holdStage = 0;
        tuneToStation(currentIndex + dir, false);
      } else {
        currentVolume = constrain(currentVolume + dir, 0, MAX_VOL);
        audio.setVolume(currentVolume);
        renderScreen();
      }
    } else {
      int maxItems = getCurrentMenuMaxItems();
      if (maxItems > 0) {
        menuCursor = (menuCursor + (dir % maxItems) + maxItems) % maxItems;
        if (currentScreen == SCREEN_FAV_LIST) {
          favMenuLastActivity = millis();
        }
        renderScreen();
      }
    }
  }

  // 2. 5-Second Auto-Select in Favorites List
  if (currentScreen == SCREEN_FAV_LIST && !pressed) {
    unsigned long elapsed = millis() - favMenuLastActivity;
    if (elapsed >= FAV_AUTO_SELECT_MS) {
      int favCount = filteredIndices.size();
      if (menuCursor < favCount) {
        int actualIdx = filteredIndices[menuCursor];
        currentScreen = SCREEN_PLAYER;
        if (actualIdx != currentIndex || streamDead) {
          tuneToStation(actualIdx, false);
        } else {
          renderScreen();
        }
      } else {
        currentScreen = SCREEN_PLAYER;
        renderScreen();
      }
    } else {
      static int lastShownSec = -1;
      int secsLeft = (FAV_AUTO_SELECT_MS - elapsed + 999) / 1000;
      if (secsLeft != lastShownSec && menuCursor < (int)filteredIndices.size()) {
        lastShownSec = secsLeft;
        renderScreen();
      }
    }
  }

  // 3. Multi-Stage Debounced Pushbutton Handler (Mute on Hold, 1s Fav/Exit, 3s Standby, 10s Hard Reset)
  if (pressed) {
    if (btnPressTime == 0) {
      btnPressTime = millis();
      holdStage = 0;
      turnedWhilePressed = false;
      mutedForHold = false;
      lastHoldDrawMs = 0;
      wakeOledDisplay();
    } else if (!turnedWhilePressed) {
      unsigned long held = millis() - btnPressTime;

      if (held >= RESET_HOLD_MS) {
        performHardReset();
      } else if (held >= STANDBY_HOLD_MS) {
        if (!mutedForHold) {
          digitalWrite(AUDIO_MUTE, LOW);
          mutedForHold = true;
        }
        holdStage = 2;
        drawHoldOverlay(held);
      } else if (held >= FAV_HOLD_MS) {
        if (!mutedForHold) {
          digitalWrite(AUDIO_MUTE, LOW);
          mutedForHold = true;
        }
        holdStage = 1;
        drawHoldOverlay(held);
      }
    }
  } else if (btnPressTime > 0) {
    btnPressTime = 0;

    if (turnedWhilePressed) {
      turnedWhilePressed = false;
      holdStage = 0;
      if (mutedForHold) {
        digitalWrite(AUDIO_MUTE, HIGH);
        mutedForHold = false;
      }
    } else if (holdStage == 2) {
      mutedForHold = false;
      enterStandby();
    } else if (holdStage == 1) {
      if (currentScreen == SCREEN_PLAYER && !stations.empty()) {
        bool previousFavorite = stations[currentIndex].isFavorite;
        stations[currentIndex].isFavorite = !previousFavorite;
        if (saveStationsToFS()) {
          renderScreen(stations[currentIndex].isFavorite ? "Saved to Favorites!" : "Removed Favorite");
        } else {
          stations[currentIndex].isFavorite = previousFavorite;
          renderScreen("Save Failed");
        }
      } else {
        currentScreen = SCREEN_PLAYER;
        renderScreen();
      }
      if (mutedForHold) {
        digitalWrite(AUDIO_MUTE, HIGH);
        mutedForHold = false;
      }
    } else {
      if (mutedForHold) {
        digitalWrite(AUDIO_MUTE, HIGH);
        mutedForHold = false;
      }
      if (currentScreen == SCREEN_PLAYER) {
        openFavoritesMenu();
      } else {
        handleMenuSelect();
      }
    }
    holdStage = 0;
  }
}

// ==========================================
// 12. Audio Library Callbacks (Zero-Allocation C-String Parsing)
// ==========================================
void audio_info(const char* info) {
  if (isStandby || info == nullptr) return;

  const char* titleStart = strstr(info, "StreamTitle='");
  if (titleStart != nullptr) {
    titleStart += 13;
    const char* titleEnd = strstr(titleStart, "';");
    if (titleEnd != nullptr && titleEnd > titleStart) {
      size_t len = min((size_t)(titleEnd - titleStart), (size_t)96);
      char buf[97];
      memcpy(buf, titleStart, len);
      buf[len] = '\0';
      if (currentTrack != buf) {
        currentTrack = buf;
        marqueeOffset = 0;
        if (currentScreen == SCREEN_PLAYER) renderScreen();
      }
    }
  }

  if (!isLive && strstr(info, "BitRate:") != nullptr) {
    isLive = true;
    streamDead = false;
    reconnectAttempts = 0;
    lastStreamDataTime = millis();
    if (currentScreen == SCREEN_PLAYER) renderScreen();
  }
}

void audio_eof_stream(const char* info) {
  if (isStandby || stations.empty()) return;
  isLive = false;
  if (reconnectAttempts < MAX_RECONNECT_ATTEMPTS) {
    unsigned long delayMs = BACKOFF_DELAYS_MS[reconnectAttempts];
    reconnectAttempts++;
    reconnectAtTime = millis() + delayMs;
  } else {
    markCurrentStationFailed("stream ended after reconnect retries");
  }
  if (currentScreen == SCREEN_PLAYER) renderScreen();
}