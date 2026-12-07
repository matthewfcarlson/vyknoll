# Vyknoll architecture

*December 2026. Status: proposed. The AirPlay sender, decoders, player and UI exist; the library and cache layers described here replace the direct HTTP streaming that was built first.*

## Goals and constraints

- A tag tap starts music within about 2 s, and the album plays to the end without gaps or stalls, even when the NAS or Wi-Fi is slow.
- Albums played before keep working when the NAS is off.
- One device, one or more speakers at a time (up to 6, playing in sync: see `ap_group_*` in the sender). The ESP32-S3 has about 120 KB of free internal RAM and 5 MB of free PSRAM; each speaker session keeps about 370 KB of resend history in PSRAM.
- Measured on the board (2026-12-06, SanDisk 32 GB card, `sdtest` console command):
  - The SD card runs at 20 MHz SPI (it does not negotiate more): **0.9 MB/s write, 1.6 MB/s read** once formatted as below.
  - A single read or write can block for up to about **175 ms** (770 ms on the card's original small partition).
  - HTTP downloads run at about 1 MB/s, so the card's write speed, not the network, limits caching.
- A FLAC album is about 300 MB (850 kbps, 0.11 MB/s); an MP3 album is about 100 MB. Caching at 0.5 MB/s is still 4 to 5 times faster than FLAC plays.

## Layers

```
 NFC tag ──► app ──► library ──► player ──► airplay_sender ──► HomePod
 (UID)      (UID →   (album →    (decode,     (RTSP, RTP,
            album)    tracks)     pace)        crypto)
                        │            ▲
                        ▼            │ audio_file (decoder)
                      cache ─────────┘
                    (SD card)
                        ▲
                        │ HTTP (GET, Range)
                       NAS
```

- **app**: tag UID to album reference (the tag table in NVS), room and volume settings. No change.
- **library** (new): turns an album reference into an ordered track list. The reference is one of:
  - an HTTP directory listing,
  - an `.m3u` playlist,
  - a folder on the SD card.

  It keeps a manifest per album on the SD card, so a tap can start from the cached list while the listing is refreshed in the background.
- **cache** (new): owns the SD card's cache directory and the only HTTP download code. It has two jobs:
  - **Open a track for playback.** It returns a decoder (`audio_file_t`) reading from wherever the bytes are: a complete cached file, a file still being downloaded, or (no card, or card full) a RAM stream.
  - **Schedule downloads.** It fetches the tracks the player is about to need and evicts old ones.
- **player**: unchanged in role. It asks the library for tracks and the cache for decoders, and pushes PCM to the sender. It keeps opening the next track in the background: opening parses the tags, and a track with large cover art takes seconds to open even from the card.
- **read-ahead**: the player never reads the card or the network itself. Every decoder reads from a PSRAM ring buffer (about 256 KB, 10 s or more of FLAC) that a reader task fills from the cached file, the growing `.part` file, or HTTP. A 800 ms card stall then empties part of the ring instead of stalling the AirPlay stream. This generalizes `http_stream`, which already works this way for HTTP.
- **airplay_sender**, **audio_decode**: unchanged.

## What is stored

The original encoded files (MP3, FLAC, WAV), not decoded PCM.

| | Per album | 16 GB card holds |
|---|---|---|
| FLAC | about 300 MB | about 50 albums |
| MP3 320k | about 100 MB | about 150 albums |
| Decoded PCM | about 450 MB | about 35 albums |

Decoding is not the bottleneck: FLAC decodes at more than 15x realtime with its working memory in internal RAM. Encoded files also keep the tags (title, artist) and make seeking cheap.

## Cache layout on the SD card

```
/sdcard/vyknoll/
  cache/
    3f9a1c0e7b2d4a55.flac        complete track (name = 64-bit hash of its URL)
    9b2e77d10c4a8f31.mp3.part    download in progress
  albums/
    c41d0a9e5f3b2277.m3u         album manifest: track URLs with sizes, in order
  index.txt                      one line per track: hash, size, ETag, last played, album, URL
```

- **Names:** hashing the URL gives short, fixed-length names with no escaping problems. The extension is kept because the decoder picks the format from it.
- **Index:** FatFs will not rename onto an existing file, so it is replaced in three steps: write `index.new`, delete `index.txt`, rename. At boot, `index.new` without `index.txt` means the last step was interrupted. If both are missing or damaged, the index is rebuilt by scanning `cache/`. The files are the source of truth, the index only adds metadata.
- **Partial downloads:** a `.part` file only becomes the track once its size matches `Content-Length`, at which point it is renamed. A power cut leaves a `.part`, which is resumed (HTTP `Range`) or restarted.
- **Validity:** a cached track is trusted as is for playback. When the library refreshes a manifest and a track's size or ETag differs from the index, the cached copy is dropped and fetched again.

## Downloads

There is one download task, so the network is not split between files. The queue is ordered:

1. The track being played, if it is not complete.
2. The next track.
3. The rest of the current album, in order.
4. Idle: other albums (see "Prefill" below).

Skipping re-prioritizes the queue: the current transfer stops, keeps its `.part`, and resumes later. A server that ignores `Range` (`python3 -m http.server` does) restarts from zero. At 1 MB/s a 30 MB FLAC track downloads in about 30 s, far faster than it plays, so after the first track the album is normally on the card long before it is needed.

## Playing a track that is still downloading

The read-ahead task reads the `.part` file while the downloader appends to it. This was tested on the board: 8 MB read back byte-exact while another task wrote it.

- The downloader calls `fsync` every 256 KB (14 to 17 ms each) and only then publishes the new length. A reader can only see synced data.
- When the reader reaches the published length and the download is not finished, it waits for the next notification.
- It then reopens the file and seeks back to its position. FatFs fixes a file's size when it is opened, so reopening is how the reader sees new data (`CONFIG_FATFS_FS_LOCK=0` allows the second open).
- The reader is forward-only, the same contract as HTTP: seeking to the end of a half-written file would give the decoder a wrong end (dr_mp3 looks for trailing tags there).
- Playback starts once the first 64 KB are on the card (enough for headers and the first frames).

This replaces the RAM stream for normal use: one download path writes to the card, and every read comes from the card. The RAM stream (`http_stream`) remains the fallback when there is no card, the card is full, or a write fails. In that case the track plays but is not cached.

## Eviction

Writes are rare (the card is filled with the collection once) and deletes rarer still. Eviction only runs when space is short:

- **High watermark (scheduled):** when the cache passes 90 % of its budget, an idle-time job evicts down to 80 %. It runs while nothing is playing, never during playback.
- **On demand:** if a download needs space and there is none, enough is evicted immediately to fit it.
- **Budget:** the card minus a reserve of 1 GB.
- **What goes first:** whole albums, least recently played first. Evicting half an album would leave a gap in the middle of the next play.
- **Protected:** the current album and the next album in the queue are never evicted.

## Prefill (policy, optional)

Every album with a tag is in the tag table, so the device knows its whole collection. When idle (nothing playing for 10 minutes), it can download tagged albums that are not cached, in order of last played, until the budget is reached. If the collection fits on the card, every tap plays from the card, and the NAS only has to be reachable when tags are added.

## Failure behaviour

| Situation | Behaviour |
|---|---|
| NAS off, album cached | Plays from the card; the manifest refresh fails quietly. |
| NAS off, album not cached | "Could not play" on screen. |
| Wi-Fi slow | Playback continues from the card; downloads fall behind. If the reader catches up with the download, the stream waits (a gap) instead of losing audio. |
| No card / card full / card error | RAM streaming as today, no caching. The screen shows a card warning in settings. |
| Power cut mid-download | `.part` is resumed or restarted; the index is rebuilt if needed. |

## SD card

- **Format:** the whole card as one FAT32 partition with 64 KB clusters, the largest FAT32 allows (ESP-IDF's FatFs has exFAT off). Big clusters mean few FAT lookups for large audio files; the waste on small files does not matter here. The console command `format yes` does it.
- **Measured** after formatting the 32 GB test card this way (it was a Raspberry Pi OS card before): 0.92 MB/s write, 1.63 MB/s read, worst single stall 175 ms. On the old 254 MB boot partition: 0.60, 1.06 and 770 ms.
- **Long file names:** on (UTF-8), for music folders copied onto the card by hand. Cache files do not need them.
- **Bus:** SPI at 20 MHz (the card did not accept 40 MHz).

## Changes from the current code

1. `storage`: format command, long file names, free-space query.
2. New `cache` (index, downloader, growing-file reader, eviction). `http_stream` stays as the fallback reader, and its listing code moves into `library`.
3. New `library` (album manifests, refresh).
4. `player`: tracks come from `library`, decoders from `cache`. The background open of the next track stays.
5. `http_stream`'s ring buffer becomes a general read-ahead source (file, growing file, HTTP).

## To measure once built

- Worst read stall seen by the read-ahead task while the downloader writes at full speed, during a real album (it must stay well inside the ring buffer).
- Cold tap-to-audio from the card, against 1.7 s today from HTTP.

## Open questions

- **NAS access:** the NAS is `teak` (192.168.155.3, unRAID). It offers Plex on port 32400 (API needs a token), NFS (`/mnt/user/Music` exported to everyone), SMB (guest can list shares) and a web UI that needs a login. Plex is the proposed source: an HTTP API with album IDs, track metadata, artwork and Range downloads, with no new protocol stack on the ESP32. NFS or SMB would need porting libnfs or libsmb2.
- **Prefill:** on or off by default?
- **Seeking:** cached files make seeking possible. Is a scrub bar wanted?
