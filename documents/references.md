# References

External projects and docs worth consulting. Check the license before copying any code.

## esp32-airplay2-surround

- URL: https://github.com/Kristian8606/esp32-airplay2-surround
- Reviewed at commit `5fa908de` (2026-12-06).
- License: Apache 2.0 for the rewritten code. Not covered: `components/ap2_core/src/fairplay/fairplay_tables.c` (do not copy; we should not need FairPlay) and the FDK AAC library.
- Origin: fork-and-rewrite of `rbouteiller/airplay-esp32`. Early history of that code is non-commercial licensed, so only take code from the current tree.
- ESP-IDF based, runs on ESP32-S3 and P4.

**Role: AirPlay 2 receiver (a speaker), not a sender.** Vyknoll must send to HomePods, so the protocol flow is mirrored. The pieces below are still useful building blocks.

| Area | Path | Notes for Vyknoll |
|---|---|---|
| SRP, HAP pair-setup / pair-verify, TLV8, ChaCha20 framing | `components/ap2_core/src/hap/` | Server role. Sender needs the SRP client role for transient pairing with a HomePod. |
| Binary plist build/parse | `components/ap2_core/src/plist/` | Used in AirPlay 2 SETUP messages. |
| RTSP framing and messages | `components/ap2_core/src/rtsp/`, `docs/rtsp-spec.md` | Parsing and building carry over; we need the client side. |
| mDNS advertisement | `components/ap2_core/src/mdns/`, `docs/mdns-airplay-spec.md` | Needed if we also appear as a HomeKit speaker (see below). We also need mDNS browsing to discover HomePods. |
| PTP / Apple clock | `common/network/ptp_clock.*`, `components/apple_clock` | Timing for buffered audio. |
| Local file player | `main/strm_player*.c`, `docs/usb-player.md` | FLAC, ALAC, M4A, MP3 decode, tags, gapless. Source is USB there; ours is SD/NAS. |
| HomeKit / Apple Home | `README.md` ("Apple Home (HomeKit)"), `main/airplay_identity.c`, `main/homekit_reset.c` | How it shows up as a speaker in the Home app with artwork and controls. Relevant to the "show up as a source in HomeKit" goal. |
| Design docs | `docs/technical.md`, `docs/PORTING.md`, `docs/player-design.md` | ESP32-S3 CPU and memory numbers, porting notes. |

Not relevant: surround and multi-speaker sync (TSF), room calibration and EQ, amplifier drivers, USB sound card, radio.

## Other protocol references

- pyatv (RAOP/AirPlay sender in Python): https://github.com/postlund/pyatv. Best reference for the sender-side sequence (transient pairing, SETUP, RECORD, RTP). `firmware/components/airplay_sender` is a C port of `pyatv/protocols/raop/` (`stream_client.py`, `protocols/airplayv2.py`) plus `protocols/airplay/auth/hap_transient.py` and `auth/hap_srp.py`.
  - Verified against a HomePod (2026-12-06) with `atvremote -s <ip> --debug stream_file=x.wav`. Gotchas: `atvremote` 0.18 fails on Python 3.14 (use 3.12), and it needs `srptools==1.0.1` (2.0 changed the `SRPClientSession` constructor).
  - srptools is also the oracle for our SRP byte conventions (u and k hash padded values; salt, A, B, S, H(I) are hashed unpadded).
- Unofficial AirPlay 2 protocol notes: https://emanuelecozzi.net/docs/airplay2
- Upstream of the repo above: https://github.com/rbouteiller/airplay-esp32 (non-commercial license in early versions).
