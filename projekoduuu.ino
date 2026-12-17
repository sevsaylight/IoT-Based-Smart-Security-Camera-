#include "esp_camera.h"
#include "img_converters.h"
#include <WiFi.h>
#include <WebServer.h>
#include "FS.h"
#include "SD_MMC.h"
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <time.h>
#include <vector>
#include <algorithm>

// ==================== 1. USER CONFIGURATION ====================
const char* WIFI_SSID     = "Topkapi_Akademik";
const char* WIFI_PASSWORD = "T@2024!!";

// Web interface login credentials
const char* WEB_USER      = "admin";
const char* WEB_PASS      = "1234";

// Turkey Time Zone (UTC+3) and NTP Servers
const long  GMT_OFFSET_SEC      = 3 * 3600;
const int   DAYLIGHT_OFFSET_SEC = 0;
const char* NTP_SERVER_1        = "pool.ntp.org";
const char* NTP_SERVER_2        = "time.google.com";

// ==================== 2. HARDWARE PIN DEFINITIONS ====================
#define PIR_PIN         14   // HC-SR501 PIR sensor OUT pin
#define STATUS_LED_PIN  21   // External status LED (with 220/330 ohm resistor)

// 1.8" TFT SPI 128x160 v1.1 (ST7735) Display Pins
#define TFT_SCK         1
#define TFT_MOSI        47
#define TFT_CS          41
#define TFT_DC          2
#define TFT_RST         42

// ESP32-S3-CAM Onboard microSD Card Pins (1-bit SDIO)
#define SD_CLK_PIN      39
#define SD_CMD_PIN      38
#define SD_D0_PIN       40

// ESP32-S3 N16R8 (OV2640) Camera Pins
#define PWDN_GPIO_NUM   -1
#define RESET_GPIO_NUM  -1
#define XCLK_GPIO_NUM   15
#define SIOD_GPIO_NUM    4
#define SIOC_GPIO_NUM    5
#define Y9_GPIO_NUM     16
#define Y8_GPIO_NUM     17
#define Y7_GPIO_NUM     18
#define Y6_GPIO_NUM     12
#define Y5_GPIO_NUM     10
#define Y4_GPIO_NUM      8
#define Y3_GPIO_NUM      9
#define Y2_GPIO_NUM     11
#define VSYNC_GPIO_NUM   6
#define HREF_GPIO_NUM    7
#define PCLK_GPIO_NUM   13

// ==================== 3. FINITE STATE MACHINE (FSM) & OBJECTS ====================
enum SystemState {
  S0_INIT_WARMUP,
  S1_IDLE_MONITORING,
  S2_CAPTURE_SAVE,
  S3_COOLDOWN,
  S4_FAULT_OFFLINE,
  S5_PAUSED
};

SystemState currentState = S0_INIT_WARMUP;
WebServer server(80);

// 5-pin software SPI to avoid conflicts with camera GDMA channels
Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_MOSI, TFT_SCK, TFT_RST);

// Timing constants
const unsigned long WARMUP_DURATION_MS   = 15000;
const unsigned long COOLDOWN_DURATION_MS = 2500;
const unsigned long WIFI_RETRY_MS        = 10000;
const unsigned long PIR_CONFIRM_MS       = 150;

unsigned long bootTime = 0;
unsigned long lastCaptureTime = 0;
unsigned long lastWifiCheckTime = 0;
unsigned long pirHighStartTime = 0;
bool pirTracking = false;

// Live stream flag (PIR triggers are paused while streaming to avoid conflict)
bool isStreaming = false;
unsigned long lastStreamFrameTime = 0;

bool sdAvailable = false;
uint64_t sdTotalMB = 0;
uint64_t sdFreeMB = 0;
int totalPhotoCount = 0;
int fallbackSeqCount = 0;
int lastPirState = LOW;

String lastEventInfo = "No motion detected yet.";
String shortTriggerText = "Waiting";
String latestFileName = "";
String latestFileDateStr = "-";

int lastDisplayedState = -1;
int lastDisplayedCount = -1;
bool lastDisplayedWifi = false;
bool lastDisplayedStream = false;
String lastDisplayedClock = "";

// Latest captured JPEG buffer and TFT thumbnail buffer (PSRAM)
uint8_t* lastPhotoBuf = nullptr;
size_t lastPhotoLen = 0;

uint16_t* lastThumbBuf = nullptr;
int lastThumbW = 0;
int lastThumbH = 0;

// ==================== 4. TIME (NTP) & FILE HELPERS ====================

bool isTimeSynced() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 5)) return false;
  return (timeinfo.tm_year + 1900) >= 2025;
}

String getClockHHMM() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 5) || (timeinfo.tm_year + 1900) < 2025) {
    return "--:--";
  }
  char buf[6];
  strftime(buf, sizeof(buf), "%H:%M", &timeinfo);
  return String(buf);
}

String getTimestampFileBase() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 10) || (timeinfo.tm_year + 1900) < 2025) {
    return "";
  }
  char buf[25];
  strftime(buf, sizeof(buf), "%Y-%m-%d_%H-%M-%S", &timeinfo);
  return String(buf);
}

String formatDisplayDate(const String& path) {
  String name = path;
  if (name.startsWith("/")) name = name.substring(1);
  if (name.endsWith(".jpg")) name = name.substring(0, name.length() - 4);

  // Converts YYYY-MM-DD_HH-MM-SS format into DD.MM.YYYY HH:MM:SS
  if (name.length() >= 19 && name.charAt(4) == '-' && name.charAt(7) == '-' && name.charAt(10) == '_') {
    String yyyy = name.substring(0, 4);
    String mm   = name.substring(5, 7);
    String dd   = name.substring(8, 10);
    String hh   = name.substring(11, 13);
    String min  = name.substring(14, 16);
    String ss   = name.substring(17, 19);
    return dd + "." + mm + "." + yyyy + " " + hh + ":" + min + ":" + ss;
  }
  return name;
}

String formatUptime() {
  unsigned long sec = millis() / 1000;
  unsigned long h = sec / 3600;
  unsigned long m = (sec % 3600) / 60;
  unsigned long s = sec % 60;
  char buf[20];
  snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu", h, m, s);
  return String(buf);
}

void updateSDStats() {
  if (!sdAvailable) return;
  sdTotalMB = SD_MMC.totalBytes() / (1024 * 1024);
  uint64_t usedMB = SD_MMC.usedBytes() / (1024 * 1024);
  sdFreeMB = (sdTotalMB >= usedMB) ? (sdTotalMB - usedMB) : 0;

  std::vector<String> files;
  File root = SD_MMC.open("/");
  if (!root) return;

  File file = root.openNextFile();
  while (file) {
    if (!file.isDirectory()) {
      String fname = String(file.name());
      if (!fname.startsWith("/")) fname = "/" + fname;
      if (fname.endsWith(".jpg")) {
        files.push_back(fname);
        int idx = fname.indexOf("capture_");
        int dot = fname.lastIndexOf(".jpg");
        if (idx != -1 && dot > idx + 8) {
          int num = fname.substring(idx + 8, dot).toInt();
          if (num > fallbackSeqCount) fallbackSeqCount = num;
        }
      }
    }
    file.close();
    file = root.openNextFile();
  }
  root.close();

  totalPhotoCount = files.size();
  if (totalPhotoCount > 0) {
    std::sort(files.begin(), files.end(), std::greater<String>());
    if (latestFileName == "") {
      latestFileName = files[0];
      latestFileDateStr = formatDisplayDate(latestFileName);
    }
  }
}

// ==================== 5. TFT DISPLAY & HARDWARE FUNCTIONS ====================

void initTFT() {
  tft.initR(INITR_BLACKTAB);
  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);

  tft.fillRect(0, 0, 160, 17, 0x1976);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(1);
  tft.setCursor(6, 5);
  tft.print("IoT CAMERA");

  Serial.println("[OK] 1.8 inch TFT display initialized.");
}

void updateTFTDisplay(bool force = false) {
  bool wifiConnected = (WiFi.status() == WL_CONNECTED);
  String clockStr = getClockHHMM();

  if (!force &&
      (int)currentState == lastDisplayedState &&
      totalPhotoCount == lastDisplayedCount &&
      wifiConnected == lastDisplayedWifi &&
      isStreaming == lastDisplayedStream &&
      clockStr == lastDisplayedClock) {
    return;
  }

  lastDisplayedState = (int)currentState;
  lastDisplayedCount = totalPhotoCount;
  lastDisplayedWifi = wifiConnected;
  lastDisplayedStream = isStreaming;
  lastDisplayedClock = clockStr;

  // Update clock in top-right corner
  tft.fillRect(118, 0, 42, 17, 0x1976);
  tft.setTextColor(ST77XX_YELLOW);
  tft.setTextSize(1);
  tft.setCursor(124, 5);
  tft.print(clockStr);

  // Status banner
  uint16_t boxColor = 0x24A4;
  String statusLabel = "ACTIVE - MONITORING";

  if (isStreaming) {
    boxColor = 0xC800; // Dark Red
    statusLabel = "LIVE STREAM ACTIVE";
  } else {
    switch (currentState) {
      case S0_INIT_WARMUP:
        boxColor = ST77XX_ORANGE;
        statusLabel = "PIR WARM-UP (15s)";
        break;
      case S1_IDLE_MONITORING:
        boxColor = 0x24A4;
        statusLabel = "ACTIVE - MONITORING";
        break;
      case S2_CAPTURE_SAVE:
        boxColor = ST77XX_RED;
        statusLabel = "MOTION! CAPTURING";
        break;
      case S3_COOLDOWN:
        boxColor = 0x1359;
        statusLabel = "COOLDOWN ACTIVE";
        break;
      case S4_FAULT_OFFLINE:
        boxColor = 0xA000;
        statusLabel = "OFFLINE (NO WI-FI)";
        break;
      case S5_PAUSED:
        boxColor = 0x528A;
        statusLabel = "SYSTEM PAUSED";
        break;
    }
  }

  tft.fillRoundRect(2, 19, 156, 15, 3, boxColor);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(1);
  int textX = (160 - (statusLabel.length() * 6)) / 2;
  if (textX < 4) textX = 4;
  tft.setCursor(textX, 23);
  tft.print(statusLabel);

  // Left Panel: Thumbnail preview
  tft.drawRect(2, 36, 102, 77, 0x7BEF);
  if (lastThumbBuf != nullptr && lastThumbW > 0 && lastThumbH > 0) {
    int offsetX = 3 + (100 - lastThumbW) / 2;
    int offsetY = 37 + (75 - lastThumbH) / 2;
    if (lastThumbW < 100 || lastThumbH < 75) {
      tft.fillRect(3, 37, 100, 75, ST77XX_BLACK);
    }
    tft.drawRGBBitmap(offsetX, offsetY, lastThumbBuf, lastThumbW, lastThumbH);
  } else {
    tft.fillRect(3, 37, 100, 75, 0x18E3);
    tft.setTextColor(0xBDF7);
    tft.setCursor(32, 64);
    tft.print("Waiting");
    tft.setCursor(26, 76);
    tft.print("for Image");
  }

  server.handleClient();

  // Right Panel: Summary info
  tft.fillRect(106, 36, 54, 78, ST77XX_BLACK);

  tft.setCursor(108, 38);
  tft.setTextColor(ST77XX_GREEN);
  tft.print("Saved:");
  tft.setCursor(108, 48);
  tft.setTextColor(ST77XX_WHITE);
  tft.print(totalPhotoCount);
  tft.print(" pcs");

  tft.setCursor(108, 63);
  tft.setTextColor(ST77XX_YELLOW);
  tft.print("Free SD:");
  tft.setCursor(108, 73);
  tft.setTextColor(ST77XX_WHITE);
  if (sdAvailable) {
    tft.print((unsigned long)(sdFreeMB / 1024));
    tft.print(".");
    tft.print((unsigned long)((sdFreeMB % 1024) / 103));
    tft.print("GB");
  } else {
    tft.print("PSRAM");
  }

  tft.setCursor(108, 88);
  tft.setTextColor(0xBDF7);
  tft.print("Trig:");
  tft.setCursor(108, 98);
  tft.setTextColor(ST77XX_WHITE);
  tft.print(shortTriggerText.substring(0, 8));

  // Bottom bar: IP address
  tft.fillRect(0, 115, 160, 13, ST77XX_BLACK);
  tft.drawFastHLine(0, 115, 160, 0x4208);
  tft.setCursor(4, 118);
  tft.setTextColor(ST77XX_CYAN);
  tft.print("IP: ");
  tft.setTextColor(ST77XX_WHITE);
  if (wifiConnected) {
    tft.print(WiFi.localIP().toString());
  } else {
    tft.print("Disconnected");
  }
}

void updateStatusLED() {
  unsigned long now = millis();
  if (isStreaming) {
    digitalWrite(STATUS_LED_PIN, (now / 120) % 2);
    return;
  }
  switch (currentState) {
    case S0_INIT_WARMUP:
      digitalWrite(STATUS_LED_PIN, (now / 200) % 2);
      break;
    case S1_IDLE_MONITORING:
      digitalWrite(STATUS_LED_PIN, HIGH);
      break;
    case S3_COOLDOWN:
      digitalWrite(STATUS_LED_PIN, (now / 500) % 2);
      break;
    case S4_FAULT_OFFLINE:
      digitalWrite(STATUS_LED_PIN, ((now % 1000) < 150) || ((now % 1000) > 300 && (now % 1000) < 450));
      break;
    case S5_PAUSED:
      digitalWrite(STATUS_LED_PIN, LOW);
      break;
    default:
      break;
  }
}

bool initCamera() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0       = Y2_GPIO_NUM;
  config.pin_d1       = Y3_GPIO_NUM;
  config.pin_d2       = Y4_GPIO_NUM;
  config.pin_d3       = Y5_GPIO_NUM;
  config.pin_d4       = Y6_GPIO_NUM;
  config.pin_d5       = Y7_GPIO_NUM;
  config.pin_d6       = Y8_GPIO_NUM;
  config.pin_d7       = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;

  if (psramFound()) {
    Serial.println("[OK] PSRAM detected.");
    config.frame_size   = FRAMESIZE_SVGA;
    config.jpeg_quality = 20;
    config.fb_count     = 1;
    config.fb_location  = CAMERA_FB_IN_PSRAM;
  } else {
    Serial.println("[WARNING] PSRAM not detected! Select Tools -> PSRAM -> OPI PSRAM.");
    config.frame_size   = FRAMESIZE_VGA;
    config.jpeg_quality = 20;
    config.fb_count     = 1;
    config.fb_location  = CAMERA_FB_IN_DRAM;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("[ERROR] Camera init failed! Error code: 0x%x\n", err);
    return false;
  }
  Serial.println("[OK] OV2640 camera initialized successfully.");
  return true;
}

bool initSDCard() {
  SD_MMC.setPins(SD_CLK_PIN, SD_CMD_PIN, SD_D0_PIN);
  if (!SD_MMC.begin("/sdcard", true)) {
    Serial.println("[INFO] microSD card mount failed (make sure it is formatted as FAT32).");
    return false;
  }
  if (SD_MMC.cardType() == CARD_NONE) {
    Serial.println("[INFO] No microSD card detected.");
    return false;
  }

  sdAvailable = true;
  updateSDStats();
  Serial.printf("[OK] microSD card ready (%llu MB free / %llu MB total). Photos: %d\n",
                sdFreeMB, sdTotalMB, totalPhotoCount);
  return true;
}

void captureAndSavePhoto(const char* triggerSource, const char* shortLabel) {
  camera_fb_t* fb = esp_camera_fb_get();
  if (fb) esp_camera_fb_return(fb);
  fb = esp_camera_fb_get();

  if (!fb) {
    Serial.println("[ERROR] Camera capture failed!");
    return;
  }

  // Generate filename using real NTP date and time
  String tsBase = getTimestampFileBase();
  String newFileName = "";
  if (tsBase != "") {
    newFileName = "/" + tsBase + ".jpg";
    int suffix = 1;
    while (sdAvailable && SD_MMC.exists(newFileName.c_str())) {
      newFileName = "/" + tsBase + "_" + String(suffix++) + ".jpg";
    }
  } else {
    fallbackSeqCount++;
    char buf[24];
    snprintf(buf, sizeof(buf), "/capture_%04d.jpg", fallbackSeqCount);
    newFileName = String(buf);
  }

  // 1. Copy JPEG to PSRAM buffer for the web interface
  if (lastPhotoBuf != nullptr) {
    free(lastPhotoBuf);
    lastPhotoBuf = nullptr;
  }
  lastPhotoBuf = (uint8_t*)(psramFound() ? ps_malloc(fb->len) : malloc(fb->len));
  if (lastPhotoBuf != nullptr) {
    memcpy(lastPhotoBuf, fb->buf, fb->len);
    lastPhotoLen = fb->len;
  }

  // 2. Save to microSD card
  if (sdAvailable) {
    File file = SD_MMC.open(newFileName.c_str(), FILE_WRITE);
    if (file) {
      size_t written = file.write(fb->buf, fb->len);
      file.close();
      if (written == fb->len) {
        Serial.printf("[SAVED] Written to SD card: %s (%u bytes)\n", newFileName.c_str(), fb->len);
      } else {
        Serial.printf("[ERROR] Incomplete write to SD card: %s\n", newFileName.c_str());
      }
    }
  }

  server.handleClient();

  // 3. Create 1/8 scaled thumbnail for TFT display (100x75 px)
  if (lastThumbBuf != nullptr) {
    free(lastThumbBuf);
    lastThumbBuf = nullptr;
    lastThumbW = 0;
    lastThumbH = 0;
  }
  int thumbW = fb->width / 8;
  int thumbH = fb->height / 8;
  size_t thumbBytes = thumbW * thumbH * sizeof(uint16_t);
  lastThumbBuf = (uint16_t*)(psramFound() ? ps_malloc(thumbBytes) : malloc(thumbBytes));
  if (lastThumbBuf != nullptr) {
    if (jpg2rgb565(fb->buf, fb->len, (uint8_t*)lastThumbBuf, JPG_SCALE_8X)) {
      lastThumbW = thumbW;
      lastThumbH = thumbH;
    } else {
      free(lastThumbBuf);
      lastThumbBuf = nullptr;
    }
  }

  esp_camera_fb_return(fb);

  latestFileName = newFileName;
  latestFileDateStr = formatDisplayDate(newFileName);
  if (sdAvailable) {
    updateSDStats();
  } else {
    totalPhotoCount++;
  }

  shortTriggerText = String(shortLabel);
  lastEventInfo = latestFileDateStr + " | Trigger: " + String(triggerSource);
  Serial.println("[EVENT] " + lastEventInfo);

  for (int i = 0; i < 2; i++) {
    digitalWrite(STATUS_LED_PIN, LOW);
    delay(40);
    digitalWrite(STATUS_LED_PIN, HIGH);
    delay(40);
  }
}

// ==================== 6. SINGLE-PAGE WEB INTERFACE (SPA) ====================

const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>IoT Smart Security Camera - ESP32-S3</title>
<style>
  :root {
    --bg: #0f1115;
    --card: #181b22;
    --card-border: #2a2f3d;
    --text: #f1f5f9;
    --muted: #94a3b8;
    --primary: #2563eb;
    --primary-hover: #1d4ed8;
    --green: #16a34a;
    --orange: #d97706;
    --red: #dc2626;
    --purple: #7c3aed;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body {
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Arial, sans-serif;
    background: var(--bg);
    color: var(--text);
    max-width: 1040px;
    margin: 0 auto;
    padding: 16px;
  }
  header {
    display: flex;
    justify-content: space-between;
    align-items: center;
    flex-wrap: wrap;
    gap: 12px;
    background: var(--card);
    padding: 16px 20px;
    border-radius: 12px;
    border: 1px solid var(--card-border);
    margin-bottom: 16px;
  }
  .title-wrap h1 { font-size: 19px; font-weight: 700; display: flex; align-items: center; gap: 8px; }
  .title-wrap p { font-size: 13px; color: var(--muted); margin-top: 4px; }
  .tabs { display: flex; gap: 8px; background: #101319; padding: 5px; border-radius: 9px; border: 1px solid var(--card-border); }
  .tab-btn {
    border: none;
    background: transparent;
    color: var(--muted);
    padding: 8px 16px;
    border-radius: 6px;
    font-weight: 600;
    font-size: 14px;
    cursor: pointer;
    transition: 0.2s;
  }
  .tab-btn.active { background: var(--primary); color: #fff; }
  .stats-grid {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(210px, 1fr));
    gap: 12px;
    margin-bottom: 16px;
  }
  .stat-card {
    background: var(--card);
    border: 1px solid var(--card-border);
    border-radius: 10px;
    padding: 14px;
  }
  .stat-label { font-size: 12px; color: var(--muted); text-transform: uppercase; letter-spacing: 0.5px; }
  .stat-value { font-size: 16px; font-weight: 700; margin-top: 6px; display: flex; align-items: center; gap: 8px; }
  .stat-sub { font-size: 12px; color: var(--muted); margin-top: 4px; }
  .badge {
    display: inline-block;
    padding: 3px 9px;
    border-radius: 999px;
    font-size: 12px;
    font-weight: 700;
    color: #fff;
    background: var(--green);
  }
  .toolbar {
    display: flex;
    flex-wrap: wrap;
    gap: 10px;
    background: var(--card);
    border: 1px solid var(--card-border);
    border-radius: 12px;
    padding: 14px;
    margin-bottom: 16px;
  }
  button.btn, a.btn {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    border: none;
    padding: 10px 15px;
    border-radius: 8px;
    font-size: 14px;
    font-weight: 600;
    color: #fff;
    background: var(--primary);
    text-decoration: none;
    cursor: pointer;
    transition: opacity 0.15s, transform 0.1s;
  }
  button.btn:hover, a.btn:hover { opacity: 0.92; }
  button.btn:active, a.btn:active { transform: scale(0.98); }
  .btn-green { background: var(--green) !important; }
  .btn-orange { background: var(--orange) !important; }
  .btn-red { background: var(--red) !important; }
  .btn-purple { background: var(--purple) !important; }
  .btn-gray { background: #334155 !important; }

  .panel {
    background: var(--card);
    border: 1px solid var(--card-border);
    border-radius: 12px;
    padding: 16px;
  }
  .panel-head {
    display: flex;
    justify-content: space-between;
    align-items: center;
    flex-wrap: wrap;
    gap: 10px;
    margin-bottom: 14px;
    padding-bottom: 10px;
    border-bottom: 1px solid var(--card-border);
  }
  .panel-head h2 { font-size: 16px; }
  .viewer-box {
    position: relative;
    background: #090b0e;
    border: 1px solid var(--card-border);
    border-radius: 10px;
    min-height: 280px;
    display: flex;
    align-items: center;
    justify-content: center;
    overflow: hidden;
  }
  .viewer-box img {
    width: 100%;
    max-width: 800px;
    max-height: 540px;
    object-fit: contain;
    display: block;
    cursor: zoom-in;
  }
  .live-pill {
    position: absolute;
    top: 12px;
    left: 12px;
    background: rgba(220, 38, 38, 0.92);
    color: #fff;
    padding: 4px 10px;
    border-radius: 6px;
    font-size: 12px;
    font-weight: 700;
    display: none;
    align-items: center;
    gap: 6px;
  }
  .dot { width: 8px; height: 8px; border-radius: 50%; background: #fff; animation: blink 1s infinite; }
  @keyframes blink { 50% { opacity: 0.2; } }

  /* Gallery Grid */
  .gallery-grid {
    display: grid;
    grid-template-columns: repeat(auto-fill, minmax(220px, 1fr));
    gap: 14px;
  }
  .g-item {
    background: #12151c;
    border: 1px solid var(--card-border);
    border-radius: 10px;
    overflow: hidden;
    display: flex;
    flex-direction: column;
  }
  .g-thumb {
    width: 100%;
    height: 155px;
    object-fit: cover;
    background: #1e232e;
    cursor: zoom-in;
  }
  .g-meta { padding: 10px; font-size: 12px; color: var(--muted); flex: 1; }
  .g-meta b { color: var(--text); display: block; font-size: 13px; margin-bottom: 3px; }
  .g-actions { display: flex; gap: 6px; padding: 0 10px 10px; }
  .g-actions a, .g-actions button {
    flex: 1;
    justify-content: center;
    padding: 7px 8px;
    font-size: 12px;
    border-radius: 6px;
  }

  /* Lightbox Modal */
  .lightbox {
    position: fixed;
    inset: 0;
    background: rgba(5, 7, 10, 0.94);
    display: none;
    flex-direction: column;
    align-items: center;
    justify-content: center;
    z-index: 1000;
    padding: 16px;
  }
  .lightbox.open { display: flex; }
  .lb-img {
    max-width: 94vw;
    max-height: 76vh;
    border-radius: 8px;
    border: 1px solid #334155;
    box-shadow: 0 10px 30px rgba(0,0,0,0.6);
  }
  .lb-bar {
    margin-top: 14px;
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    justify-content: center;
    gap: 10px;
    background: var(--card);
    padding: 10px 16px;
    border-radius: 10px;
    border: 1px solid var(--card-border);
  }
  .lb-info { font-size: 13px; color: var(--muted); margin-right: 6px; }

  /* Toast Notification */
  .toast {
    position: fixed;
    bottom: 20px;
    right: 20px;
    background: #1e293b;
    color: #fff;
    border-left: 4px solid var(--primary);
    padding: 12px 16px;
    border-radius: 8px;
    font-size: 14px;
    box-shadow: 0 8px 20px rgba(0,0,0,0.4);
    opacity: 0;
    transform: translateY(12px);
    transition: 0.25s;
    pointer-events: none;
    z-index: 1100;
  }
  .toast.show { opacity: 1; transform: translateY(0); }
  .hidden { display: none !important; }
</style>
</head>
<body>

<header>
  <div class="title-wrap">
    <h1>IoT Smart Security Camera <span style="font-size:12px;color:var(--muted);font-weight:500;">ESP32-S3</span></h1>
    <p id="header-clock">Synchronizing device clock...</p>
  </div>
  <div class="tabs">
    <button class="tab-btn active" id="tab-btn-live" onclick="switchTab('live')">Live View</button>
    <button class="tab-btn" id="tab-btn-gallery" onclick="switchTab('gallery')">Gallery (<span id="tab-count">0</span>)</button>
  </div>
</header>

<section class="stats-grid">
  <div class="stat-card">
    <div class="stat-label">System Status</div>
    <div class="stat-value"><span class="badge" id="sys-badge">Loading</span></div>
    <div class="stat-sub" id="last-event">Waiting...</div>
  </div>
  <div class="stat-card">
    <div class="stat-label">Wi-Fi Connection</div>
    <div class="stat-value" id="wifi-rssi">- dBm</div>
    <div class="stat-sub" id="wifi-ip">IP: -</div>
  </div>
  <div class="stat-card">
    <div class="stat-label">microSD Storage</div>
    <div class="stat-value" id="sd-space">-</div>
    <div class="stat-sub" id="sd-count">0 photos total</div>
  </div>
  <div class="stat-card">
    <div class="stat-label">Uptime</div>
    <div class="stat-value" id="uptime-val">00:00:00</div>
    <div class="stat-sub" id="ntp-status">NTP Time: Checking</div>
  </div>
</section>

<section class="toolbar">
  <button class="btn btn-orange" id="btn-toggle" onclick="toggleSystem()">Pause System</button>
  <button class="btn" onclick="manualCapture()">Manual Capture</button>
  <button class="btn btn-purple" id="btn-stream" onclick="toggleStream()">Live Stream</button>
  <button class="btn btn-red" onclick="rebootDevice()">Restart</button>
</section>

<!-- TAB 1: LIVE VIEW / LATEST CAPTURE -->
<section class="panel" id="panel-live">
  <div class="panel-head">
    <div>
      <h2 id="viewer-title">Latest Captured Image</h2>
      <span id="viewer-sub" style="font-size:12px;color:var(--muted);">No image captured yet</span>
    </div>
    <a class="btn btn-green hidden" id="btn-download-latest" href="#" download>Download Photo</a>
  </div>
  <div class="viewer-box">
    <div class="live-pill" id="live-pill"><span class="dot"></span> LIVE STREAM</div>
    <img id="main-photo" class="hidden" alt="Camera Snapshot" onclick="openLatestLightbox()">
    <p id="no-photo-msg" style="color:var(--muted);padding:20px;text-align:center;">No image captured yet. Waiting for motion in front of the PIR sensor...</p>
  </div>
</section>

<!-- TAB 2: GALLERY -->
<section class="panel hidden" id="panel-gallery">
  <div class="panel-head">
    <div>
      <h2>microSD Photo Gallery</h2>
      <span style="font-size:12px;color:var(--muted);">Click a photo to expand (use arrow keys to navigate)</span>
    </div>
    <div style="display:flex;gap:8px;">
      <button class="btn btn-gray" onclick="loadGallery()">Refresh</button>
      <button class="btn btn-red" onclick="deleteAllPhotos()">Delete All</button>
    </div>
  </div>
  <div class="gallery-grid" id="gallery-grid"></div>
  <p id="gallery-empty" class="hidden" style="color:var(--muted);text-align:center;padding:30px;">No saved photos found.</p>
</section>

<!-- LIGHTBOX MODAL -->
<div class="lightbox" id="lightbox" onclick="if(event.target===this)closeLightbox()">
  <img class="lb-img" id="lb-img" src="" alt="Full Screen">
  <div class="lb-bar">
    <span class="lb-info" id="lb-info">-</span>
    <button class="btn btn-gray" id="lb-prev" onclick="navLightbox(-1)">&#8249; Prev</button>
    <button class="btn btn-gray" id="lb-next" onclick="navLightbox(1)">Next &#8250;</button>
    <a class="btn btn-green" id="lb-download" href="#" download>Download</a>
    <button class="btn btn-red" id="lb-delete" onclick="deleteCurrentLightbox()">Delete</button>
    <button class="btn btn-gray" onclick="closeLightbox()">Close (ESC)</button>
  </div>
</div>

<div class="toast" id="toast"></div>

<script>
let currentPhotoKey = "";
let isPaused = false;
let streaming = false;
let galleryItems = [];
let lbIndex = -1;

function showToast(msg, color = "#2563eb") {
  const t = document.getElementById("toast");
  t.textContent = msg;
  t.style.borderLeftColor = color;
  t.classList.add("show");
  clearTimeout(window._toastTimer);
  window._toastTimer = setTimeout(() => t.classList.remove("show"), 3000);
}

function switchTab(tab) {
  const isLive = (tab === "live");
  document.getElementById("panel-live").classList.toggle("hidden", !isLive);
  document.getElementById("panel-gallery").classList.toggle("hidden", isLive);
  document.getElementById("tab-btn-live").classList.toggle("active", isLive);
  document.getElementById("tab-btn-gallery").classList.toggle("active", !isLive);
  if (!isLive) {
    if (streaming) toggleStream();
    loadGallery();
  }
}

async function pollStatus() {
  try {
    const r = await fetch("/status", { credentials: "same-origin", cache: "no-store" });
    if (!r.ok) return;
    const d = await r.json();

    document.getElementById("header-clock").textContent = "Device Time: " + d.clock;
    document.getElementById("tab-count").textContent = d.count;

    const sb = document.getElementById("sys-badge");
    sb.textContent = d.stateText;
    sb.style.background = d.stateColor;
    document.getElementById("last-event").textContent = d.event;

    document.getElementById("wifi-rssi").textContent = d.rssi + " dBm";
    document.getElementById("wifi-ip").textContent = "IP: " + d.ip;

    if (d.sdAvailable) {
      document.getElementById("sd-space").textContent = (d.sdFreeMB / 1024).toFixed(1) + " / " + (d.sdTotalMB / 1024).toFixed(1) + " GB";
      document.getElementById("sd-count").textContent = "Free space | " + d.count + " photos total";
    } else {
      document.getElementById("sd-space").textContent = "PSRAM Mode";
      document.getElementById("sd-count").textContent = "No SD card inserted";
    }

    document.getElementById("uptime-val").textContent = d.uptime;
    document.getElementById("ntp-status").textContent = d.ntpSynced ? "NTP Time: Synced" : "NTP Time: Pending";

    isPaused = d.paused;
    const toggleBtn = document.getElementById("btn-toggle");
    if (isPaused) {
      toggleBtn.textContent = "Start System";
      toggleBtn.className = "btn btn-green";
    } else {
      toggleBtn.textContent = "Pause System";
      toggleBtn.className = "btn btn-orange";
    }

    if (!streaming && d.hasPhoto && d.latestKey !== currentPhotoKey) {
      currentPhotoKey = d.latestKey;
      const img = document.getElementById("main-photo");
      img.src = "/latest.jpg?v=" + encodeURIComponent(d.latestKey);
      img.classList.remove("hidden");
      document.getElementById("no-photo-msg").classList.add("hidden");
      document.getElementById("viewer-title").textContent = "Latest Captured Image";
      document.getElementById("viewer-sub").textContent = "Captured at: " + d.latestDate;

      const dlBtn = document.getElementById("btn-download-latest");
      if (d.latestFile) {
        dlBtn.href = "/photo?name=" + encodeURIComponent(d.latestFile) + "&dl=1";
        dlBtn.setAttribute("download", d.latestFile.replace("/", ""));
        dlBtn.classList.remove("hidden");
      }
    }
  } catch (e) {}
}

async function toggleSystem() {
  try {
    const r = await fetch("/toggle", { credentials: "same-origin" });
    if (r.ok) {
      showToast(isPaused ? "System switched to monitoring mode." : "System paused.", isPaused ? "#16a34a" : "#d97706");
      pollStatus();
    }
  } catch (e) { showToast("Action failed.", "#dc2626"); }
}

async function manualCapture() {
  if (streaming) toggleStream();
  showToast("Capturing photo...", "#2563eb");
  try {
    const r = await fetch("/capture", { credentials: "same-origin" });
    if (r.ok) {
      showToast("Photo captured and saved.", "#16a34a");
      pollStatus();
    }
  } catch (e) { showToast("Capture error.", "#dc2626"); }
}

function toggleStream() {
  streaming = !streaming;
  const btn = document.getElementById("btn-stream");
  const pill = document.getElementById("live-pill");
  const img = document.getElementById("main-photo");

  if (streaming) {
    switchTab("live");
    btn.textContent = "Stop Live Stream";
    btn.className = "btn btn-red";
    pill.style.display = "inline-flex";
    document.getElementById("no-photo-msg").classList.add("hidden");
    document.getElementById("btn-download-latest").classList.add("hidden");
    document.getElementById("viewer-title").textContent = "Live Camera Stream";
    document.getElementById("viewer-sub").textContent = "PIR motion capture is temporarily paused during live streaming";
    img.classList.remove("hidden");
    showToast("Live stream started.", "#7c3aed");
    fetchNextStreamFrame();
  } else {
    btn.textContent = "Live Stream";
    btn.className = "btn btn-purple";
    pill.style.display = "none";
    fetch("/stream_stop", { credentials: "same-origin" }).catch(() => {});
    currentPhotoKey = "";
    showToast("Live stream stopped. Returned to PIR monitoring.", "#16a34a");
    pollStatus();
  }
}

function fetchNextStreamFrame() {
  if (!streaming) return;
  const img = document.getElementById("main-photo");
  const nextImg = new Image();
  nextImg.onload = () => {
    if (!streaming) return;
    img.src = nextImg.src;
    setTimeout(fetchNextStreamFrame, 70);
  };
  nextImg.onerror = () => {
    if (!streaming) return;
    setTimeout(fetchNextStreamFrame, 400);
  };
  nextImg.src = "/frame?t=" + Date.now();
}

async function rebootDevice() {
  if (!confirm("ESP32-S3 will restart. Do you want to continue?")) return;
  showToast("Restarting device, please wait 6 seconds...", "#dc2626");
  fetch("/reboot", { credentials: "same-origin" }).catch(() => {});
  setTimeout(() => location.reload(), 6500);
}

// ==================== GALLERY & LIGHTBOX ====================

async function loadGallery() {
  const grid = document.getElementById("gallery-grid");
  const empty = document.getElementById("gallery-empty");
  grid.innerHTML = "<p style='color:var(--muted);'>Loading gallery...</p>";
  empty.classList.add("hidden");

  try {
    const r = await fetch("/api/gallery", { credentials: "same-origin", cache: "no-store" });
    if (!r.ok) return;
    galleryItems = await r.json();
    grid.innerHTML = "";

    if (galleryItems.length === 0) {
      empty.classList.remove("hidden");
      return;
    }

    galleryItems.forEach((item, idx) => {
      const cleanName = item.name.replace("/", "");
      const card = document.createElement("div");
      card.className = "g-item";
      card.innerHTML = `
        <img class="g-thumb seq-img" data-src="/photo?name=${encodeURIComponent(item.name)}" alt="${cleanName}" onclick="openLightbox(${idx})">
        <div class="g-meta">
          <b>${item.date}</b>
          <span>${cleanName} (${item.sizeKB} KB)</span>
        </div>
        <div class="g-actions">
          <a class="btn btn-green" href="/photo?name=${encodeURIComponent(item.name)}&dl=1" download="${cleanName}">Download</a>
          <button class="btn btn-red" onclick="deletePhoto('${item.name}')">Delete</button>
        </div>
      `;
      grid.appendChild(card);
    });

    // Load thumbnails sequentially to avoid overloading the ESP32
    const imgs = Array.from(document.querySelectorAll(".seq-img"));
    function loadNext(i) {
      if (i >= imgs.length) return;
      imgs[i].onload = imgs[i].onerror = () => loadNext(i + 1);
      imgs[i].src = imgs[i].dataset.src;
    }
    loadNext(0);
  } catch (e) {
    grid.innerHTML = "<p style='color:#ef4444;'>Failed to load gallery.</p>";
  }
}

async function deletePhoto(name) {
  if (!confirm("Are you sure you want to delete " + name.replace("/", "") + "?")) return;
  try {
    const r = await fetch("/delete?name=" + encodeURIComponent(name), { credentials: "same-origin" });
    if (r.ok) {
      showToast("Photo deleted.", "#16a34a");
      closeLightbox();
      loadGallery();
      pollStatus();
    }
  } catch (e) { showToast("Delete failed.", "#dc2626"); }
}

async function deleteAllPhotos() {
  if (!confirm("ALL photos on the SD card will be permanently deleted! Are you sure?")) return;
  try {
    const r = await fetch("/delete_all", { credentials: "same-origin" });
    if (r.ok) {
      showToast("All photos deleted.", "#16a34a");
      currentPhotoKey = "";
      document.getElementById("main-photo").classList.add("hidden");
      document.getElementById("no-photo-msg").classList.remove("hidden");
      document.getElementById("btn-download-latest").classList.add("hidden");
      loadGallery();
      pollStatus();
    }
  } catch (e) { showToast("Action failed.", "#dc2626"); }
}

function openLatestLightbox() {
  if (streaming) return;
  const img = document.getElementById("main-photo");
  if (!img.src) return;
  lbIndex = -1;
  document.getElementById("lb-img").src = img.src;
  document.getElementById("lb-info").textContent = document.getElementById("viewer-sub").textContent;
  document.getElementById("lb-prev").classList.add("hidden");
  document.getElementById("lb-next").classList.add("hidden");
  document.getElementById("lb-delete").classList.add("hidden");

  const dlMain = document.getElementById("btn-download-latest");
  const lbDl = document.getElementById("lb-download");
  if (!dlMain.classList.contains("hidden")) {
    lbDl.href = dlMain.href;
    lbDl.setAttribute("download", dlMain.getAttribute("download"));
    lbDl.classList.remove("hidden");
  } else {
    lbDl.classList.add("hidden");
  }
  document.getElementById("lightbox").classList.add("open");
}

function openLightbox(idx) {
  if (idx < 0 || idx >= galleryItems.length) return;
  lbIndex = idx;
  const item = galleryItems[idx];
  const cleanName = item.name.replace("/", "");

  document.getElementById("lb-img").src = "/photo?name=" + encodeURIComponent(item.name);
  document.getElementById("lb-info").textContent = `${idx + 1} / ${galleryItems.length}  |  ${item.date} (${item.sizeKB} KB)`;

  document.getElementById("lb-prev").classList.toggle("hidden", idx <= 0);
  document.getElementById("lb-next").classList.toggle("hidden", idx >= galleryItems.length - 1);
  document.getElementById("lb-delete").classList.remove("hidden");

  const lbDl = document.getElementById("lb-download");
  lbDl.href = "/photo?name=" + encodeURIComponent(item.name) + "&dl=1";
  lbDl.setAttribute("download", cleanName);
  lbDl.classList.remove("hidden");

  document.getElementById("lightbox").classList.add("open");
}

function navLightbox(dir) {
  if (lbIndex === -1) return;
  const next = lbIndex + dir;
  if (next >= 0 && next < galleryItems.length) {
    openLightbox(next);
  }
}

function deleteCurrentLightbox() {
  if (lbIndex >= 0 && lbIndex < galleryItems.length) {
    deletePhoto(galleryItems[lbIndex].name);
  }
}

function closeLightbox() {
  document.getElementById("lightbox").classList.remove("open");
  document.getElementById("lb-img").src = "";
}

document.addEventListener("keydown", (e) => {
  if (!document.getElementById("lightbox").classList.contains("open")) return;
  if (e.key === "Escape") closeLightbox();
  if (e.key === "ArrowLeft") navLightbox(-1);
  if (e.key === "ArrowRight") navLightbox(1);
});

pollStatus();
setInterval(pollStatus, 1500);
</script>
</body>
</html>
)rawliteral";

// ==================== 7. WEB SERVER HANDLER FUNCTIONS ====================

bool checkAuth() {
  if (!server.authenticate(WEB_USER, WEB_PASS)) {
    server.requestAuthentication();
    return false;
  }
  return true;
}

bool isValidJpgPath(const String& path) {
  return path.startsWith("/") && path.indexOf("..") == -1 && path.endsWith(".jpg");
}

void handleRoot() {
  if (!checkAuth()) return;
  server.send_P(200, "text/html", INDEX_HTML);
}

void handleStatus() {
  if (!checkAuth()) return;

  String stateText = "ACTIVE (MONITORING)";
  String stateColor = "#16a34a";

  if (isStreaming) {
    stateText = "LIVE STREAM ACTIVE";
    stateColor = "#7c3aed";
  } else if (currentState == S0_INIT_WARMUP) {
    stateText = "PIR WARMING UP";
    stateColor = "#d97706";
  } else if (currentState == S5_PAUSED) {
    stateText = "PAUSED (STANDBY)";
    stateColor = "#64748b";
  } else if (currentState == S3_COOLDOWN) {
    stateText = "COOLDOWN";
    stateColor = "#2563eb";
  } else if (currentState == S4_FAULT_OFFLINE) {
    stateText = "OFFLINE (NO WI-FI)";
    stateColor = "#dc2626";
  }

  String safeEvent = lastEventInfo;
  safeEvent.replace("\\", "\\\\");
  safeEvent.replace("\"", "\\\"");

  String latestKey = (latestFileName != "") ? latestFileName : String(totalPhotoCount);

  String json = "{";
  json += "\"count\":" + String(totalPhotoCount) + ",";
  json += "\"hasPhoto\":" + String((lastPhotoBuf != nullptr && lastPhotoLen > 0) ? "true" : "false") + ",";
  json += "\"latestKey\":\"" + latestKey + "\",";
  json += "\"latestFile\":\"" + latestFileName + "\",";
  json += "\"latestDate\":\"" + latestFileDateStr + "\",";
  json += "\"stateText\":\"" + stateText + "\",";
  json += "\"stateColor\":\"" + stateColor + "\",";
  json += "\"paused\":" + String(currentState == S5_PAUSED ? "true" : "false") + ",";
  json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"sdAvailable\":" + String(sdAvailable ? "true" : "false") + ",";
  json += "\"sdTotalMB\":" + String((unsigned long)sdTotalMB) + ",";
  json += "\"sdFreeMB\":" + String((unsigned long)sdFreeMB) + ",";
  json += "\"uptime\":\"" + formatUptime() + "\",";
  json += "\"clock\":\"" + getClockHHMM() + "\",";
  json += "\"ntpSynced\":" + String(isTimeSynced() ? "true" : "false") + ",";
  json += "\"event\":\"" + safeEvent + "\"";
  json += "}";

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void handleStreamFrame() {
  if (!checkAuth()) return;

  isStreaming = true;
  lastStreamFrameTime = millis();

  camera_fb_t* fb = esp_camera_fb_get();
  if (fb) esp_camera_fb_return(fb);
  fb = esp_camera_fb_get();

  if (!fb) {
    server.send(503, "text/plain", "Failed to grab camera frame");
    return;
  }

  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  server.setContentLength(fb->len);
  server.send(200, "image/jpeg", "");
  server.client().write(fb->buf, fb->len);
  esp_camera_fb_return(fb);
}

void handleStreamStop() {
  if (!checkAuth()) return;
  isStreaming = false;
  lastPirState = digitalRead(PIR_PIN);
  pirTracking = false;
  updateTFTDisplay(true);
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleApiGallery() {
  if (!checkAuth()) return;
  if (!sdAvailable) {
    server.send(200, "application/json", "[]");
    return;
  }

  struct PhotoMeta {
    String name;
    size_t sizeKB;
  };
  std::vector<PhotoMeta> list;

  File root = SD_MMC.open("/");
  if (root) {
    File file = root.openNextFile();
    while (file) {
      if (!file.isDirectory()) {
        String fname = String(file.name());
        if (!fname.startsWith("/")) fname = "/" + fname;
        if (fname.endsWith(".jpg")) {
          list.push_back({fname, file.size() / 1024});
        }
      }
      file.close();
      file = root.openNextFile();
    }
    root.close();
  }

  // Sort in descending order so the newest date-time appears first
  std::sort(list.begin(), list.end(), [](const PhotoMeta& a, const PhotoMeta& b) {
    return a.name > b.name;
  });

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", "");
  server.sendContent("[");

  for (size_t i = 0; i < list.size(); i++) {
    String entry = "{";
    entry += "\"name\":\"" + list[i].name + "\",";
    entry += "\"date\":\"" + formatDisplayDate(list[i].name) + "\",";
    entry += "\"sizeKB\":" + String(list[i].sizeKB);
    entry += "}";
    if (i + 1 < list.size()) entry += ",";
    server.sendContent(entry);
  }

  server.sendContent("]");
  server.sendContent("");
}

void handleToggleSystem() {
  if (!checkAuth()) return;

  pirTracking = false;
  isStreaming = false;
  if (currentState == S5_PAUSED) {
    lastPirState = digitalRead(PIR_PIN);
    if (millis() - bootTime < WARMUP_DURATION_MS) {
      currentState = S0_INIT_WARMUP;
    } else {
      currentState = (WiFi.status() == WL_CONNECTED) ? S1_IDLE_MONITORING : S4_FAULT_OFFLINE;
    }
    shortTriggerText = "Started";
    lastEventInfo = "System STARTED by user.";
    Serial.println("[CONTROL] System switched to monitoring mode.");
  } else {
    currentState = S5_PAUSED;
    shortTriggerText = "Paused";
    lastEventInfo = "System PAUSED by user.";
    Serial.println("[CONTROL] System paused (S5_PAUSED).");
  }

  updateTFTDisplay(true);
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleReboot() {
  if (!checkAuth()) return;
  server.send(200, "application/json", "{\"ok\":true}");
  Serial.println("[CONTROL] Reboot requested from web interface...");
  delay(400);
  ESP.restart();
}

void handleDeletePhoto() {
  if (!checkAuth()) return;
  if (!sdAvailable || !server.hasArg("name")) {
    server.send(400, "text/plain", "Invalid request");
    return;
  }

  String path = server.arg("name");
  if (!path.startsWith("/")) path = "/" + path;

  if (!isValidJpgPath(path)) {
    server.send(403, "text/plain", "Unauthorized file operation");
    return;
  }

  if (SD_MMC.exists(path.c_str())) {
    if (SD_MMC.remove(path.c_str())) {
      Serial.println("[DELETED] " + path);
      if (path == latestFileName) {
        latestFileName = "";
        latestFileDateStr = "-";
      }
      updateSDStats();
      shortTriggerText = "Deleted";
      lastEventInfo = path.substring(1) + " deleted.";
      updateTFTDisplay(true);
    }
  }

  server.send(200, "application/json", "{\"ok\":true}");
}

void handleDeleteAllPhotos() {
  if (!checkAuth()) return;
  if (!sdAvailable) {
    server.send(400, "text/plain", "No SD card");
    return;
  }

  std::vector<String> filesToDelete;
  File root = SD_MMC.open("/");
  if (root) {
    File file = root.openNextFile();
    while (file) {
      if (!file.isDirectory()) {
        String fname = String(file.name());
        if (!fname.startsWith("/")) fname = "/" + fname;
        if (fname.endsWith(".jpg")) {
          filesToDelete.push_back(fname);
        }
      }
      file.close();
      file = root.openNextFile();
    }
    root.close();
  }

  int deletedCount = 0;
  for (const String& path : filesToDelete) {
    if (SD_MMC.remove(path.c_str())) {
      deletedCount++;
    }
  }

  if (lastPhotoBuf != nullptr) {
    free(lastPhotoBuf);
    lastPhotoBuf = nullptr;
    lastPhotoLen = 0;
  }

  if (lastThumbBuf != nullptr) {
    free(lastThumbBuf);
    lastThumbBuf = nullptr;
    lastThumbW = 0;
    lastThumbH = 0;
  }

  totalPhotoCount = 0;
  fallbackSeqCount = 0;
  latestFileName = "";
  latestFileDateStr = "-";
  updateSDStats();
  shortTriggerText = "Cleared";
  lastEventInfo = "All photos deleted (" + String(deletedCount) + " files).";
  Serial.println("[CLEARED] " + lastEventInfo);
  updateTFTDisplay(true);

  server.send(200, "application/json", "{\"ok\":true}");
}

void handleLatestJpg() {
  if (!checkAuth()) return;
  if (lastPhotoBuf == nullptr || lastPhotoLen == 0) {
    server.send(404, "text/plain", "No photo captured yet");
    return;
  }
  server.sendHeader("Cache-Control", "public, max-age=3600");
  server.setContentLength(lastPhotoLen);
  server.send(200, "image/jpeg", "");
  server.client().write(lastPhotoBuf, lastPhotoLen);
}

void handleSdPhoto() {
  if (!checkAuth()) return;
  if (!sdAvailable || !server.hasArg("name")) {
    server.send(400, "text/plain", "Invalid request");
    return;
  }
  String path = server.arg("name");
  if (!path.startsWith("/")) path = "/" + path;

  if (!isValidJpgPath(path)) {
    server.send(403, "text/plain", "Unauthorized file access");
    return;
  }

  File file = SD_MMC.open(path.c_str(), FILE_READ);
  if (!file) {
    server.send(404, "text/plain", "File not found");
    return;
  }

  if (server.hasArg("dl")) {
    String cleanName = path.substring(1);
    server.sendHeader("Content-Disposition", "attachment; filename=\"" + cleanName + "\"");
  }
  server.sendHeader("Cache-Control", "public, max-age=86400");
  server.streamFile(file, "image/jpeg");
  file.close();
}

void handleManualCapture() {
  if (!checkAuth()) return;
  isStreaming = false;
  captureAndSavePhoto("Web Manual", "Web");
  updateTFTDisplay(true);
  server.send(200, "application/json", "{\"ok\":true}");
}

// ==================== 8. SETUP & MAIN LOOP ====================

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n--- IoT Smart Security Camera Starting ---");

  pinMode(PIR_PIN, INPUT_PULLDOWN);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);

  initCamera();
  initSDCard();
  initTFT();
  updateTFTDisplay(true);

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_11dBm);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to Wi-Fi");

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 15000) {
    digitalWrite(STATUS_LED_PIN, !digitalRead(STATUS_LED_PIN));
    delay(250);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[OK] Wi-Fi connected! Open in browser:");
    Serial.print("http://");
    Serial.println(WiFi.localIP());

    // Synchronize Turkey time (UTC+3) via NTP
    configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER_1, NTP_SERVER_2);
    Serial.println("[INFO] NTP time synchronization started.");
  } else {
    Serial.println("\n[WARNING] Wi-Fi connection failed! Entering S4 (Offline) mode after warm-up.");
  }

  server.on("/", handleRoot);
  server.on("/status", handleStatus);
  server.on("/frame", handleStreamFrame);
  server.on("/stream_stop", handleStreamStop);
  server.on("/api/gallery", handleApiGallery);
  server.on("/toggle", handleToggleSystem);
  server.on("/reboot", handleReboot);
  server.on("/delete", handleDeletePhoto);
  server.on("/delete_all", handleDeleteAllPhotos);
  server.on("/latest.jpg", handleLatestJpg);
  server.on("/photo", handleSdPhoto);
  server.on("/capture", handleManualCapture);
  server.begin();

  currentState = S0_INIT_WARMUP;
  bootTime = millis();
  updateTFTDisplay(true);
  Serial.println("Waiting for PIR sensor warm-up (15 seconds)...");
}

void loop() {
  server.handleClient();
  updateStatusLED();

  unsigned long now = millis();

  // Auto-return to PIR monitoring after 5s if browser tab closes during live stream
  if (isStreaming && (now - lastStreamFrameTime > 5000)) {
    isStreaming = false;
    lastPirState = digitalRead(PIR_PIN);
    pirTracking = false;
    Serial.println("[INFO] Live stream timed out: returning to PIR monitoring.");
  }

  if (now - lastWifiCheckTime >= WIFI_RETRY_MS) {
    lastWifiCheckTime = now;
    if (WiFi.status() != WL_CONNECTED) {
      if (currentState != S4_FAULT_OFFLINE && currentState != S5_PAUSED) {
        Serial.println("[ERROR] Wi-Fi connection lost! Switched to S4 (Offline) mode.");
        currentState = S4_FAULT_OFFLINE;
      }
      WiFi.reconnect();
    } else if (currentState == S4_FAULT_OFFLINE) {
      Serial.println("[RECOVERED] Wi-Fi reconnected! Returned to S1 (Monitoring) mode.");
      configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER_1, NTP_SERVER_2);
      currentState = S1_IDLE_MONITORING;
    }
  }

  switch (currentState) {
    case S0_INIT_WARMUP:
      if (now - bootTime >= WARMUP_DURATION_MS) {
        lastPirState = digitalRead(PIR_PIN);
        pirTracking = false;
        currentState = (WiFi.status() == WL_CONNECTED) ? S1_IDLE_MONITORING : S4_FAULT_OFFLINE;
        Serial.println("[READY] PIR warm-up complete. Monitoring for motion...");
      }
      break;

    case S1_IDLE_MONITORING: {
      if (isStreaming) break; // Hold PIR trigger while live streaming
      int currentPir = digitalRead(PIR_PIN);
      if (currentPir == HIGH) {
        if (lastPirState == LOW) {
          if (!pirTracking) {
            pirTracking = true;
            pirHighStartTime = now;
          } else if (now - pirHighStartTime >= PIR_CONFIRM_MS) {
            Serial.println("[TRIGGER] Motion detected! Capturing immediately...");
            lastPirState = HIGH;
            pirTracking = false;
            currentState = S2_CAPTURE_SAVE;
          }
        }
      } else {
        pirTracking = false;
        if (lastPirState == HIGH) {
          lastPirState = LOW;
          Serial.println("[READY] PIR signal reset (LOW), waiting for new motion.");
        }
      }
      break;
    }

    case S2_CAPTURE_SAVE:
      captureAndSavePhoto("PIR Sensor", "PIR");
      lastCaptureTime = now;
      currentState = S3_COOLDOWN;
      break;

    case S3_COOLDOWN:
      if (now - lastCaptureTime >= COOLDOWN_DURATION_MS && digitalRead(PIR_PIN) == LOW) {
        lastPirState = LOW;
        pirTracking = false;
        currentState = (WiFi.status() == WL_CONNECTED) ? S1_IDLE_MONITORING : S4_FAULT_OFFLINE;
      }
      break;

    case S4_FAULT_OFFLINE: {
      int currentPir = digitalRead(PIR_PIN);
      if (currentPir == HIGH) {
        if (lastPirState == LOW && (now - lastCaptureTime >= COOLDOWN_DURATION_MS)) {
          if (!pirTracking) {
            pirTracking = true;
            pirHighStartTime = now;
          } else if (now - pirHighStartTime >= PIR_CONFIRM_MS) {
            Serial.println("[OFFLINE TRIGGER] Motion detected! Capturing immediately...");
            lastPirState = HIGH;
            pirTracking = false;
            captureAndSavePhoto("PIR (Offline)", "Offline");
            lastCaptureTime = now;
          }
        }
      } else {
        pirTracking = false;
        if (lastPirState == HIGH) {
          lastPirState = LOW;
        }
      }
      break;
    }

    case S5_PAUSED:
      break;
  }

  updateTFTDisplay();
}