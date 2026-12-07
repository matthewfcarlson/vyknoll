# Vyknoll Reboot — Project Planning Document

*Date: March 2026*

## 1. Vision

Vyknoll is a **physical music player** that brings back the tactile joy of picking a record. Small 7" vinyl-shaped discs — each printed with album art and fitted with an NFC sticker — act as the "records." Place one on the device, and it triggers music playback on your HomePods.

The 4" touchscreen ESP32 display serves as the control surface — pick which room to play in, see the current track title, adjust volume, and manage the device's setup. The album art lives on the physical disc, not the screen. No apps, no phone, no scrolling. **One touch, music plays.**

### Core Experience

1. Walk up to the Vyknoll device
2. Pick a mini record from your collection (each one has an NFC sticker on it)
3. Place it on/near the device's NFC reader
4. Music starts playing on your selected HomePod(s)
5. Use the touchscreen to switch rooms, adjust volume, or skip tracks

### Who Is It For?

Anyone in the household who wants to play music without fumbling with a phone. Kids who can't navigate Spotify. Guests who don't have your WiFi password. You, when you just want to *put on a record*.

---

## 2. Architecture Overview

### Key Architectural Decisions

See [architecture.md](architecture.md): layers (app, library, cache, player, AirPlay sender), the SD card cache of encoded files, download scheduling and failure behaviour.

---

## 3. Hardware

### ESP32 Display Module

**Board:** [Makerfabs MaTouch ESP32-S3 Parallel TFT with Touch 4.0"](https://www.makerfabs.com/esp32-s3-parallel-tft-with-touch-4-inch.html)

| Spec | Detail |
|------|--------|
| **Display** | 4" IPS, 480×480, RGB565 parallel interface, >80 FPS |
| **Display driver** | ST7701 (3-wire SPI init + RGB parallel data) |
| **Touch** | 5-point capacitive touch |
| **MCU** | ESP32-S3 (dual-core LX7, up to 240 MHz) |
| **Memory** | OPI PSRAM, 16MB flash |
| **Storage** | MicroSD card slot (onboard 16GB SD) |
| **Connectivity** | WiFi + Bluetooth 5.0 |
| **Connectors** | 2× Mabee/Grove (I2C + GPIO), speaker out, LiPo battery socket |
| **Power** | USB-C 5V |
| **Extras** | Built-in speaker output (3Ω 4W), LiPo charger |

**NFC connection:** PN532 connects via one of the onboard Mabee/Grove I2C connectors — no soldering or custom wiring needed.

**Display driver note:** ST7701 uses a 3-wire SPI bus for initialization commands, then switches to RGB parallel for pixel data. LovyanGFX has ST7701 support. The [Makerfabs GitHub repo](https://github.com/Makerfabs/ESP32-S3-Parallel-TFT-with-Touch-4inch) has example pin configs and driver setup code.

### NFC Reader

Options (in order of recommendation):
1. **PN532** — Most common, well-supported, SPI/I2C/UART. Reads most NFC tag types.
2. **RC522** — Cheaper, SPI only, MIFARE-focused. Less flexible but adequate for UID reading.

**Recommendation:** PN532 via I2C, connected to a Mabee/Grove port on the MaTouch board. Plug-and-play.

### NFC Tags

- **NTAG213** or **NTAG215** stickers — cheap, widely available, reliable
- Only the UID is needed, so even the smallest/cheapest tags work
- Stick them on 7" mini vinyl disc cutouts (cardboard, acrylic, 3D printed, etc.)

---

## 4. Framework & Development Approach

### Recommendation: Arduino/PlatformIO + LVGL

After considering the project requirements, **Arduino/PlatformIO with LVGL** is the recommended approach over ESPHome.

**Why not ESPHome?**
ESPHome is excellent for simple HA devices, but this project has a rich, interactive touch UI with multiple screens (room picker, playback controls, settings). ESPHome's LVGL support works but complex multi-screen UIs in YAML become unwieldy. You lose the ability to write clean, structured C++ logic for UI state management.

**Why Arduino/PlatformIO + LVGL?**
- **LVGL** is a mature, full-featured UI toolkit designed for embedded displays. It handles touchscreens, animations, and complex layouts natively.
- **Full C++ control** for the UI state machine, HTTP communication, and NFC handling.
- **SquareLine Studio** (optional) can be used to visually design the LVGL UI and export C code.
- **PlatformIO** provides solid build, dependency management, and multi-environment support (including a native test target).
- Builds on your existing experience with the original Vyknoll codebase.

**Key Libraries:**
| Library | Purpose |
|---------|---------|
| LVGL | Touch UI framework |
| LovyanGFX | Display driver (ST7701 support, RGB parallel) |
| ArduinoJson | JSON parsing for HA REST API |
| PN532 (Adafruit or similar) | NFC tag reading |
| WiFiManager or custom | WiFi provisioning |
| HTTPClient (built-in) | REST API calls to HA |
| WebSocketsClient | Future: real-time HA state |

### Alternative Considered: ESPHome + LVGL

If you want faster iteration and less C++ code, ESPHome is viable. It provides native HA integration, built-in NFC support, and LVGL display support. The tradeoff is less flexibility for complex UI flows and custom logic. This could be revisited if the Arduino approach proves too heavy.

---

## 5. MVP (Minimum Viable Product)

TBD