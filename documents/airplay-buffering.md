# AirPlay 2 sender: how much buffering can we get?

Feasibility note, 2026-12-08. Research only: no code was changed, nothing was sent to a speaker.

The problem: with one or two HomePods, the ESP32-S3 Wi-Fi driver refuses sends in bursts (ENOMEM). Our per-member transmit queue overflows and drops packets. Resends arrive too late, the speaker conceals the gap (audible garble), and sometimes the session dies. Can we send further ahead to ride out these hiccups?

Short answer:

- **Realtime (type 96).** We found nothing in the protocol or the reference code that caps the lead. We already run 2.5 s ahead, which is more than our own `latencyMax` (2.0 s) and more than Apple's realtime sender (2.0 s), and HomePods play it. How far past 2.5 s a HomePod will hold packets is undocumented. It has to be measured, and the measurement is cheap (section 4).
- **Buffered (type 103).** In theory it is the real fix: TCP, a receiver buffer of megabytes, sending faster than realtime. In practice it means AAC (a HomePod lists no PCM and no 44.1/16 ALAC for buffered), very likely PTP instead of NTP, and no open-source sender has been shown doing it to a HomePod. That is weeks of work at high risk.
- **ALAC in realtime (ct=2).** This is what OwnTone sends to HomePods, and the HomePod mini lists it. On music it saves about 30% of the bytes, not 40-50%, and the packet count stays the same. It costs roughly 1 to 2 ms of CPU per 8 ms packet, encoded once per group.

Reference checkouts used (paths in the scratchpad are temporary, so URLs and commits are given):

| Project | URL | Commit |
|---|---|---|
| pyatv | https://github.com/postlund/pyatv | b277a4c (0.18.0) |
| shairport-sync | https://github.com/mikebrady/shairport-sync | 7ce90d8 |
| OwnTone | https://github.com/owntone/owntone-server | d4d2ea5 |
| esp32-airplay2-surround | https://github.com/Kristian8606/esp32-airplay2-surround | 5fa908d |

## 0. What Vyknoll does today

(As of 2026-12-08. Since 2026-12-13 the lead, the queue cap and the backlog size are per session and configurable; see section 5.)

All line numbers are in `firmware/components/airplay_sender/src/airplay_sender.c`.

- **Lead.** `LATENCY_FRAMES = 22050 + 2*44100` = 110250 frames = 2.5 s (lines 28-31). Each packet's RTP time is `head_ts - start_ts + LATENCY_FRAMES` (`rtptime`, 169-172). The sync packet says that RTP time `now - LATENCY_FRAMES` plays at the NTP time of `head_ts` (`send_sync`, 812-823, flags 0x0007). A packet therefore plays one lead after we make it. Commit c81de75 (2026-12-06) raised the lead from 1.5 s, which is pyatv's value, to 2.5 s. The 2026-12-07 speaker tests in CLAUDE.md came after that commit: OfficePod and BedPod took 40 s streams with 0-11 resend requests. So **HomePods already play a lead above the `latencyMax` we declare** without a resend storm.
- **SETUP** (555-576): `type` 0x60, `ct` 1, `audioFormat` 0x800, `spf` 352, `latencyMin` 11025, `latencyMax` 88200. This matches pyatv (`pyatv/protocols/raop/protocols/airplayv2.py:131-141`). The session SETUP declares `timingProtocol: "NTP"` (505-506).
- **Resend backlog.** `AP_SENDER_BACKLOG 320` packets = 2.5 s (36-38), indexed by `seq % 320`. Each entry is about 1450 bytes, so one room holds about 464 KB. `player.cpp:52` still says ~370 KB, and `MAX_ROOMS` is 6.
  - 65536 is not a multiple of 320, so the index jumps when the 16-bit sequence number wraps. The comment at lines 43-44 alludes to this.
- **Transmit queue.** `AP_SENDER_TXQ 128` packets = 1 s (45-47). When it is full, the oldest packet is dropped and the receiver has to ask for it again.
  - `max_behind` (1099) and `max_hold` (1123-1125) are both derived from `LATENCY_FRAMES`, so they scale with the lead.
  - `ap_group_drain` sends one lead of silence at the end (1436).
- **Wire rate.** A packet is 12 + 1408 + 16 + 8 = 1444 bytes, or 1472 bytes with UDP/IP headers. At 125.3 packets/s that is **1.48 Mbit/s per room** and 2.95 Mbit/s for two rooms, before resends and before a Plex download competes for the same airtime. Commit c81de75 measured the board's raw UDP send capacity at about 1 MB/s (8 Mbit/s).

## 1. Realtime mode: how far ahead can a sender run?

### What the protocol and the reference code say

- **`latencyMin` / `latencyMax` do not obviously bound the receiver's buffer.**
  - shairport-sync does not read either key from SETUP. A repo-wide grep finds no `latencyMin` or `latencyMax`.
  - In AirPlay 2 realtime, shairport takes the latency from the sync/anchor packet instead: `stream_specified_latency = frame_2 - frame_1` (`rtp.c:1756-1767`).
  - OwnTone copies our values with the comment "TODO how do these latencys work?" (`src/outputs/airplay.c:3147-3148`).
  - The HomePod is closed source, so how it treats these keys is unknown. Since a 2.5 s lead works with `latencyMax` 88200, `latencyMax` is at least not a hard cap at 2.0 s.
- **Apple's own realtime sender runs 2.0 s ahead.** shairport notes the anchor packet's latency is "Normally ... 77175" frames and adds an 11025 fudge: 88200 frames = 2.0 s (`rtp.c:1687-1688, 1762-1767`).
  - OwnTone's default `start_buffer_ms = 2250` exists "due to old Airplay device hardcoding" (`owntone.conf.in:67-71`, `src/conffile.c:79`).
  - Its comment says "some Airplay devices ignore the values we give and stick to 2.25 seconds" (`src/outputs.c:1350-1356`).
  - pyatv uses 1.5 s (`pyatv/protocols/raop/protocols/__init__.py:28`).
  - **Nobody in open source runs a realtime stream more than about 2.5 s ahead.** Vyknoll is already the outlier.
- **Third-party receivers' realtime buffers differ: about 8 s in shairport-sync, about 3 s in the ESP32 receiver.**
  - shairport-sync keeps a ring of `BUFFER_FRAMES` 1024 packets, about 8.2 s at 352 frames (`player.h:199`, `player.c:128`).
    - `player_put_packet` (`player.c:1482-1590`) has no check for packets that are too early. A packet more than 1024 sequence numbers ahead of the read pointer would overwrite unplayed audio.
    - The classic-AirPlay sync path rejects latencies over about 5.9 s (`rtp.c:433`), but that path is not the AirPlay 2 one.
  - The ESP32 receiver stages realtime audio in a ring of 128 x 1024 frames = 2.97 s (`speaker/main/audio/pcm_rtp_ring.h:19-21`).
    - Packets "more than one ring-span ahead" are not protected and can be evicted (`pcm_rtp_ring.c:204-211`).
    - It answers a realtime SETUP with `audioBufferSize` 0 and a playout latency of 11025 (`docs/rtsp-spec.md:321-324`).
  - So a receiver built against Apple's senders can plausibly hold about 3 s, and a lead of 4-8 s could be dropped or overwrite itself. **This could happen on a HomePod too, and only a test will tell.**
- **No reference shows the HomePod reporting a realtime buffer size.**
  - pyatv's HomePod-mini `/info` fixture has `supportedFormats` but no buffer or latency field (`pyatv/protocols/airplay/server_auth.py:430-500`). The ESP32 receiver's own `/info` has only `audioLatencies` (input and output latency per stream type) (`docs/rtsp-spec.md:236`).
  - In the receivers we read, the SETUP reply has `audioBufferSize` only for buffered streams. For realtime it is 0 or absent.
  - Capturing OfficePod's real `/info` and stream SETUP reply (`AP_DEBUG=1`) is step 0 of the experiment below.
  - One CLAUDE.md observation hints that the HomePod's view is longer than 2.5 s. MediaPod re-requests packets 6-11 s after they were sent, from the board and from the Mac alike. That is after their playout time, so either its resend logic ignores deadlines or its window is long. Neither reading tells us whether it would *play* early packets.

### Would 4-8 s work?

It is unknown. The risks, in order:

1. **The HomePod drops or overwrites packets more than about 3 s early.** You would hear garble or silence at the start, or see a burst of resend requests covering the oldest part of the lead. The clean 0-11 requests per 40 s at 2.5 s make it unlikely that 2.5 s already overflows the buffer.
   - A second failure mode would not show in resend counts: the HomePod might **clamp** the latency in the sync packet, as shairport's classic path does (`rtp.c:428-431`). It would then play on a different schedule than we declare. Only the start-delay and hold checks in section 4 catch that.
2. **Sender RAM.** The resend backlog has to cover the lead. At about 1450 bytes per packet, per room:

   | Lead | Backlog (power of two) | Per room | 6 rooms |
   |---|---|---|---|
   | 2.5 s (today) | 320 | 464 KB | 2.8 MB |
   | 4 s | 512 | 742 KB | 4.5 MB |
   | 8 s | 1024 | 1.48 MB | 8.9 MB |

   PSRAM is 8 MB and is shared with LVGL, the 256 KB HTTP buffer and the rest. 8 s for 6 rooms does not fit, and 4 s for 6 rooms is tight.

   The fix is one shared plaintext backlog per group: 1408 bytes x 1024 = 1.4 MB for 8 s, whatever the room count. A resend then re-encrypts the packet for the room that asked. ChaCha20-Poly1305 on 1.4 KB is a few tens of microseconds per resend.
   - `reset_stream` gives each member a random `rtpseq`, and each has its own nonce counter. So the shared backlog needs a group packet index, with each member mapping its sequence number to that index and keeping its counter and RTP time per entry or computing them from the offset.
3. **User experience.** Start, skip/flush and the end-of-track drain all wait one lead. 8 s from tapping a tag to hearing music is poor.
   - The remedy, if the HomePod tolerates it, is to decouple the anchor from the send head. Start with a short lead (1-2 s), then send at 1.25-2x realtime until the lead reaches its target.
   - The sync packet would then state the playback position from the clock, not `head_ts - LATENCY_FRAMES`.
   - The ESP32 project's own buffered sender works this way: a 2 s start on the S3, filled at up to 2x realtime to a lead of up to 20 s (`docs/player-design.md:212-223`, `main/strm_player.c:80-84`).
4. **A longer lead only helps with bursts.** It does not help if the average send rate is short. When the Wi-Fi delivers less than 1.48 Mbit/s per room on average over tens of seconds, any buffer eventually drains, and only fewer bytes help (ALAC, AAC, fewer rooms, no parallel download).
   - The 10 s stats line (`periodic`, 837-852) tells the two apart. In a burst, `queue max` reaches 128 and `dropped` is non-zero in some windows while most windows are clean. In a sustained shortfall, `full` and `dropped` are non-zero in every window and `queue max` stays at 128.

## 2. Buffered audio (type 103)

### How it works

- **SETUP.** The sender sends `type` 103 and `audioFormat` (one bit of the format table), plus `ct`, `spf`, `shk`, `sr` and `audioMode` as for realtime.
  - The receiver opens a **TCP** listener and replies with `dataPort`, `controlPort` 0, and `audioBufferSize` in bytes.
  - shairport-sync sends 8 MiB (`rtsp.c:2920-2962`, `rtsp.c:4236`). The ESP32 receiver sends 6 MiB (`common/audio/sound_engine.h:12`, `docs/rtsp-spec.md:325-330`). A HomePod's value would show up in its SETUP reply.
- **Framing.** Each packet is a 2-byte big-endian length (which includes itself), a 12-byte RTP header, the ChaCha20-Poly1305 payload (the AAD is RTP header bytes 4-11), a 16-byte tag, and the last 8 bytes of the nonce (`shairport-sync ap2_buffered_audio_processor.c:247-265, 314-335`).
  - The ESP32 repo's own type-103 sender builds the same frame (`main/strm_player.c:635-650`).
  - The encryption is the same as our realtime path. **No FairPlay is involved**: the key is `shk`, as today.
- **Timing.** There are no sync packets.
  - Playback is anchored by `SETRATEANCHORTIME`: a bplist with `rate`, `rtpTime`, `networkTimeSecs`, `networkTimeFrac`, `networkTimeTimelineID` and `networkTimeFlags` (`docs/rtsp-spec.md` "SETRATEANCHORTIME"). Rate 0 pauses.
  - Seeks and skips use `FLUSHBUFFERED` with `flushUntilSeq/TS` and an optional `flushFromSeq/TS`.
  - `networkTimeTimelineID` is a PTP clock identity. shairport's buffered reader waits for PTP timing before it does anything (`ap2_buffered_audio_processor.c:214`).
  - Groups use `SETPEERS` with the PTP peer addresses. OwnTone sends `SETPEERS` only when PTP is on (`src/outputs/airplay.c:3179-3186`).
  - **No source shows buffered audio working with `timingProtocol: NTP`. Plan on PTP.** That means a PTP master on the ESP32 (Announce, Sync and Follow_Up on UDP 319/320, answering Delay_Req), with `timingPeerInfo` in the session SETUP (OwnTone `airplay.c:3239-3272`).
  - OwnTone delegates PTP to a separate library (`src/ptpd.c` wraps libairptp). The ESP32 repo's PTP client (`components/apple_clock`) is about 780 lines of C. A small master is a similar size.
  - Note that the Elixir `airplay` package claims "HomePods require PTP" (https://hex.pm/packages/airplay/0.7.2/files/lib/air_play/v2/setup.ex). Vyknoll and pyatv contradict that for realtime, since both use NTP. It may still be true for buffered.
- **Receiver buffer.** It is megabytes. At 256 kbit/s AAC, 6-8 MiB is minutes of audio. The ESP32 speakers keep up to about 90 s (`docs/technical.md:217`). A buffered sender may run tens of seconds ahead. TCP replaces the resend logic, and a Wi-Fi gap only delays delivery instead of losing packets.

### Which codecs does a HomePod accept?

pyatv's fake HomePod `/info` (`pyatv/protocols/airplay/server_auth.py:462-480`, model `AudioAccessory5,1`, which is a HomePod mini) has these values. This is a fixture copied into pyatv, not a live reading from our speakers.

| Key | Value | Bits | Formats (OwnTone table, `airplay.c:3095-3131`) |
|---|---|---|---|
| `audioStream` (realtime) | 21235712 = 0x1440800 | 11, 18, 22, 24 | PCM 44.1/16/2, **ALAC 44.1/16/2**, AAC-LC 44.1, AAC-ELD 44.1 |
| `bufferStream` | 1649282121728 = 0x18000E00000 | 21, 22, 23, 39, 40 | ALAC 48/24/2, **AAC-LC 44.1**, AAC-LC 48, and 5.1/7.1 AAC |

So for buffered there is **no PCM and no 44.1/16 ALAC**. The only ALAC is 48 kHz/24-bit, which would need a 44.1-to-48 kHz resampler. It also inflates the stream: Apple-style 24-bit ALAC stores the low byte raw, which adds 0.77 Mbit/s for stereo (`esp32 main/strm_bench_alac_lite.c:10-11`). **For Vyknoll, buffered effectively means AAC-LC.**

- Espressif's `esp_audio_codec` AAC encoder is listed at 51.4 KB of memory and **12.9% CPU** on an ESP32-S3R8 for 48 kHz stereo at 90 kbit/s. Higher bitrates cost more. Source: https://github.com/espressif/esp-adf-libs/blob/master/esp_audio_codec/README.md.
- It is lossy, so FLAC and WAV files would lose their lossless path. HomePods get AAC 256k from Apple Music anyway.

### Does anyone do this to a HomePod?

No open-source sender has been found that does it.

- OwnTone is realtime only: `AIRPLAY_RTP_PAYLOADTYPE 0x60`, with the comment "0x60 Real Time Audio, 0x67 Buffered" (`src/outputs/airplay.c:87-88`).
- pyatv is realtime PCM only.
- The type-103 code in shairport-sync, goplay2, openairplay and the ESP32 project is on the **receiver** side.
- The ESP32 project's sender only sends type 103 to its own speakers.
- Whether a HomePod accepts type 103 from a transient-paired (PIN 3939) third-party sender is unknown.

### Pitfalls

- A PTP master on an ESP32 over Wi-Fi uses software timestamps. Clock quality matters for multi-room sync. As an example of how sensitive this is, the ESP32 project saw a line 5 ms off when an iPhone relayed a HomePod master (`docs/technical.md:86-90`). That is a different setup from ours, not a measurement of ESP32 timestamps.
- On a busy link, TCP head-of-line blocking stalls the stream. The big buffer covers it, but sending faster than realtime to several rooms at once was enough to delay the ESP32 project's clock packets, so it paces at 2x (`docs/technical.md:217`).
- Skip, pause and seek semantics change (`FLUSHBUFFERED`, rate-0 anchors). Joining a playing group (`ap_group_join`) has to be reworked.
- It is a second protocol path alongside realtime. Speakers without buffered support (AirPlay 1-era receivers, shairport without PTP) still need realtime.

## 3. ALAC in realtime mode (ct=2)

- **Do HomePods accept it from a third-party sender?** Very probably.
  - OwnTone's only AirPlay 2 mode is exactly this: `type` 0x60, `ct` 2, `audioFormat` 0x40000, `spf` 352, the same latency keys and the same ChaCha20-Poly1305 (`src/outputs/airplay.c:3142-3152`, encoding at 2606).
  - OwnTone is widely used with HomePods. For example, owntone-server issue #1465 reportedly has a HomePod mini working; that comes from a search summary and the issue was not read.
  - The HomePod mini `/info` above lists ALAC 44.1/16/2 under `audioStream`.
  - Apple's own realtime streams are ALAC too: the ESP32 receiver advertises and receives only ALAC 44.1/16 for type 96 (`docs/technical.md:11-12`).
- **Saving.** Measured on the ESP32-S3 with music, mono 44.1/16 ALAC is 0.50 Mbit/s against 0.706 Mbit/s for PCM (`esp32-airplay2-surround docs/player-design.md:108-131`).
  - That is about **29% fewer bytes**. Stereo inter-channel decorrelation adds a few percent, and quiet or simple material does better.
  - The packet count is unchanged: one packet per 352 frames, about 125 per second. *Inference:* ENOMEM appears to come from the driver's buffer count (`CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM=32`). If so, ALAC shortens how long each buffer is held but does not change how many packets are sent.
  - *Estimate:* airtime per packet includes a fixed preamble, contention and block-ack cost, so the airtime saving should be smaller than 29%, roughly 15-25%.
- **CPU.** These figures are from the same source, measured on the S3 at 240 MHz with `-O2`, **for one mono channel per 352-frame packet** (8 ms):

  | Encoder | Mono, measured | Stereo, extrapolated (x2) |
  |---|---|---|
  | `esp_alac_enc` (esp_audio_codec 2.6.2) | 944 µs (11.8% of a core) | ~1.9 ms (~24%) |
  | "light" order-4 encoder (`main/strm_bench_alac_lite.c`, 238 lines, Apache 2.0) | 495 µs (6.2%) | ~1.0 ms (~12%) |

  The stereo figures are an extrapolation, not a measurement. The light encoder alone costs about our whole decode budget (1 ms per packet), so encode plus decode is about 2 ms per 8 ms packet on core 1.
  - The encoder runs once per group: every member gets the same plaintext, and only the encryption differs per member.
  - Apple's reference `ALACEncoder.cpp` searches over predictor orders and is likely slower than `esp_alac_enc`. It has not been measured on the S3.
  - The light encoder is mono (SCE). Stereo ALAC is one CPE element, so it would need a CPE variant: two residual channels, optionally with mid/side mixing (`mixBits`/`mixRes`).
- **Verbatim ("escape") ALAC frames, as an acceptance test only.** An escape frame is an element tag, a 4-bit instance, 12 zero bits, then partialFrame/shift/escape = 0/0/1, the raw samples, `ID_END` (7, 3 bits), and byte alignment (`strm_bench_alac_lite.c:191-202` for mono SCE).
  - For stereo, use the CPE tag (1) with L,R interleaved as 16-bit values. That stereo layout is from memory of Apple's `ALACEncoder.cpp` `EncodeStereoEscape` (https://github.com/macosforge/alac) and has not been checked against the source.
  - Before sending to a speaker, decode a few frames locally (ffmpeg's ALAC decoder, or `afconvert` on a Mac with a matching magic cookie). Then a failed speaker test points at the HomePod, not at our bitstream.
  - It is 4 bytes *larger* than PCM, so it saves nothing. It answers "does the HomePod take ct=2 from us?" with about 40 lines of code and no CPU cost.

### Probe result (2026-12-08)

- **Implemented** as `ap_sender_config_t.alac` / `ap_send --alac`. It is off by default.
  - The stereo escape layout is confirmed against Apple's source: `ALACEncoder.cpp` `EncodeStereoEscape` writes 12 zero bits, `(partialFrame << 3) | 1`, then L and R as 16 bits each. Our frame is 1412 bytes.
  - ffmpeg and `afconvert` (CoreAudio's decoder) decode our frames bit-exact. The CAF wrapper had a cookie with frameLength 352.
- **OfficePod accepts it.** The test was `ap_send --alac` at volume 0 for 25 s with an MP3, followed by a PCM baseline with the same settings.
  - The session set up with ct 2 / 0x40000 and streamed to the end. There were no errors, 0 resend requests and all keep-alives answered, the same as PCM.
  - **Not verified by ear.** The volume was 0. The HomePod sends no error for frames it cannot decode, so this shows that it takes ct=2 from us, not that it plays the audio. One listen at low volume would settle it.
- **Encoder cost**, measured on the Mac (Apple Silicon, `-O2`) with 352-frame stereo packets of a loud pop master (-10 dB RMS, 219 s, a poor case for lossless). The S3 figures scale the Mac times by the light encoder's measured S3/Mac ratio (495 µs / 6.1 µs, about 81x). They are an estimate, not a measurement.

  | Encoder | Mac µs/packet | Bytes/packet (PCM 1408) | S3 estimate per packet | Memory |
  |---|---|---|---|---|
  | Apple `ALACEncoder`, full search | 28.6 | 943 (67%), max 1299 | ~2.3 ms (29% of a core) | ~17 KB (8.3 KB object + buffers for 352 frames) |
  | Apple `ALACEncoder`, fast mode | 17.4 | 973 (69%) | ~1.4 ms (18%) | same |
  | Light order-4, L and R as two mono encodes | 12.3 | 957 (68%) | ~1.0 ms (12%), from 2 x 495 µs measured | under 100 bytes of state |

  - Apple's output was checked with ffmpeg: it decodes bit-exact.
  - The light encoder compresses as well as Apple's full search on this track, at less than half the CPU. Shipping it as two SCE elements in one frame relies on the receiver's decoder taking SCE+SCE for two channels. Apple's decoder does, but a HomePod is unverified. A CPE variant avoids the question.
  - Integration work: encode once per group (today `send_packet` builds the payload per member), then encrypt per member. Variable payload lengths already work, and backlog entries carry their length.
    - Apple's encoder is about 2,500 lines of C/C++ (Apache 2.0) and needs a C++ component. It is 1-2 days including host tests.
    - The light encoder is about 240 lines and needs a stereo/CPE variant. It is 2-3 days.
  - With FLAC decode at about 0.9 ms per packet, decode plus encode is about 2-3 ms per 8 ms packet on core 1.

### Encoder (2026-12-13)

- **Implemented** in `firmware/components/alac_enc/`. It vendors Apple's encoder core (ag_enc, dp_enc, matrix_enc, bit utilities) and adds a C port of `EncodeStereoFast`/`EncodeStereoEscape`. The port is byte-identical to Apple's fast mode when it is forced to L/R; that was checked on 20000 packets.
- **One addition: L/R or mid/side per packet**, chosen from the sum of absolute second differences. On the first 20000 packets of a folk track this gives 64.8% of PCM, against 65.8% for Apple's fast mode and 63.4% for Apple's full search, at fast-mode cost. Over 8 tracks (decoded from AAC/MP3) the per-packet choice gives 51-81% of PCM, 65% weighted, against 1-8 points more for L/R only.
- **Speed**, measured on a loaded Mac in one process, timing the fastest of 7 runs per 50-packet block: the port takes 0.78-0.82x the time of Apple's fast mode (47 against 61 µs per packet), and Apple's full search takes about 1.9x. The doc's earlier estimate for Apple's fast mode on the S3 was about 1.4 ms, which puts the port at roughly **1.1 ms per 8 ms packet**. That is an estimate: the byte-wise bit writer may scale differently on Xtensa. Console `bench <file|tone> alac` measures it on the board.
- **S3 fix.** Apple's `dyn_jam` wrote native 32-bit words and byte-swapped them only when `TARGET_RT_LITTLE_ENDIAN` was set. Apple's system headers set that macro and ESP-IDF does not, so on the S3 the bitstream would have come out garbled. The function now writes bytes.
- **Memory.** One allocation of 7232 bytes in internal RAM for 352 frames: three 1408-byte sample buffers, a 2880-byte output buffer (the compressed frame is written before the escape decision) and the state. There is one encoder per process.
- **Integration.** `paced_send_group` encodes once per packet and encrypts per member. The resend backlog already stored each member's packet with its length.
- **Not yet done:** a listening test of compressed frames on a HomePod, and a board measurement of encode time (`bench <file> alac`).

## 4. Recommendation

### Cheapest change with real benefit: measure the lead, then size it

The steps are in order. Each is small.

0. **Capture the real capabilities.** With `AP_DEBUG=1`, log OfficePod's `/info` (`supportedFormats`, `audioLatencies`) and the stream SETUP reply. This sends no audio, and it replaces the pyatv fixture with live data.
1. **Classify the failure.** Look at the existing 10 s stats lines from a failing two-room session (section 1, risk 4).
   - In a sustained shortfall, more lead will not help. Go to ALAC, and check that the Plex download and prefill are really idle while streaming.
   - With bursts, continue.
2. **Lead sweep experiment** with the host tool first, then the board. The board is shared, so check status first. Use OfficePod, the cleanest link. MediaPod is also allowed for tests but re-requests about 60% of packets, which makes it a poor judge here. Never use BabyPod or FamilyPod. Use a low volume and confirm it with status.
   - Make `LATENCY_FRAMES` a build option (`-DAP_SENDER_LEAD_MS=...`).
   - Size `AP_SENDER_BACKLOG` to the next power of two at or above the lead, which also fixes the wrap. Scale `AP_SENDER_TXQ` to about lead - 1 s.
   - Optionally set `latencyMax` to the lead in SETUP.
   - Add an `AP_HOLD=<at_s>,<dur_s>` knob to `ap_send` that makes the send hook return ENOMEM for `dur` seconds. That reproduces the board's stall: packets queue, then go out in a burst.
   - Run 2.0 / 2.5 / 4 / 6 / 8 s leads against OfficePod for 40 s each, with and without `latencyMax` raised. Record:
     - the **resend-request count**. This is the main signal: the baseline is 0-11 per 40 s on OfficePod, and early-dropped packets show up as a jump in requests, because audible playback alone can hide drops behind resends;
     - how long after the first packet sound starts (it should equal the lead);
     - whether a hold of lead - 1 s is inaudible and is followed by a burst of resend requests or none.
   - **Pass:** at lead L, requests stay near baseline and a hold of L - 1 s is inaudible. Then repeat on the board with two rooms and compare the `dropped` and `too old` counts.
   - The cost is about half a day. If 4 s passes, ship a 4 s lead with a 512-packet backlog and `MAX_ROOMS` reviewed (742 KB per room), and stop there.
3. **ALAC acceptance test**, cheap and run in parallel. Send ct=2 / 0x40000 escape frames from `ap_send` to OfficePod. If it plays, the ALAC path is open.

### Bigger options

| Option | What | Size | Risk |
|---|---|---|---|
| A. Deep realtime lead | Shared plaintext backlog per group (re-encrypt on resend), anchor decoupled from the send head, fast start at 1-2 s, then fill at 1.25-2x to 4-8 s | ~300-500 lines in `airplay_sender.c` plus tests; about 1 week | Depends on step 2 showing the HomePod holds early packets |
| B. Realtime ALAC | Port the Apache-2.0 light encoder (stereo variant), ct=2 / 0x40000, encode once per group | ~400 lines (encoder ~250 plus integration); 3-5 days | Low for acceptance (OwnTone precedent); CPU about 1-2 ms per packet on core 1 |
| C. Buffered AAC (type 103) | TCP data connection per room, AAC-LC encoder (esp_audio_codec, ~13%+ CPU), PTP master, `SETPEERS`, `SETRATEANCHORTIME`, `FLUSHBUFFERED`, group join rework | ~1500-2500 lines; 3-6 weeks | High: no open-source sender has shown a HomePod accepting it; PTP on Wi-Fi; lossy |

Suggested order: step 1, step 2 and the ALAC acceptance test. Then A if the HomePod holds 4 s or more, and B if the stats show a sustained shortfall or if A is capped near 3 s. Keep C as a later project, to be started only with a proof of concept: one hand-built type-103 SETUP to OfficePod, to see whether it answers with an `audioBufferSize` at all. A rejection under NTP timing would not tell "needs PTP" apart from "refuses third-party senders"; that takes a PTP-timed attempt.

## 5. Lead experiment (2026-12-13)

The lead is now a setting: `ap_sender_config_t.lead_ms` (menuconfig `VYKNOLL_LEAD_MS`, default 2500; console `lead <ms>`, from the next play; `ap_send` `AP_LEAD_MS`). The transmit queue cap is 128 packets at 2.5 s and grows one for one with the lead (lead - ~1.5 s), so `max_hold` stays 1.2 s. The backlog is lead + 0.5 s of packets, indexed by a running packet count instead of `seq % N` (which fixes the wrap noted in section 0). latencyMin/Max in SETUP are config fields too (`AP_LATENCY`).

### Does a HomePod take a longer lead?

- **Host, OfficePod, volume 0, PCM tone, 25-30 s each.** Leads of 2.5, 4, 6, 8 and 10 s all set up, streamed to the end, had every keep-alive answered, and drew **zero resend requests** for packets we sent. If the HomePod dropped early packets it would ask for them; it did not, even at 10 s.
- **The stream SETUP reply** (`AP_DUMP`) has `arrivalToRenderLatencyMs` 69 and no buffer size. Raising `latencyMax` to 264600 (6 s) changed nothing visible, so it stays 88200.
- **Clamp check (withheld packet, `AP_WITHHOLD=625`).** One packet every 5 s is never sent and its resends are refused, and we log when OfficePod asks for it, relative to when it was made. It asks about every 100 ms from ~20 ms after the packet was made, and stops at:

  | Lead | Last request after the packet was made |
  |---|---|
  | 2.5 s | 2.62-2.73 s |
  | 4 s | 4.18-4.29 s |
  | 6 s | 6.18-6.99 s (one 7.7 s) |
  | 8 s | 5.9-12.2 s, erratic |
  | 10 s | 10.1-13.1 s, erratic |

  FamilyPod (same test, 25 s each) gave 2.60-2.72 s at 2.5 s, 4.21-4.30 s at 4 s and 6.7-8.2 s at 6 s. In both, the first probe of a stream stops early, about 1 s after sound starts.

  Up to 4 s on both HomePods, and 6 s on OfficePod, the deadline tracks the lead + 0.15-0.3 s. So the HomePod plays our packets when we say, not ~2 s after arrival. Above 6 s it keeps asking past the deadline, so the signal is less clean. This is indirect: nothing was checked by ear.
- **Hold test from the host (`AP_HOLD`).** A 2 s hold at a 2.5 s lead was clean. A 3 s hold at 2.5 s dropped 100 packets and drew 146 requests for packets past the backlog. 2.5 s at 4 s, and 3 s or 4.5 s at 6 s, dropped nothing and drew no late requests.

### Board, OfficePod + FamilyPod, ALAC, volume 0

Leads were changed with the console between runs, back to back, in rotation (12:09-13:00). Each run played the cached album for about 170 s with a skip in the middle, with `txlog on`. In stall runs, console `stall 3000` came 40 s in and `stall 4500` 40 s after the skip. `stall` refuses every AirPlay send, as the driver does in a stall. Per room, OfficePod / FamilyPod:

| Lead (queue cap) | Run | 3 s stall: dropped | 4.5 s stall: dropped | Natural windows: full, queue max, dropped |
|---|---|---|---|---|
| 2.5 s (128) | s1 | 102 / 100 | 289 / 288 | 124-132, 36, 0 |
| 2.5 s | s2 | 131 / 100 | 289 / 297 | 45-48, 8, 0 |
| 2.5 s | s3 | 101 / 106 | 300 / 289 | 554-560, 112, 0 |
| 4 s (316) | s1 | 0 / 11 | 288 / 222 | 812-815, 178, 0 |
| 4 s | s2 | 13 / 1 | 100 / 109, then a request storm | up to 187, 0 |
| 4 s | s3 | 8 / 0 | 100 / 106, then a request storm | 7-9, 4, 0 |
| 4 s | s4 | 0 / 17 | 101 / 102 | 633-641, 65, 0 |
| 4 s | s5 | 0 / 20 | 101 / 104, then a storm on FamilyPod | 216-218, 55, 0 |
| 6 s (566) | s1 | 0 / 0 | 0 / 20 | 218-227, 35, 0 |
| 6 s | s2 | 0 / 0 | 0 / 0 | 329-345, 71, 0 |
| 6 s | s3 | 0 / 0 | 0 / 0 | 22-26, 7, 0 |

Past the 6 s queue, two runs at 6 s used two 6.5 s stalls each. Each stall dropped 100-112 packets per room. In x1 there was no storm. In x2 OfficePod stormed after the first stall and FamilyPod after the second.

Natural-only runs: 2.5 s had 120 full, queue max 12, 0 dropped (244 refused). 4 s had nothing refused at all in 168 s. 6 s had 67-76 full, queue max 12, 0 dropped. This natural-only rotation ran only once; the repeats are the stall runs. The synthetic stall refuses outbound UDP only. RTSP still goes out, and nothing inbound is affected.

**Bursts against the clock.** Natural seconds with 10 or more refused sends were counted outside each stall and the 3 s after it. Uptime was mapped to wall clock from each run's start, to within about 1-2 s.
- 19 of 38 bursts fell at :24-:29 or :52-:00, which is SSDP at :24/:54, landing 0-5 s late.
- 4 fell at :09-:12, which is mDNS at :11.
- 15 matched neither. That includes the biggest one: 12:26:49, 5 s long, 1728 refused.

- **Acceptance.** Every session set up at every lead, and no session was lost or restarted. Apart from the storms below, there were no "too old" requests. Keep-alives were answered. With the stalls, txlog showed 5,600-10,600 refused sends per run, at most about 850 a second.
- **The bursts were mild during this window.** The morning's ~1000 refused/s for 2-3 s did not recur. No natural window dropped a packet at any lead. The deepest natural queue was 187 packets (1.5 s, at 4 s), which a 2.5 s lead's 128-packet cap would have overflowed. The synthetic stalls are the comparison that counts.
- **Request storm.** When a stall overran the queue at 4 s (4.5 s stall, about 100 packets dropped, 3 of 5 runs) or at 6 s (6.5 s stall, 1 of 2 runs), one or both HomePods asked for lost packets about 100 times a second ("1500-5300 packets back") until the stream was stopped. It was never seen at 2.5 s. Found and fixed the same day, verified at 4 s; see section 6.
- **Memory.** The backlog is in PSRAM (allocations over 16 KB). Free PSRAM during two-room play: 4.14 MB at 2.5 s, 3.40-3.57 MB at 4 s, 2.65-2.85 MB at 6 s, against 5.58 MB idle. Internal RAM is unchanged by the lead: about 35 KB free while playing, with a minimum since boot of 4.8-14 KB, the lowest during connects. That minimum is low and predates this change.
- **Start and skip latency.** From `album` to the first packet took 3.0-4.7 s at any lead: connecting two rooms takes 1.9-4 s, and the track opens in about 1 s. Sound comes one lead later: about 5.5-7 s at 2.5 s, 7-8.5 s at 4 s and 9-11 s at 6 s. Skip opens the next track in about 1 s, then waits one lead: about 3.5, 5 and 7 s. Resume after a pause waits one lead. These figures are derived from the logs, not timed by ear.

### Recommendation

- **4 s, conditionally.** Under a 3 s stall it lost 0-20 packets per room against about 100 at 2.5 s, which covers the stalls seen so far (1-3 s). It adds 1.5 s to start and skip, and about 270 KB of PSRAM per room (6 rooms at 4 s still fit in 5.6 MB, just).
- **6 s** rides out 4.5 s stalls with nothing lost, but skip becomes about 7 s, six rooms no longer fit, and past its queue it stormed too (section 6: the fix is untested at 6 s in normal conditions).
- Two things gate a change of default; until then it stays 2.5 s:
  - one listen at low volume confirming that a 4 s lead plays in sync and on time. The withheld-packet test says the HomePods honour the lead, but nothing has been heard;
  - the request storm: fixed (section 6).
- Follow-ups:
  - start at a short lead and fill to the target at 1.25-2x (section 1, risk 3), which removes the start and skip cost;
  - a shared plaintext backlog per group, for the PSRAM;
  - avoid losing packets in the first place.

## 6. The request storm (2026-12-13)

### What it was

Every request was for a single packet (`+1`). A temporary build logged each request and each packet dropped from the queue. Three storms were caught, all on FamilyPod, at lead 4 s after a 4.5 s stall that dropped about 80 packets. In each, the HomePod asked for the gap, we resent most of it, and the storm was the 5-12 holes left over. Each was asked for roughly every 100 ms for as long as the stream lasted (about 130 times in 13 s).

What the stuck holes share: the HomePod first asked for each one around its play time, 524-535 packets back. That is lead + 0.2 s by sequence, inside the 565-packet backlog. Then, once it was past the backlog, it got no answer at all, again and again. How they got there differed:
- In `c1`, the Wi-Fi driver was still draining after the stall (transmit queue 75-150). Those resends waited in our resend queue, aged out of the backlog and were never sent (6 "failed").
- In `e1`, nothing failed. The resends went out at once, but at or just after the packets' play time.
- In both, four other holes in the same state were dropped by the HomePod about 0.6 s later.

So a hole the HomePod first asks for at the edge of its play time can stay on its list. It keeps it there whether we resend late or not at all, until it is told explicitly that the packet is gone, and we never told it. An unanswered packet asked for earlier is dropped shortly after it plays (lead + 0.15-0.3 s, `AP_WITHHOLD`, section 5). Why a hole at the edge is treated differently, and why only some of them, is not known.

Why only at longer leads is a guess. A longer lead has a longer queue (316 packets at 4 s against 128 at 2.5 s), so it takes longer to drain after a stall, and more of the gap is first asked for near its play time. At 2.5 s, a stall's losses were either asked for and served at once, or already past due and never asked for (zero requests after a 4.5 s stall). The host never stormed in 10 tries (`AP_HOLD` with drops, plus temporary knobs that refused or delayed resends or slowed the drain after the stall). There the requests came in one burst at the end of the stall and were answered, or refused, within milliseconds.

### What other senders do

- **pyatv** (`stream_client.py`, `_retransmit_lost_packets`): resends what it has as `80 d6 <seq> <packet>`, and logs and skips the rest. This is what we did.
- **OwnTone** (`outputs/airplay.c`, `packets_resend`): the same, but its comment records what iOS sends for a packet it no longer has: `80 d6 00 01 <seq> 00 00` over the control channel. It also notes that a receiver keeps asking when this is missing.
- **shairport-sync** (`player.c`, resend checks): requests every hole between its read and write pointers, at most every `resend_control_check_interval_time`. It stops when the hole is "too late", which is measured from when the hole was noticed plus its latency, not from the packet's own time. A hole stays in the buffer until the read pointer passes it.
- **ESP32 AirPlay 2 receiver** (`realtime_receiver.c`): it gives each hole a deadline from its inferred RTP time, requests it at 100 ms and then every 250 ms, and drops it at the deadline. A hole without a valid deadline is never expired.
- None of them renumbers or skips sequence numbers. A loss is a gap in sequence numbers, and senders never drop packets on purpose.

### The fix

The sender now answers every resend request it cannot serve with iOS's reply, `80 d6 00 01 <seq> 00 00` (`send_not_kept` in airplay_sender.c). That covers a packet that is not in the backlog, and a resend that aged out while it waited in the queue. The reply is not queued: if the driver refuses it, the next request gets one. The stats line counts the replies as `not kept`.

- **Host, `AP_WITHHOLD=625`, lead 4 s.** Without the reply, OfficePod asked for each withheld packet 41-42 times, until 4.17-4.29 s after it was made. With it (`AP_WITHHOLD_REPLY=1`), OfficePod and FamilyPod asked once.
- **Board, mid-storm.** With a temporary switch, two storms were started on FamilyPod with the reply off (`e1`), then the reply was turned on. One storm had 5 stuck packets and the other 12. Each got one reply per packet, and the next 10 s window had 0 requests.
- **Board, reply on, lead 4 s, OfficePod + FamilyPod, ALAC, volume 0.** Six 4.5 s stalls, 12 room-runs:
  - 100-260 packets dropped per room per stall (`f2` had natural congestion on top);
  - each stall's too-old requests were 0-53 (271 on FamilyPod in `f2`, of which 30 replies got past the busy driver, the rest being refused and retried on the next request);
  - no storm: requests had stopped by the following 10 s window, or the one after it in `f2`.
- **Before, same setup without the reply.** Storms in 3 of 5 runs earlier in the day. In this session's runs with the reply off, 3 of 7 4.5 s stalls stormed, all on FamilyPod (`c1`, and both stalls of `e1`; `b1`, `b2`, `d1` and `d2` did not). Each storm ran at about 100 requests a second until a FLUSH.
- **Lead 6 s, with the reply.** Two 6.5 s stalls were run under heavy natural congestion: 400-800 packets dropped per room per 10 s even without a stall. OfficePod asked for nothing after the second stall. FamilyPod kept asking at 50-80 requests a second, all too old, while only 10-15% of the replies got past the saturated driver. That link was losing packets all the time, so this does not tell a storm apart from fresh losses. 6 s is untested in normal conditions.

Hypotheses:
- **Reply format: tested, and the cause.**
- **Not tested on the air:**
  - Sync packets: they map `head_ts` to the same NTP time whatever the pacing, so the mapping should not move after a hold (argued from the code, not run).
  - Renumbering instead of leaving gaps: the storm was a handful of holes, not the whole gap.
  - latencyMax: not involved, as far as the logs show.
  - A sync with the extension bit.
- **FLUSH:** it ends a storm (skip, stop). The reply makes a FLUSH unnecessary.

### Default lead

The storm no longer blocks 4 s. What remains is a listen at low volume confirming that a 4 s lead plays in sync and on time. Until then the default stays 2.5 s.

