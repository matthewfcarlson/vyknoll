# Over-the-air updates

Status: plan, nothing implemented yet (2026-12-08). Today `firmware/partitions.csv`
already has two 6 MB app slots (`ota_0`, `ota_1`) and `otadata`, and
`CONFIG_APP_ROLLBACK_ENABLE=y` is in `firmware/sdkconfig.defaults`. Nothing calls
`esp_ota_*` yet, so the board cannot update itself. The first OTA-capable build
therefore has to be flashed over USB.

This follows `~/git/eink_pictureframe` (tag-triggered `release-firmware.yml`,
detached ECDSA signatures from `firmware/tools/fw_sign.mjs`, the
`lib/common/ota_health.*` rollback net). The main differences:

| | eink_pictureframe | Vyknoll |
|---|---|---|
| Framework | Arduino (`Update`, `HTTPClient`) | ESP-IDF 5.5 (`esp_ota_ops`, `esp_http_client`) |
| Update server | Cloudflare Worker catalogs releases and offers them in `/device_config` | No server. The device reads a signed `manifest.json` from GitHub Releases (or a URL on the NAS) |
| TLS | `setInsecure()`, so the signature does all the work | The cert bundle is already on (`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL`), so TLS is validated, and the signature is still required |
| When it updates | On wake, between deep sleeps | While idle, checking every few hours; a shared household device that may be playing |
| Crash reports | Uploaded to the Worker and filed as GitHub issues | Local only: NVS record plus `ota status` (no backend) |
| Secrets | BLE provisioning into NVS | Compile-time menuconfig strings; these have to move to NVS first (section 1) |

## 0. Decisions to make before the last USB flash

The bootloader and the partition table cannot change over the air. Settle these
before the USB-flashed "OTA-capable" build:

- **Partition table.** Keep the two 6 MB slots (the app is 1.79 MB today, so
  there is 3x headroom). Optionally take 64 KB from the unused `storage` (spiffs,
  0x3E0000) partition for a `coredump` partition. Nothing in `firmware/src`
  mounts `storage`. Recommended: yes, so a crash after an update leaves evidence.
- **No eFuse features.** Do not enable secure boot, flash encryption, NVS
  encryption, or `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK`. All of these burn eFuses,
  which **cannot be undone**: a mistake or a lost key turns the board into one
  that no longer accepts USB flashing or updates. See section 4.
- **Bootloader.** The current bootloader (rollback enabled) is fine. Keep it.

## 1. Secrets: from menuconfig into NVS

Today `CONFIG_VYKNOLL_WIFI_SSID/_PASSWORD` are read in `wifi_start()` (`main.cpp`),
and `CONFIG_VYKNOLL_PLEX_URL/_TOKEN` are read in `plex.cpp` (`plex_configured`,
`plex_owns_url`, `plex_token`, `plex_add_headers`) and in `art.cpp:78`. A CI build
has these empty, so before any release they have to come from NVS.

**Storage.** Add four keys to the existing `vyknoll` NVS namespace (`settings.cpp`
`get_str`/`set_str`): `wifi_ssid`, `wifi_pass`, `plex_url`, `plex_token`. Add
accessors `settings_wifi()`, `settings_plex_url()`, `settings_plex_token()` and
setters, cached in RAM under `s_lock`. Then replace every `CONFIG_VYKNOLL_WIFI_*`
and `CONFIG_VYKNOLL_PLEX_URL/_TOKEN` use with those accessors. `plex_token()`
already returns a `const char *`, so it can return the cached string.

**Migration (keeps the current board working):**
1. The OTA-capable build is flashed over USB from the existing local sdkconfig,
   so its Kconfig strings are still filled in. In `settings_init()`, for each
   key: if the NVS key is missing and the Kconfig value is non-empty, write it.
   This is seed-if-absent: NVS wins afterwards.
2. As a second fallback for Wi-Fi: ESP-IDF already persists the station config
   (default `WIFI_STORAGE_FLASH`) in the `nvs.net80211` namespace, so
   `esp_wifi_get_config(WIFI_IF_STA)` after `esp_wifi_init` returns the
   SSID/password the current firmware used. If our keys are empty, copy from
   there. The Plex token has no such fallback, so step 1 or the console is needed
   for it.
3. Keep the four Kconfig options, renamed in the help text to "local build only:
   seeds NVS if empty". CI asserts that they are empty (section 7).
4. `app_main` erases all of NVS on `ESP_ERR_NVS_NO_FREE_PAGES`/`NEW_VERSION_FOUND`.
   With secrets in NVS, that erase drops the device back to "not set up". Keep the
   erase, but log it loudly and show the setup screen afterwards. Do not change
   the pinned platform casually: an IDF bump that changes the NVS format, followed
   by a rollback, is exactly how this would happen.

**Provisioning (new device or after an erase):**
- **USB console (phase 1).** Commands: `wifi set <ssid> <password...>`,
  `plex url <url>`, `plex token <token>`, `config` (prints SSID, Plex URL, and
  "token: set (N chars)", never the token itself).
  - `console_task` echoes every line (`printf("> %s\n", line)`). For `wifi set` and
    `plex token`, echo only the command word and `***`.
  - `tokenize` splits on spaces into 8 argv entries. Take the password as the rest
    of the line so it can contain spaces. The 256-byte line buffer is enough
    (password max 64, token about 20).
  - Never `ESP_LOGx` these values.
- **Console before Wi-Fi.** `app_main` blocks forever on
  `xEventGroupWaitBits(WIFI_CONNECTED)` before `console_start()`. Move
  `console_start()` before that wait. Otherwise a device without credentials has
  no console to receive them.
- **Setup screen (phase 2).** If no SSID is stored, `ui` shows "Not set up:
  connect USB and type `wifi set ...`". Later: an LVGL keyboard with a scanned
  SSID list (the console `wifi scan` code already exists). For Plex, on-screen
  token entry is impractical. Plex's PIN linking (device shows a 4-character code
  and the user enters it at plex.tv/link) would avoid typing the token; that is an
  open question, not needed for OTA.
- NVS is not encrypted, so anyone with USB access can read the token. That is the
  same as today, where the token sits in the app's `.rodata`. NVS encryption
  needs an eFuse key (see section 0), so it is not recommended.

## 2. When updates happen (idle only)

The OTA module (`firmware/src/ota.cpp/.h`) runs one task with an **internal-RAM
stack** (`xTaskCreatePinnedToCore`, about 8 KB, core 0, priority 2). It must not
be `psram_task`: `psram_task.h` says tasks that touch flash (NVS, OTA) need
internal stacks, because flash operations disable the cache and PSRAM.

**Schedule.** First check 10 minutes after boot. After that, every 4 hours plus
or minus 30 minutes of jitter (uptime-based; SNTP is UTC only and no timezone is
set anywhere, so do not use a "night window" yet). A check only fetches the
manifest (a few hundred bytes). The download happens only when everything below
holds.

**Idle** means all of:
- `player_status().state` is `Idle` or `Error`. `Paused` does not count, because
  someone may resume.
- That has been true for 10 minutes. Add `player_idle_since()` (set in
  `set_state` when the state goes to Idle/Error), or track it in the OTA task.
- No touch for 2 minutes: `lv_display_get_inactive_time(nullptr)` (LVGL 9,
  `lv_display.h:487`), read under the LVGL lock.
- Not mid-connect: `Connecting` already fails the state check.

Prefill does not count: `prefill` downloads whenever the device is idle, so
waiting for `cache_idle()` could postpone updates forever. Instead add
`cache_hold(bool)` in `cache.cpp`. It works like the existing `s_streaming`
throttle, but pauses `cache_dl` between chunks entirely. The OTA task holds it
for the download (about 10-30 s) and releases it afterwards.

**Abort rule.** The OTA download loop checks `player_status().state` every chunk
(4 KB). If it leaves Idle (a tag was placed, a button was pressed, or the console
ran `play`), it calls `esp_ota_abort()` and closes the HTTP client, which frees the
TLS session in a few ms. It retries at the next check. The image is only about
1.8 MB, so restarting from zero is fine.

**Reboot.** The download, the signature check, and `esp_ota_end()` happen first.
The boot partition is not switched yet. Then:
1. The OTA task waits until the idle conditions hold again. A tag placed now
   simply plays; the staged image waits.
2. The screen shows a full-screen message for 3 s: "Updating Vyknoll to v0.3.0.
   Restarting, back in about 10 seconds." Then `esp_ota_set_boot_partition()` and
   `esp_restart()`.
3. After the reboot, the new firmware shows a small toast on the main screen for
   1 minute: "Updated to v0.3.0". After a rollback it shows "Update to v0.3.0
   failed; still on v0.2.1".
4. Nothing plays at boot, which is already the behaviour (CLAUDE.md), so the
   reboot is silent for the speakers.

If the board reboots for another reason before the staged image is applied, the
old firmware keeps running and re-downloads later. Optional: remember the staged
version and SHA-256 in NVS, check the slot with `esp_partition_get_sha256` plus
`esp_ota_get_partition_description`, and skip the re-download. Not worth it at
1.8 MB.

## 3. Download: RAM and flash

- **TLS cost.** mbedTLS allocates internally (`CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC`)
  with a 16 KB input and 4 KB output record buffer, plus handshake and certificate
  memory. Expect a 40-55 KB internal RAM peak. During playback internal RAM bottoms
  out around 47 KB free with two decoders (12 KB was seen with two rooms and
  prefill), so this is why the download runs only while idle. When idle, the
  decoders, AirPlay sessions and connectors are freed.
- **Options, cheapest first:**
  1. Idle-only (above), and measure with `heap` (min internal) during a download.
  2. `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y`: frees the record buffers between uses.
     It only affects TLS sessions. AirPlay uses mbedTLS crypto, not TLS. Today
     OTA would be the only TLS user, as long as the Plex URL is `http://`;
     `http_stream` also accepts `https://`, which would then share this cost
     during playback.
  3. Not recommended: `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC`. It puts all mbedTLS
     allocations in PSRAM, including the AirPlay sender's SRP-3072 bignums
     (about 450 ms today) and ChaCha20-Poly1305 contexts. That would be slower
     and would compete with the display scanout. Only revisit if option 1 fails.
- **Other buffers.** Use a 4 KB read buffer for the HTTP body and the SHA-256
  context, allocated in internal RAM by the OTA task (below the
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=16384` threshold anyway).
  `esp_http_client` `buffer_size` must be at least 2048: GitHub's redirect to
  `release-assets.githubusercontent.com` carries a `Location` header of about
  940 characters (measured on an eink_pictureframe release asset), and the
  default 512-byte header buffer is too small. Use 4096, as `http_stream.cpp`
  does.
- **API.** Use raw `esp_http_client` + `esp_ota_begin/write/end`, not `esp_https_ota`:
  - We need our own streaming SHA-256 over exactly the downloaded bytes.
  - `esp_https_ota_finish` sets the boot partition immediately, but the reboot
    has to wait for idle.
  - With `esp_http_client_open`/`fetch_headers` streaming, redirects are not
    followed automatically. Loop on 301/302 with `esp_http_client_set_redirection`,
    up to 5 hops (eink's release URL takes 2).
- **Flash erase.** Call `esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h)`.
  `OTA_SIZE_UNKNOWN` erases the whole 6 MB slot up front, which takes seconds
  with the cache off. Sequential mode erases sector by sector as data arrives.
  `CONFIG_SPI_FLASH_YIELD_DURING_ERASE=y` is already set.
- **Display risk.** Flash writes stall the cache and PSRAM. The RGB panel scans
  out of PSRAM framebuffers, so expect possible flicker or tearing during the
  download. Test it (section 9). If it is ugly, show a static "Downloading update"
  screen during the download, or consider esp_lcd RGB bounce buffers. All other
  PSRAM-stack tasks (`cache_dl`, `http_dl`, `art`, `prefill`) just pause briefly.

## 4. Signing and verification

| Option | What it does | Reversible? | Cost |
|---|---|---|---|
| A. Secure Boot v2 | ROM checks the bootloader, the bootloader checks every app. The key digest is burned into eFuses. | **No. eFuses are permanent.** A lost key means no more updates or USB flashes of new code; it also restricts the ROM download mode. | Every dev build must be signed; one-way setup; overkill for a household speaker controller. |
| B. IDF signed apps without hardware secure boot (`CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT` + `CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT`, RSA scheme) | `esp_ota_end` checks the new image's appended signature block against the key of the running app. On the S3, IDF 5.5 offers only RSA here, and `SECURE_SIGNED_ON_BOOT_NO_SECURE_BOOT` needs the ECDSA (V1) scheme, so there is no boot-time check. | Yes, no eFuses. | Needs a `sdkconfig.defaults` change, which regenerates the sdkconfig. The running app must itself be signed, so local dev builds need the key or a separate `espsecure` step (to confirm against the IDF docs before choosing). The signature is checked only after the whole image is written. |
| C. Detached ECDSA P-256, checked by the app (eink_pictureframe) | CI signs `vyknoll-fw-v1\|<board>\|<version>\|<size>\|<sha256>`. The app checks the signature against a compiled-in public key **before downloading**, then holds the download to that SHA-256. | Yes, and nothing changes in the bootloader or sdkconfig. | About 80 lines of firmware (mbedTLS `mbedtls_ecdsa_verify`; `CONFIG_MBEDTLS_ECDSA_C` and SECP256R1 are already on). The tooling is a copy of `fw_sign.mjs`. |

**Recommendation: C.** It is reversible, reuses tested tooling, leaves local USB
builds unaffected, and rejects a bad offer before a byte is written. Validated
TLS (cert bundle) is a second layer that eink lacks. None of the options stops
someone with USB access from flashing anything; that is accepted for a device on
a shelf at home.

Details:
- Copy `fw_sign.mjs` to `tools/fw_sign.mjs`. Change the prefix to `vyknoll-fw-v1`,
  add the size, and point the header path at `firmware/src/ota_signing_key.h`
  (public key only, committed). The private key goes only in the
  `OTA_SIGNING_KEY` repo secret, with an offline backup. Losing it means the next
  update goes over USB with a new public key.
- Also checked after download: `esp_ota_end` (IDF image checksum and the appended
  SHA-256), and that `esp_app_desc_t.project_name == "vyknoll"` and `.version`
  matches the manifest version. Read it with `esp_ota_get_partition_description`
  on the new slot.
- Downgrade protection: the signed text contains the version. Automatic installs
  require it to be strictly newer. A manual `ota install <version>` may go older;
  that is the only way back besides USB.

## 5. Rollback and the health check

How IDF rollback works here: the new image boots as `ESP_OTA_IMG_PENDING_VERIFY`.
If the chip resets for any reason (panic, watchdog, power cut) before the app calls
`esp_ota_mark_app_valid_cancel_rollback()`, the bootloader marks it aborted and
boots the old slot. Nothing calls that function today. Once OTA exists, a
USB-flashed image is not pending, so this only affects OTA boots.

USB flashing is unaffected: PlatformIO's upload also writes a blank
`ota_data_initial.bin` at 0xF000 (`espidf.py`, "Process OTA partition"), so after
`pio run -t upload` the board always boots the USB image in `ota_0`, not pending,
whichever slot an earlier OTA had used.

**`ota_boot_check()`** runs in `app_main` right after `settings_init()` (before
the display):
- If the running partition is `PENDING_VERIFY`, start the health watchdog.
- No boot counter. eink's `OTA_MAX_UNCONFIRMED_BOOT_ATTEMPTS` (3) exists because
  its frames deep-sleep between attempts. Here the second reset while pending
  already makes the bootloader revert, so a counter above 1 can never be reached.
- Detect a completed rollback: NVS `ota_pending` names a version, but the running
  version is the `ota_from` one. Record it with the reason, show the toast, and
  skip that version for automatic updates. The first rollback skips it for 24
  hours, which covers an Internet or router outage right after the reboot; a
  second rollback skips it until a newer release appears. A manual
  `ota install` always overrides.

**Healthy** means all of the following within 5 minutes of boot:
1. `display_start()` returned true, if the previous firmware had a display (NVS
   `had_display`, so a board without a panel is not penalised), and `ui_start()`
   returned.
2. Wi-Fi got an IP. The update was downloaded over Wi-Fi seconds earlier, so
   failing now is most likely a regression.
3. The manifest was fetched over TLS and its signature verified. This proves the
   new image can update itself again, which is the property that matters most.
4. 60 s of uptime without a reset.

Then call `esp_ota_mark_app_valid_cancel_rollback()`, clear `ota_pending` and
`ota_boots`, and log it. If the 5 minutes pass without all four, call
`esp_ota_mark_app_invalid_rollback_and_reboot()`.

Not gated on speakers or Plex: HomePods and the Plex server can be off at night,
and a good build must not roll back because of that.

## 6. Update source, versions, channels

- **Repo.** `github.com/matthewfcarlson/vyknoll` is public (the API answers 200
  without auth), so no token is needed on the device.
  - Use `https://github.com/matthewfcarlson/vyknoll/releases/latest/download/manifest.json`,
    not the REST API. It is not counted against the 60 requests/hour
    unauthenticated API limit, and "latest" already excludes drafts and
    prereleases, so it is the **stable channel**.
  - Asset names must not contain the version, so the URL stays fixed.
  - If the repo ever goes private, the device would need a fine-grained token in
    NVS and the API asset endpoint (`Accept: application/octet-stream`). Simpler
    then: mirror the release to the NAS.
- **Override.** NVS `ota_url`, settable from the console. It can point at a
  manifest on the NAS or a laptop (`python3 -m http.server`), which also serves
  testing. Plain HTTP is acceptable there because of the signature, but log a
  warning.
- **Manifest** (`manifest.json`, generated in CI):
  ```json
  {"board":"matouch-s3-4in","version":"0.3.0","size":1787184,
   "sha256":"<hex>","sig":"<base64 r||s>","url":"firmware-matouch-s3-4in.bin"}
  ```
  Where the image comes from:
  - From the default GitHub source, the device fetches
    `releases/download/v<version>/firmware-matouch-s3-4in.bin`, built from the
    manifest's version. It does not use `latest/download/...`: a release
    published between the two requests would otherwise pair one release's
    manifest with another's image. That would only end in a harmless
    `sha_mismatch`, but this avoids it.
  - From an `ota_url` override, `url` is resolved against the configured
    manifest URL, not the redirected one, so a NAS mirror works unchanged.

  Parse the manifest with cJSON (`json` is already in `PRIV_REQUIRES`).
- **Version forms.** Tags and `esp_app_desc_t.version` carry the `v`: `v0.3.0`.
  The manifest and the signed text carry it without: `0.3.0`, as in eink.
  The firmware strips one leading `v` before comparing, in one function
  (`ota_parse_version`).
- **Running version.** `esp_app_get_description()->version`. IDF fills it from
  `git describe` at CMake configure time, so a tag build gives `v0.3.0`.
  - PlatformIO keeps its CMake configuration, so a local build's version string
    goes stale. The `firmware.bin` linked at 08:07 today (HEAD was then
    `3f84ca7`) still says `8e7ad11-dirty`, from the 07:58 configure.
  - CI always configures fresh. For the local USB build in checklist step 8,
    delete `.pio/build/matouch-s3-4in` first.
- **Version grammar.**
  - Releases: `vX.Y.Z` and `vX.Y.Z-rc.N`, compared numerically. An `-rc` is
    lower than the same version without it: `v0.3.0-rc.1` < `v0.3.0` < `v0.3.1`.
  - Dev builds: anything else, such as `v0.3.0-4-gabc1234`, a `-dirty` suffix, or
    a bare hash.
  - A board running a dev build never installs automatically. The periodic check
    only logs "v0.3.0 available". This keeps the shared board on whatever was
    flashed locally until someone runs `ota install`.
  - A board on an `-rc` does auto-update to the final release.
- **Channel and pin.** NVS `ota_mode`: `auto` (default; latest stable),
  `notify` (check and show, but never install unasked), or `off`, plus
  `ota_pin=<version>` (stay on it; install it if it differs).
  - A beta channel is not worth it for one board. Publish a prerelease
    `v0.3.0-rc.1` and install it explicitly with `ota install v0.3.0-rc.1`, which
    reads `releases/download/<tag>/manifest.json`.

## 7. CI: `.github/workflows/release-firmware.yml`

Trigger: push of tags `v*.*.*`. Permissions: `contents: write`. `build.yml` stays
as is (its comment already anticipates this file).

Steps:
1. `actions/checkout@v4` with `fetch-depth: 0`, so `git describe` sees the tag.
2. Python 3.12 and `pip install platformio==6.2.0`. Pin it: `build.yml` installs
   whatever is latest. The platform is already pinned in `platformio.ini`
   (`espressif32@6.13.0`, IDF 5.5.x), and `dependencies.lock` is committed. Use
   the same cache key as `build.yml`.
3. `pio run -e matouch-s3-4in`.
4. Checks (fail the release if any fails):
   - The generated `sdkconfig.matouch-s3-4in` has
     `CONFIG_VYKNOLL_WIFI_SSID=""`, `_PASSWORD=""`, `_PLEX_URL=""`,
     `_PLEX_TOKEN=""`.
   - The app description version in `firmware.bin` equals the tag. The
     `esp_app_desc_t.version[32]` field is at file offset 48 (24-byte image header
     plus 8-byte segment header, then 16 bytes into the description). Confirmed:
     `xxd -s 48 -l 32` on today's build shows `8e7ad11-dirty`. Read it with a few
     lines of Python.
   - If the build modifies a tracked file (for example the component manager
     rewriting `dependencies.lock`), `git describe` adds `-dirty` and this check
     fails. That is the first thing to look at when it does.
5. Rename and package:
   - `firmware-matouch-s3-4in.bin` (the OTA image).
   - `vyknoll-matouch-s3-4in-full.bin` for USB recovery: `esptool.py merge_bin`
     of the bootloader at 0x0, partitions at 0x8000, `ota_data_initial` at
     0xF000, and the app at 0x20000.
6. Sign with `node tools/fw_sign.mjs sign` using the `OTA_SIGNING_KEY` secret
   (fail if it is not set), then verify against the committed public key, then
   write `manifest.json`. Same pattern as eink's "Sign firmware" step.
7. `softprops/action-gh-release@v2` uploads `manifest.json`,
   `firmware-matouch-s3-4in.bin` and the full image, with
   `generate_release_notes: true`. Tags with `-rc` are marked `prerelease: true`,
   so `latest` skips them.

Release flow: commit, then `git tag v0.3.0`, then `git push --tags`. Within about
4 hours the board installs it the next time it is idle; `ota check` makes it
happen now.

Build changes: add `app_update`, `esp_partition`, `mbedtls` and `esp_app_format`
to `PRIV_REQUIRES` in `firmware/src/CMakeLists.txt`, and `ota.cpp` to `SRCS`.
After that, `touch CMakeLists.txt` (see CLAUDE.md).

## 8. Console, UI, logs

Console (`console.cpp` `run()`; also add these to `help`):
- `ota` or `ota status`: running version and partition, the state of both slots
  (`esp_ota_get_state_partition`), the mode or pin, the last check time and
  result, the staged version, the skip list, and the last error.
- `ota check`: fetch the manifest now and print what would happen.
- `ota install [version]`: fetch, verify and stage, then reboot when idle. With
  `now`, reboot right after staging; still refused while playing.
- `ota mode auto|notify|off`, `ota pin <version>|none`, `ota url <url>|default`.
- `ota rollback`: `esp_ota_mark_app_invalid_rollback_and_reboot()` if the other
  slot is valid (`esp_ota_check_rollback_is_possible`).
- `ota testfail`: an NVS flag that makes the next pending boot skip the health
  check (rollback testing).

UI (`ui.cpp`):
- An "About" sheet, opened by a long press on the room button (`build_main`
  makes it; no new chrome on the main screen). It shows the version, "Up to date,
  checked 2 h ago", or "v0.3.0 available" with an **Install** button, plus a
  **Check now** button.
- The buttons only post to the OTA task's queue. The LVGL task never does flash
  or network work itself.
- `refresh()` shows the post-update and rollback toasts, plus the full-screen
  "Restarting" message from section 2.

Logs: tag `ota`, one `ESP_LOGI` per step (check, offer, signature ok, bytes and
time, staged, reboot). Errors use stable tokens (`http_404`, `bad_sig`,
`sha_mismatch`, `not_newer`, `wrong_board`, `aborted_playing`, `ota_end_<err>`),
as eink does. The last result and its time go in NVS (`ota_last`) for
`ota status`. There is no remote reporting; with the 64 KB coredump partition
from section 0, a crash after an update can be read over USB
(`idf.py coredump-info`).

## 9. Test plan

The board is shared: agree on a time before reboot or rollback tests, and keep
speakers at volume 0 or stopped.

Host or no hardware:
- `fw_sign.mjs` sign and verify round trip, and the CI "verify" step.
- Version comparison and manifest parsing: build them as plain C++ in
  `tools/host_sender` (as the decoder self-check does), with cases like `v0.10.0`
  greater than `v0.9.9`, `-rc` ordering, junk, and missing fields.
- Run the release workflow on a throwaway `v0.0.1-rc.1` tag (a prerelease).

On the board, using a local server (`ota url http://<laptop>:8000/manifest.json`
and a test key pair):
1. Good update, from a USB-flashed `v0.1.0` to `v0.1.1`: it stages, reboots when
   idle, and marks itself valid. `ota status` shows both slots.
2. Bad signature, wrong board, older version, SHA mismatch (truncated or
   flipped .bin), and 404: each is refused, the slot is not set as boot, and the
   error token is logged.
3. Server killed mid-download: aborted, still running, retried at the next check.
4. A tag placed or `play` run mid-download: aborted within a chunk, and playback
   starts normally. Check `heap` minimum internal RAM during the download, both
   idle and in the abort case.
5. Playing when the image is staged: no reboot until 10 minutes idle and 2
   minutes without touch. Then the "Restarting" screen, then the "Updated" toast.
6. Display during flash writes: photograph the screen with the camera recipe in
   CLAUDE.md, and watch `lcd` frames/s.
7. Rollback, bootloader path: a test build that panics in `app_main`. After the crash
   reset the bootloader boots the old slot, and `ota status` shows the version as
   aborted and skipped.
8. Rollback, app path: `ota testfail`, then update. Five minutes later it is
   back on the old version with the "Update failed" toast.
9. Power cut during `PENDING_VERIFY` (unplug within 60 s): rolls back. Document
   this as expected.
10. Migration: flash the OTA-capable build over USB on the current board. Wi-Fi
    and Plex keep working. Then update OTA to a CI build with empty Kconfig
    strings, and Plex still works.
11. Credentials erased (`nvs_flash_erase` from a test command): the setup screen
    appears, `wifi set`/`plex token` over the console work, and the token is not
    echoed or logged.

## 10. Implementation checklist (in order)

| # | Step | Size |
|---|---|---|
| 1 | Secrets to NVS: accessors in `settings.*`, seed-if-absent plus the `esp_wifi_get_config` fallback, replace `CONFIG_VYKNOLL_*` in `main.cpp`/`plex.cpp`/`art.cpp`, console `wifi set`/`plex url`/`plex token`/`config` with echo masking, `console_start()` before the Wi-Fi wait | M (about 200 lines) |
| 1b | USB-flash the step 1 build, still from the current local sdkconfig, so the Kconfig secrets are still filled in. Check that `config` shows the SSID, the Plex URL and "token: set" from NVS. Only after that may the sdkconfig be deleted: the Plex token has no other fallback | - |
| 2 | Partition table: carve a 64 KB `coredump` partition out of `storage`; `CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH`. Delete the sdkconfig to regenerate it. The secrets are already in NVS from step 1b | S |
| 3 | `tools/fw_sign.mjs` (copy and adapt), key generation, `firmware/src/ota_signing_key.h`, `OTA_SIGNING_KEY` secret | S |
| 4 | `ota.cpp`: manifest fetch and parse, signature verification, version comparison, streaming download into the inactive slot, redirects, abort on play, `cache_hold()` | L (about 400 lines) |
| 5 | Boot health and rollback: `ota_boot_check()`, NVS counters and skip list, health watchdog, `mark_valid` | M |
| 6 | Idle scheduler and staged reboot: `player_idle_since()`, LVGL inactivity, "Restarting" screen and toasts | M |
| 7 | Console `ota ...` commands | S |
| 8 | USB-flash this build on the board: tag `v0.1.0` on a clean tree, `rm -rf .pio/build/matouch-s3-4in`, then `pio run -t upload`. It brings the new partition table and is the last required USB flash | - |
| 9 | `release-firmware.yml`: pinned pio, secret and version checks, sign, manifest, merged image; first a `v0.1.1-rc.1` prerelease installed by hand | M |
| 10 | On-device tests from section 9, then `v0.1.1` as the first real automatic update | M |
| 11 | UI "About" sheet with Check now / Install | S-M |
| 12 | Later: an on-screen Wi-Fi setup, Plex PIN linking, `CONFIG_MBEDTLS_DYNAMIC_BUFFER` if RAM is tight | - |

Also update CLAUDE.md (secrets now in NVS; the release flow) when steps 1 and 9
land.

## Decisions (2026-12-08)

- Check every 4 hours (plus or minus 30 minutes).
- Updates install on their own (`auto`), protected by the rollback in section 5.
- A 64 KB `coredump` partition comes out of the unused `storage` partition.
- A long press on the room button opens the About sheet.
- Plex is linked with a code shown on screen (Plex PIN linking: the board shows
  a 4-character code, the user approves it at plex.tv/link). This becomes part
  of the setup work in section 1 rather than "later"; the USB console stays as
  a fallback.
- The signing private key lives in this repo as a gitignored file (for
  example `firmware/ota_signing_key.pem`, added to `.gitignore` before it is
  generated), plus the `OTA_SIGNING_KEY` repository secret for CI. A
  gitignored file is not backed up by git: losing the laptop and the secret
  together means the next update goes over USB with a new public key.
