# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project status

Vyknoll is being rebooted from scratch. The original OwnTone/turntable firmware, the Emscripten simulator and all vendored libraries were deleted (they remain in git history before the "Remove OwnTone design" commit). `documents/planning.md` is the source of truth for the design:

- Hardware: Makerfabs MaTouch ESP32-S3 4" (480x480, ST7701 RGB panel, capacitive touch) with a PN532 NFC reader over I2C.
- Flow: the ESP32 reads an NFC tag UID and plays music via airplay.

Code layout:

- `firmware/components/airplay_sender/`: portable C AirPlay 2 sender (transient pairing with SRP-3072, HAP-encrypted RTSP, NTP timing, realtime PCM stream type 0x60, ChaCha20-Poly1305 audio). It follows pyatv's RAOP-over-AirPlay-2 path. Single threaded: `ap_sender_write` paces audio in real time and services the timing, control and event sockets while it waits. Only POSIX sockets and mbedTLS, so the same sources build for ESP-IDF and the host.
- `tools/host_sender/`: macOS/Linux build of that component (mbedTLS taken from the PlatformIO ESP-IDF package) with an `ap_send` driver. Use it to test protocol changes against a real HomePod without flashing. `AP_DEBUG=1` logs RTSP traffic; `AP_DUMP=<dir>` writes request bodies; `ap_send --srp ...` prints SRP values for comparison with srptools.
- `firmware/src/main.cpp`: spike app. Joins Wi-Fi and plays a 3 s tone to `CONFIG_VYKNOLL_TEST_RECEIVER_IP`. Wi-Fi and receiver are set with `pio run -t menuconfig` (Vyknoll menu) and end up in the gitignored `sdkconfig.matouch-s3-4in`.
- Config: `firmware/sdkconfig.defaults` (PSRAM, mbedTLS ChaChaPoly/HKDF, sockets) and `firmware/partitions.csv` (dual-slot OTA, rollback enabled). After changing `sdkconfig.defaults`, delete `sdkconfig.matouch-s3-4in` so it is regenerated. That also erases the Wi-Fi credentials set in menuconfig, so re-enter them afterwards.

Against a real HomePod (2026-12-06), the host sender completes the full session (pair, SETUP, RECORD, 120 s of streaming at about 4% CPU, TEARDOWN) with no retransmit requests. On the MaTouch board, the spike played the tone on the HomePod (confirmed by ear). SRP takes about 450 ms on the S3, and a tag-to-audio session takes about 1 s after Wi-Fi is up. The board has two USB-C ports. Flashing works over the native USB port (`/dev/cu.usbmodem*`), and logs are mirrored there too. Use a data-capable cable: a charge-only cable shows no USB device at all. Leave `CONFIG_VYKNOLL_TEST_RECEIVER_IP` empty to keep the board silent: the tone plays on every reset, and flashing or opening the serial monitor resets it. Not built yet: mDNS discovery, NAS/SD playback, NFC, UI.

`documents/references.md` lists external projects (notably an ESP32 AirPlay 2 receiver) to consult for protocol and code ideas.

## Commands

```
pio run                # build (env: matouch-s3-4in)
pio run -t upload      # flash
pio device monitor     # serial, 115200
pio run -t menuconfig  # Wi-Fi credentials, test receiver IP

cmake -S tools/host_sender -B build/host_sender && cmake --build build/host_sender
build/host_sender/ap_send <receiver-ip> [seconds] [volume%] [file.raw]
```

The Makerfabs board settings (16MB flash, octal PSRAM, QIO flash) were verified on hardware on 2026-12-06: GD flash in QIO mode, and 8 MB PSRAM detected. `pio` lives at `~/.platformio/penv/bin/pio` if it is not on PATH.
