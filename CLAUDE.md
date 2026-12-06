# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project status: mid-reboot

Vyknoll is an ESP32 "vinyl" music player: a physical object with an NFC/RFID tag triggers playback. There are two diverging designs in the repo, so check which one you're touching:

- **Existing code (`firmware/`)** is the original design: a turntable-style state machine (power switch, needle switch, spinning record) that drives **OwnTone** over HTTP. Hardware targets are LilyGO T-Display S3 boards.
- **`documents/planning.md` (March 2026)** is the reboot plan. It switches to a Makerfabs MaTouch ESP32-S3 4" touchscreen, a PN532 NFC reader, **Home Assistant + Music Assistant** over REST (`POST /api/tag/scanned`), and LVGL. It also drops the Emscripten simulator. None of this is implemented yet.

`README.md` still describes the OwnTone/simulator design. `documents/statemachine.md` has the mermaid diagram of the current state machine.

## Build / test commands (PlatformIO)

`platformio.ini` is at the repo root and remaps all dirs into `firmware/` (`src_dir=firmware/src`, `lib_dir=firmware/lib`, `test_dir=firmware/test`, `build_dir=firmware/build`, plus custom `platforms_dir`/`packages_dir`).

```
pio run -e lilygo-t-displays3            # build firmware (T-Display S3)
pio run -e lilygo-t-displays3 -t upload  # flash (port /dev/cu.usbmodem*)
pio device monitor -e lilygo-t-displays3 # serial monitor, 115200
pio run -e lilygo-t-displays3-long       # T-Display-Long variant
pio test -e nativetest                   # host-side Unity tests
pio test -e nativetest -f "native/test_wifi_setup"   # single test
pio run -e nativeweb                     # Emscripten/WASM simulator build
```

- `-Werror` is on for all environments, so warnings break the build.
- `test_ignore = native/*` on the ESP32 envs, so native tests only run under `nativetest`.
- `nativetest` compiles only `firmware/src/native.cpp` (a stub `main()`). It exists because PlatformIO can't disable a platform. `firmware/test/native/test_wifi_setup.cpp` is still template code (it references an undefined `MyService`) and likely doesn't compile yet.
- There is no lint configuration.

## Architecture

The core logic is platform-independent and lives in the `Vyknoll` library. Each platform supplies a HAL.

- **`firmware/lib/Vyknoll/`** has the platform-independent logic.
  - `include/vyknoll.h` defines the `vyknoll_states_t` enum, the persisted config struct (magic `"Vyknoll!"`), and `StateMachineSetup/Tick/GetState`.
  - `src/StateMachine.cpp` is the main loop. It calls the HAL, parses OwnTone JSON with ArduinoJson, and uses the helper headers `periodic_task.hpp`, `synced_property.hpp`, `timeout.hpp` and `magic_enum.hpp` (vendored).
  - `synced_property.hpp` is in flux. `StateMachine.cpp` has a large TODO block and commented-out code about redesigning synced properties (client/server debounce, timestamps).
- **`include/vyknoll_hal.h`** is the contract. It declares the functions every platform must implement: LCD drawing, power/needle switches, turntable speed, NFC tag read, WiFi, persisted config, and async `GetRequest`/`PutRequest`/`PostRequest` with callbacks.
- **`firmware/src/`** has one HAL per platform, selected by the `build_src_filter` in each env.
  - `esp32_hal.cpp` is the real hardware. It uses `s3_pins_config.h` or `s3long_pins_config.h`.
  - `emscripten_hal.cpp`, `emscripten_webgl.*` and `library.js` are the browser simulator HAL. `firmware/platforms/emscripten/` is a custom PlatformIO platform. `lib/Vyknoll/vyknoll.html` is its page.
  - `native.cpp` is the test stub.
  - `main.cpp` is just `HALSetup(); StateMachineSetup();` then `StateMachineTick()` in `loop()`.
- **`firmware/lib/`** also holds vendored third-party libraries (GFX Library for Arduino, TFT_eSPI, lvgl configs, OneButton, SensorLib, XPowersLib, fetch). The ESP32 env uses `lib_ignore` to exclude several of them. Don't edit them.
- **`manager/manager.py`** is an untracked, early scratch script that loads a `settings.json` (ip_address, port, password).

## Gotchas

- The `*.pio` and `firmware/build` directories are build output, and `.pio` is gitignored.
- When adding a state, update the `vyknoll_states_t` enum, `StateMachine.cpp`, and `documents/statemachine.md`.
- `lilygo-t-displays3-long` has `extends = env:esp32`, which doesn't exist (the section is `[esp32]`). Expect to fix it if that env errors.
