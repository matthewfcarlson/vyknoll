# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project status

Vyknoll is being rebooted from scratch. The original OwnTone/turntable firmware, the Emscripten simulator and all vendored libraries were deleted (they remain in git history before the "Remove OwnTone design" commit). `documents/planning.md` is the source of truth for the design:

- Hardware: Makerfabs MaTouch ESP32-S3 4" (480x480, ST7701 RGB panel, capacitive touch) with a PN532 NFC reader over I2C.
- Flow: the ESP32 reads an NFC tag UID and plays music via airplay.

Code layout:

- `firmware/components/airplay_sender/`: portable C AirPlay 2 sender (transient pairing with SRP-3072, HAP-encrypted RTSP, NTP timing, realtime PCM stream type 0x60, ChaCha20-Poly1305 audio). It follows pyatv's RAOP-over-AirPlay-2 path. Single threaded: `ap_sender_write` paces audio in real time and services the timing, control and event sockets while it waits. Only POSIX sockets and mbedTLS, so the same sources build for ESP-IDF and the host. Groups (`ap_group_*`): several receivers on one shared timeline (same start time and packets; each receiver syncs to our NTP clock), one select loop for all, and `ap_group_join` adds a receiver to a playing group at the current packet. A failed member is dropped and the rest keep playing.
- `firmware/components/audio_decode/`: MP3/FLAC/WAV to 44.1 kHz stereo s16 (vendored dr_libs, linear resampler). `audio_file_open_io` decodes from any forward-only byte source. `audio_file_meta` gives title/artist/album from ID3v2 or Vorbis comments (fuzzed under ASan on the host). Decoder state goes in internal RAM: in PSRAM it competes with the display scanout and FLAC drops from 12x to about 1.4x realtime.
- `tools/host_sender/`: macOS/Linux build of both components (mbedTLS taken from the PlatformIO ESP-IDF package) with an `ap_send` driver. Use it to test protocol changes against a real HomePod without flashing. `AP_DEBUG=1` logs RTSP traffic; `AP_DUMP=<dir>` writes request bodies; `ap_send --srp ...` prints SRP values for comparison with srptools; `--decode` / `--decode-fwd` decode a file to raw PCM (the second through a forward-only source, as HTTP does).
- `firmware/src/` (the app):
  - `main.cpp`: NVS, settings, display, SD, Wi-Fi, then the modules below. Wi-Fi is set with `pio run -t menuconfig` (Vyknoll menu) and ends up in the gitignored `sdkconfig.matouch-s3-4in`. Nothing plays at boot.
  - `receivers`: mDNS browse for `_airplay._tcp`; marks speakers that need pairing (flags/sf bits 0x8, 0x200, or act=2) as not playable.
  - `player`: task on core 1. Plays a directory, file, album URL or track URL to one or more rooms (up to 6, in sync) as one continuous stream; rooms connect in background tasks (3 at a time) and join a playing group without interrupting it (skip/pause flush the receiver). Sends now-playing text and progress to the receiver (`ap_sender_set_metadata`/`_progress`; HomePods answer 200). The next track is opened by a background task while the current one plays (an HTTP open with large cover art takes seconds); internal RAM bottoms out around 47 KB free with two decoders open.
  - Sender pacing: if the caller stalls for less than the receiver's 1.5 s buffer, `ap_sender_write` catches up by sending fast; beyond that it moves the RTP clock ahead (a gap rather than lost audio). Sends never wait for the Wi-Fi driver: a packet refused with ENOMEM (its transmit queue is full) stays in a per-member queue (backlog entries, 128 packets = 1 s, oldest dropped beyond that) and is retried every 2 ms while the sockets keep being served; resends go through the same queue. The 10 s stats line shows `late`, `full`, `queue max`, `dropped`, resends `sent`/`failed` and `max stall`. `build/host_sender/ap_sender_test` fakes ENOMEM bursts on loopback to check this.
  - `http_stream`: a download task fills a 256 KB PSRAM buffer ahead of the decoder (about 1 MB/s with the larger TCP window in `sdkconfig.defaults`; the 5.7 KB default gave 400 KB/s). Albums are a directory listing (nginx autoindex, `python3 -m http.server`) or an .m3u playlist.
  - `storage`: SD card over SPI at `/sdcard` (shares SCK/MOSI with the LCD init bus).
  - `plex`: the music source. Albums are `plex:<ratingKey>` references (what a tag stores); tracks are the server's file URLs, fetched with the token as an `X-Plex-Token` header (never in URLs or logs). Server URL and token are menuconfig settings in the gitignored sdkconfig. Plex drops long downloads now and then; `http_stream` resumes them with a Range request. The answers for the library, recent albums and each album played are saved in `/sdcard/vyknoll/plex/`; when the server cannot be reached they are used instead, so cached albums play with teak off (console `plex off` simulates that). `prefill`: while idle, downloads tagged albums and the `VYKNOLL_PREFILL_RECENT` (40) most recently added albums onto the card until it is 80% full; it waits while audio streams, and a played album always goes first. What goes on the card is a menuconfig choice (`VYKNOLL_CACHE_*`): by default FLAC above 1411 kbps (hi-res) is fetched through Plex's transcoder as 44.1 kHz FLAC (still 24-bit: Plex ignores a bit-depth limit), which halves its size and cuts decode time from about 4.3 ms to 0.9 ms per 8 ms packet; the alternative converts everything that is not MP3 to MP3 320. Converted files carry no length, so the player takes it from Plex. Transcoded downloads cannot resume: an interrupted one starts over. The player logs decode timing every 10 s ("decode: ..."). The cache evicts least recently used tracks on demand (keeping 512 MB free) and, when idle, from 90% down to 80% full.
  - `nfc` (PN532 over I2C, address 0x24), `settings` (NVS: room, volume, tag table), `app` (tag placed: look up album, play in the saved room).
  - `display` (ST7701 3-wire init, RGB panel, LVGL 9 direct mode, GT911 touch; LVGL allocates from PSRAM) and `ui` (now playing, room picker).
  - `console`: line console on the native USB port. `help` lists commands: scan, play, stop, pause, next, prev, vol, room, albums, album, tags, learn, tap, bench, heap.
- `board.h` has the pin map from Makerfabs' kit (`ESP32-S3-Parallel-TFT-with-Touch-4inch/kit`).
- Config: `firmware/sdkconfig.defaults` (PSRAM, mbedTLS ChaChaPoly/HKDF, sockets, LVGL, RGB panel) and `firmware/partitions.csv` (dual-slot OTA, rollback enabled). After changing `sdkconfig.defaults`, delete `sdkconfig.matouch-s3-4in` so it is regenerated. That also erases the Wi-Fi credentials set in menuconfig, so re-enter them afterwards.
- Adding a source file to a component: PlatformIO keeps its CMake configuration, so `touch CMakeLists.txt` (or the component's) before `pio run`, or the link fails with undefined references.
- `.github/workflows/build.yml`: CI build of the firmware and the host tool. Releases/OTA are planned along the lines of `~/git/eink_pictureframe`'s tag-triggered, signed `release-firmware.yml`.

Verified on hardware (2026-12-06): the host sender completes 120 s sessions at about 4% CPU with no retransmits. On the board, SRP takes about 450 ms and a session is up about 1 s after the request; a 3-track MP3/FLAC/WAV album streamed over HTTP played on OfficePod with track changes. The GT911 answers at 0x5D. The display works (board silkscreen "ESP32-S3 Parallel TFT with Touch 4.0\" ST7701 v1.2", panel FPC-ZZW395WHS-7): the backlight is always on (R28 not fitted, so IO44 cannot switch it; IO44 goes to the CP2104 TXD, so never drive it); the panel's reset is tied to EN, so a reset over native USB keeps whatever the panel was last set up with (test init changes after `lcdcmd 01`, a software reset). Console `lcdtest` draws colour bars, `lcd` prints frames/s. The laptop camera can photograph the screen: `ffmpeg -f avfoundation -pixel_format nv12 -framerate 30 -video_size 1280x720 -i "0:none" -vf "select=gte(n\,30)" -frames:v 1 cam.jpg`. The board has two USB-C ports: flashing, logs and the console use the native USB port (`/dev/cu.usbmodem*`). Use a data-capable cable: a charge-only cable shows no USB device at all. Speakers (2026-12-07): OfficePod (HomePod mini 2) and BedPod (mini 1) take a 40 s stream with 0-11 resend requests; MediaPod (mini 1, pings 100-330 ms) re-requests about 60% of packets 6-11 s late from the board and the Mac alike, so it is a poor room for judging sound quality. Not yet seen on hardware: the SD card (mount times out without a card) and the PN532 (not connected).

`documents/architecture.md` is the design for the layers above the player (library, SD cache, downloads); read it before changing how tracks are fetched or stored. `documents/references.md` lists external projects (notably an ESP32 AirPlay 2 receiver) to consult for protocol and code ideas.

## Commands

```
pio run                # build (env: matouch-s3-4in)
pio run -t upload      # flash
pio device monitor     # serial, 115200
pio run -t menuconfig  # Wi-Fi credentials

cmake -S tools/host_sender -B build/host_sender && cmake --build build/host_sender
build/host_sender/ap_send <receiver-ip> [seconds] [volume%] [file.mp3|.flac|.wav|.raw]
```

The Makerfabs board settings (16MB flash, octal PSRAM, QIO flash) were verified on hardware on 2026-12-06: GD flash in QIO mode, and 8 MB PSRAM detected. `pio` lives at `~/.platformio/penv/bin/pio` if it is not on PATH.
