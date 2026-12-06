# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project status

Vyknoll is being rebooted from scratch. The original OwnTone/turntable firmware, the Emscripten simulator and all vendored libraries were deleted (they remain in git history before the "Remove OwnTone design" commit). `documents/planning.md` is the source of truth for the design:

- Hardware: Makerfabs MaTouch ESP32-S3 4" (480x480, ST7701 RGB panel, capacitive touch) with a PN532 NFC reader over I2C.
- Flow: the ESP32 reads an NFC tag UID and calls Home Assistant's `POST /api/tag/scanned`. HA automations then start playback through Music Assistant. Tag-to-album mappings live only in HA.
- The device keeps a "current room" mapped to an HA `media_player` entity, mirrored in the `input_select.vyknoll_room` helper.
- Stack: Arduino/PlatformIO, LVGL, LovyanGFX, ArduinoJson. REST first, WebSocket later.
- No album art on screen and no web simulator.

The code is currently only a skeleton: `firmware/src/main.cpp` is an empty `setup()`/`loop()`. The planning doc's proposed file layout (`ha_client`, `nfc_reader`, `ui/`, `config`) has not been created.

## Commands

```
pio run                # build (env: matouch-s3-4in)
pio run -t upload      # flash
pio device monitor     # serial, 115200
```

`platformio.ini` is a first-pass config for the board. It has not been built or flashed, and the board definition, PSRAM and flash settings still need checking against the Makerfabs example repo.
