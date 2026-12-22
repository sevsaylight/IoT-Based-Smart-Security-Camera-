# IoT-Based Smart Security Camera

A low-voltage Wi-Fi security camera built with an **ESP32-S3-CAM (N16R8)** board. When the PIR sensor detects motion, the camera takes a photo, saves it to a microSD card, shows a small preview on a TFT screen, and sends it to a password-protected web dashboard.


## Features

- **Motion-Triggered Capture:** Uses an HC-SR501 PIR sensor with a 150 ms software debounce filter (`PIR_CONFIRM_MS`) to reduce false triggers.
- **6-State FSM:** Runs with clear non-blocking states (`S0` to `S5`) using `millis()` instead of blocking loops.
- **Local microSD Storage:** Saves SVGA (`800×600`) JPEG photos to a FAT32 microSD card and keeps the latest photo in PSRAM for fast loading.
- **Date & Time Filenames:** Uses NTP time (Turkey, UTC+3) to name files like `2026-12-23_14-30-05.jpg`. If Wi-Fi is offline, it uses `capture_0001.jpg`, `capture_0002.jpg`, etc.
- **Onboard TFT Screen:** Shows system status, live clock, Wi-Fi icon, IP address, photo count, free SD space, and a `100×75` preview of the last photo.
- **No Camera/Display Conflict:** Drives the ST7735 display with 5-pin software SPI to avoid conflicts with the OV2640 camera GDMA bus.
- **Password-Protected Web Dashboard:** View live stream, take manual photos, pause/resume monitoring, reboot, browse the gallery, download, and delete photos.
- **Offline Recovery:** Keeps saving photos to the microSD card if Wi-Fi drops, and retries reconnecting every 10 seconds.
- **Safe Credentials:** Wi-Fi and web login details stay in a local `secrets.h` file that is ignored by Git via `.gitignore`.
- **RF Noise Reduction:** Lowers Wi-Fi TX power to `11 dBm` to help stop false PIR triggers.

## Hardware Needed

| Quantity | Component | Notes |

ESP32-S3-CAM (N16R8) | With OV2640 camera and onboard microSD slot (8 MB Octal PSRAM) |
HC-SR501 PIR Sensor | Infrared motion detector |
1.8" ST7735 TFT Display | 128×160, SPI (v1.1) |
Status LED + 330 Ω Resistor | 220–330 Ω works |
microSD Card | Formatted as **FAT32** |
Plus a 5 V USB power cable |


### External Wiring

| Component | Module Pin | ESP32-S3 Pin | Notes |
| **HC-SR501 PIR** | OUT | GPIO 14 | `INPUT_PULLDOWN` |
| **Status LED** | Anode (+) | GPIO 21 | Through 220–330 Ω resistor to GND |
| **ST7735 TFT** | SCK / CLK | GPIO 1 | Software SPI clock |
| **ST7735 TFT** | MOSI / SDA / DIN | GPIO 47 | Software SPI data |
| **ST7735 TFT** | CS / SS | GPIO 41 | Chip select |
| **ST7735 TFT** | DC / A0 / RS | GPIO 2 | Data / command |
| **ST7735 TFT** | RST / RESET | GPIO 42 | Hardware reset |

> **Power Note:** Connect all grounds (GND) together. Check the `VCC` and `LED/BL` pins on your specific ST7735 module and HC-SR501 board before powering on. All logic signals use 3.3 V.

### Onboard & Reserved Pins (No External Wiring Needed)

- **microSD Card (1-bit SDIO):** `SD_CLK` = GPIO 39, `SD_CMD` = GPIO 38, `SD_D0` = GPIO 40
- **OV2640 Camera (DVP):** `XCLK` = 15, `SIOD` = 4, `SIOC` = 5, `VSYNC` = 6, `HREF` = 7, `PCLK` = 13, `Y9–Y2` = 16, 17, 18, 12, 10, 8, 9, 11 (`PWDN` and `RESET` not connected)
- **Reserved:** GPIOs **33–37** are used internally by the Octal PSRAM. Do not connect anything to them.



## System States (FSM)

| State | What It Does | Status LED | TFT Banner |

`S0_INIT_WARMUP` | Waits 15 s for the PIR sensor to stabilize after boot | Fast blink (200 ms) | Orange: `PIR WARM-UP (15s)` |
`S1_IDLE_MONITORING` | Watches GPIO 14; needs 150 ms HIGH to trigger | Solid ON | Green: `ACTIVE - MONITORING` |
`S2_CAPTURE_SAVE` | Captures fresh SVGA JPEG, saves to SD & PSRAM, updates preview | Short double flash | Red: `MOTION! CAPTURING` |
`S3_COOLDOWN` | Waits cooldown (`2500 ms`) and PIR `LOW` before arming again | Slow blink (500 ms) | Blue: `COOLDOWN ACTIVE` |
`S4_FAULT_OFFLINE` | Wi-Fi lost; retries every 10 s and keeps saving to SD card | Double-pulse (1 s) | Dark Red: `OFFLINE (NO WI-FI)` |
`S5_PAUSED` | Manual standby mode from the web page | OFF | Gray: `SYSTEM PAUSED` |

*While live streaming is open, PIR triggers are paused and the LED blinks fast (120 ms).*



## Required Libraries & Arduino IDE Setup

**Built-in (comes with ESP32 board package):**
- `esp_camera.h`, `img_converters.h`, `WiFi.h`, `WebServer.h`, `FS.h`, `SD_MMC.h`, `time.h`

**Install from Arduino Library Manager:**
- `Adafruit GFX Library`
- `Adafruit ST7735 and ST7789 Library`

**Arduino IDE Board Settings (for ESP32-S3 N16R8):**
- **Board:** ESP32S3 Dev Module
- **PSRAM:** **OPI PSRAM** *(important! Without PSRAM enabled, the camera drops from SVGA to VGA)*
- **Flash Size:** 16MB (if available for your board)
- **Serial Monitor Baud Rate:** `115200`



## How to Run

1. **Wire the hardware** according to the pin table above. Always unplug USB power before changing wires.
2. **Insert a FAT32 microSD card** into the onboard slot.
3. **Create `secrets.h`** in the same folder as `projekoduuu.ino`:
   ```cpp
   #pragma once

   const char* WIFI_SSID     = "YOUR_WIFI_NAME";
   const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

   // Web interface HTTP Basic Auth login
   const char* WEB_USER      = "admin";
   const char* WEB_PASS      = "YOUR_STRONG_PASSWORD";
   ```
4. **Make sure `.gitignore` protects your secrets:**
   ```gitignore
   secrets.h
   build/
   .DS_Store
   Thumbs.db
   ```
5. **Upload `projekoduuu.ino`** to the ESP32-S3 board using Arduino IDE.
6. **Open Serial Monitor** at `115200` baud. Wait **15 seconds** for PIR warm-up until the TFT turns green (`ACTIVE - MONITORING`).
7. **Open the printed IP address** (e.g., `http://192.168.1.xxx`) in a browser on the same Wi-Fi network and enter your `WEB_USER` and `WEB_PASS`.



## Web Dashboard Endpoints

All endpoints require HTTP Basic Authentication (`checkAuth()`). File routes also check paths with `isValidJpgPath()` to block directory traversal (`..`).

| Endpoint | Response | Description |
| :--- | :--- | :--- |
| `/` | HTML | Loads the web dashboard from `PROGMEM` |
| `/status` | JSON | System state, Wi-Fi RSSI, IP, SD space, uptime, NTP status, last photo |
| `/frame` & `/stream_stop` | JPEG / JSON | Live camera stream (auto-stops after 5 s if tab closes) |
| `/latest.jpg` & `/photo` | JPEG | Latest PSRAM photo or SD card photo (`?dl=1` to download) |
| `/api/gallery` | JSON | List of saved SD card photos (newest first) |
| `/capture` | JSON | Takes a manual photo |
| `/toggle` | JSON | Pauses or resumes PIR monitoring |
| `/reboot` | JSON | Restarts the ESP32-S3 |
| `/delete` & `/delete_all` | JSON | Deletes one validated photo or all photos |



## Testing Checklist

| Test | What to Check | Expected Result |
| **Motion Capture** | Wait 15 s warm-up, then wave a hand in front of the PIR sensor | Serial logs `[SAVED]` and `[EVENT]`; TFT preview updates; photo appears on web dashboard |
| **Wi-Fi Outage** | Turn off Wi-Fi, trigger motion, then turn Wi-Fi back on | Enters `S4_FAULT_OFFLINE`, saves to SD card, then reconnects and re-syncs NTP |
| **Stream Timeout** | Start live stream, close browser tab without clicking Stop | After 5 s without requests, live stream stops and PIR monitoring resumes |
| **Security** | Open `/status` without password; try `/photo?name=../secret` while logged in | Returns `401 Unauthorized` and `403 Forbidden` |



## Troubleshooting

- **TFT stays white:** Check jumper wires (`SCK`, `MOSI`, `CS`, `DC`, `RST`) and unplug/replug USB power for a full restart. Because this display has no `MISO` pin, the ESP32 cannot detect loose wires in Serial logs.
- **TFT screen is upside down:** Change `tft.setRotation(3)` to `tft.setRotation(1)` in `initTFT()`.
- **SD card not detected:** Make sure the card is formatted as **FAT32** and seated firmly.
- **PSRAM warning in Serial Monitor:** Select **Tools → PSRAM → OPI PSRAM** in Arduino IDE and re-upload.



## Security Note

Never upload your real `secrets.h` file to a public GitHub repository. Only keep placeholder values (or a `secrets.h.example` template) in version control.
