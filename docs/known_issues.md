# Known issues and deliberate limitations

An honest list of what this firmware does not do, does badly, or does only under
conditions worth knowing about in advance. Where something is a deliberate trade-off
rather than a bug, the reasoning is included so you can decide whether it is a
trade-off you also want to make.

Contents:

1. [Face detection is disabled in the default build](#1-face-detection-is-disabled-in-the-default-build)
2. [Resolutions above QXGA are not offered](#2-resolutions-above-qxga-are-not-offered)
3. [Streams and the WebSocket have no authentication](#3-streams-and-the-websocket-have-no-authentication)
4. [Telegram TLS does not validate the server certificate](#4-telegram-tls-does-not-validate-the-server-certificate)
5. [Gallery previews are full-size JPEGs](#5-gallery-previews-are-full-size-jpegs)
6. [AVI recording is not wired up](#6-avi-recording-is-not-wired-up)
7. [Stubbed endpoints for hardware this board does not have](#7-stubbed-endpoints-for-hardware-this-board-does-not-have)
8. [The person detection model is not in this repository](#8-the-person-detection-model-is-not-in-this-repository)
9. [Frames larger than 768 kB are dropped](#9-frames-larger-than-768-kb-are-dropped)
10. [Notification text is Czech only](#10-notification-text-is-czech-only)
11. [Smaller deliberate constraints](#11-smaller-deliberate-constraints)
12. [Toolchain: arduino-esp32 3.3.x, face detection unavailable](#12-toolchain-arduino-esp32-33x-face-detection-unavailable)
13. [Large single flash writes can kill the chip on some boards](#13-large-single-flash-writes-can-kill-the-chip-on-some-boards)
14. [/api/status reports configuration, not live sensor state](#14-apistatus-reports-configuration-not-live-sensor-state)
15. [No illumination output, and auto exposure leaves faces dark against a bright background](#15-no-illumination-output-and-auto-exposure-leaves-faces-dark-against-a-bright-background)

---

## 1. Face detection is disabled in the default build

`-DINCLUDE_FACE_DETECT` is **commented out** in `platformio.ini`. A stock build has
no face detection task, and `/api/status` omits `face_detected`, `face_count`,
`face_event_count` and `face_inference_ms` (the `face_detect_*` settings keys are
still accepted and reported — they are simply inert).

### Why — two independent reasons

`src/face_detect.cpp` uses `HumanFaceDetectMSR01` and `HumanFaceDetectMNP01` from
esp-dl's old `dl_lib` API.

**1. The dependency is dead upstream (verifiable).** The `dl_lib` API is deprecated and
arduino-esp32 **removed these headers entirely in v3.1+**
([arduino-esp32#10881](https://github.com/espressif/arduino-esp32/issues/10881));
Espressif moved to esp-dl v3.x, which takes ONNX models and is ESP-IDF-only. The previously pinned
`espressif32@6.12.0` (Arduino core 2.0.17) is the **last** version where this module
compiles at all, and the library is unmaintained there. So this code has no future
regardless of whether it currently works.

**2. It costs ~660 kB of flash** — 67.1 % of the app partition with it, 45.9 % without.
On a board that also has to fit an Edge Impulse model and two OTA slots, that is reason
enough on its own.

### What was observed — and what is not verified

Beyond the two reasons above there is a **single crash report**, recorded on this
hardware in **April 2026**:

```
Guru Meditation Error: Core 0 panic'ed (LoadStoreError)
  in tie728_s16_depthwise_conv2d_hwc1_relu_loop
  EXCVADDR = 0x431d13f0     <- I-cache region, i.e. a corrupted pointer
```

It was reported to reproduce on the first motion event that wakes the cascade. A 16-byte
alignment fix for the decode buffer is in place (`heap_caps_aligned_alloc(16, …)`,
because the tie728 SIMD kernels need 16-byte-aligned input and plain `ps_malloc` is only
4-byte aligned) — necessary, but reportedly not sufficient.

**Treat this as an observation, not a general property of the code.** It has not been
re-verified since, it is a single data point on one board, and this exact signature (the
s16 variant with EXCVADDR in the I-cache window) is not publicly reported by anyone else.
If you enable the flag and it runs fine for you, that does not contradict anything
written here — reasons 1 and 2 stand on their own.

The surrounding family of failures *is* reported upstream, which is why the report is
plausible rather than dismissed —
[esp-who#69](https://github.com/espressif/esp-who/issues/69),
[esp-dl#237](https://github.com/espressif/esp-dl/issues/237) and
[arduino-esp32#9671](https://github.com/espressif/arduino-esp32/issues/9671) —
fragility and crashes in `dl_matrix3d_init_bias` after tens of seconds of running.

Fixing it inside this project would mean rewriting `dl_lib` or migrating to the new
esp-dl. So the code stays, builds cleanly, and stays off: **a default build must not
ship a task that panics.**

### Turning it on anyway

Not possible on the current toolchain (arduino-esp32 3.3.x, §12): the build stops at
an `#error`. What follows applies only to a checkout on the old 2.0.17 core
(`platform = espressif32@6.12.0`). There, uncomment one line in `platformio.ini`:

```ini
-DINCLUDE_FACE_DETECT
```

Expect the crash above. It also costs flash:

| Build | Application image | Share of the 3 MB app partition |
| --- | --- | --- |
| Default (no face detection) | ~1.44 MB | **45.9 %** |
| With `-DINCLUDE_FACE_DETECT` | ~2.11 MB | **67.1 %** |

Roughly 670 kB of esp-dl model weights and kernels, for a feature that does not
survive its first detection.

### The path forward

Train a **FOMO face model** in Edge Impulse — the same pipeline already used for
person detection (`docs/fomo_setup.md`), just a different dataset — and run it
through the existing `src/person_detection.cpp` machinery. That removes the dead
`dl_lib` code path. The firmware already runs on arduino-esp32 3.3.x (§12); until a
FOMO face model exists, face detection is simply unavailable there.

---

## 2. Resolutions above QXGA are not offered

`POST /api/settings` clamps `frame_size` to `FRAMESIZE_QVGA` … `FRAMESIZE_QXGA`, i.e.
**5 … 17** (the API numbering is the 2.0.x `framesize_t`, see `include/config.h`).
QXGA (2048×1536) is the largest size an OV3660 has; it was tested on core 3.3.9 at
JPEG quality 12 and holds ~11 fps with no capture errors. The ring slots are 768 kB
(`MAX_FRAME_SIZE`) so such a frame is not dropped as oversize.

Sizes 18–21 (QHD, WQXGA, P_FHD, QSXGA) stay blocked: they belong to the 5 MP PY260
and were never tested on this driver, and a persisted bad value can boot-loop the
device. The old 2.0.17 driver produced 0 fps above UXGA; that limit is gone.

Caveats of the large sizes: with `jpg2rgb565` the on-device motion decode of a QXGA
frame takes about 0.65 s while A12 streams (2.4.0, core 1; on core 0 in 2.3.0 it was
1.4-1.7 s under the same load, see `/api/tasks`), so motion runs at ~1.2 Hz there
(detection is normally done by A12 from the stream). The unreleased DC-only motion
decoder cuts that decode to 270-340 ms (measured). Each ring slot,
detection copy buffer and stream copy is bigger, so free PSRAM drops by ~2 MB.

## 3. Streams and the WebSocket have no authentication

* **Port 81 in full**: `/stream`, `/detection-stream`, `/snapshot`. Open by default;
  the setting `stream_auth` (Settings > Security, API `stream_auth`) turns on HTTP
  Basic with the admin credentials for the streams and snapshot. With it off,
  anyone who can reach TCP 81 can watch the video.
* **`/ws` on port 80**: broadcasts a complete `/api/status` document every 2 seconds
  to any client that connects.
* **A long list of read-only endpoints on port 80**, including `/api/status`,
  `/api/snapshot` and `/frame`. (`/log`, `/api/events` and `/api/wifi/scan` need
  Basic Auth since the 2026-11 review.)

`docs/API.md` §8 enumerates exactly what that leaks (live video, MAC, SSID list,
crash history, MQTT broker address and username, event log, serial log) and what it
does not (no tokens, no passwords).

### Why

For port 81 the check is optional and off by default: MJPEG consumers vary wildly in
whether they can carry credentials, and A12's detection consumer would need them too,
so turning it on is a per-deployment decision.

For `/ws` it is a deliberate trade-off recorded in `setupWebSocket()`: browsers
inconsistently forward cached Basic Auth to a WebSocket upgrade handshake — Safari
omits it, Chrome and Firefox vary by version — so enforcing auth there left the
dashboard stuck at “Connecting…” even after a successful HTTP login. The socket
carries only non-secret status, and every mutating operation goes through an
auth-protected POST.

### Mitigation

Network-level only: keep the camera off untrusted segments, and terminate TLS plus
authentication in a reverse proxy if the stream has to leave the LAN. The device
itself speaks plain HTTP — there is no HTTPS listener.

Also note that **empty credentials disable authentication entirely**: if
`http_user` or `http_pass` is an empty string, `requireAuth()` returns true for
everything.

---

## 4. Telegram TLS does not validate the server certificate

`src/telegram.cpp` calls `client.setInsecure()` on every `WiFiClientSecure` it
creates — four call sites: `sendTextSync()`, `sendPhotoSync()`,
`checkTelegramUpdates()` and `registerBotCommands()`. The TLS session is encrypted
but the peer is unauthenticated: no CA bundle, no certificate pinning, no hostname
verification.

### Threat model

* **Protected against**: passive eavesdropping. Somebody sniffing your LAN or
  upstream link sees a TLS session to `api.telegram.org`, not your bot token or your
  images.
* **Not protected against**: an active man-in-the-middle who can redirect
  `api.telegram.org` (DNS spoofing, a hostile router, ARP poisoning, a compromised
  upstream). Such an attacker terminates the TLS session themselves and obtains the
  **bot token in the request URL** — which is full control of the bot: reading your
  camera's messages, and sending anything to your chat.

### Why there is no pinning

1. **Rotation.** Telegram's certificate chain changes. A pinned leaf or
   intermediate turns every renewal into a silent notification outage on every
   deployed device — the worst failure mode for a security camera, because it fails
   quiet.
2. **Cost.** Verifying against a CA bundle needs the root chain in flash and adds
   heap pressure to a handshake that already competes with camera buffers and the
   async server on a fragmented 300-ish kB DRAM budget. `getMaxAllocHeap()` is
   already the number that predicts handshake failures on this board (it is logged
   every 30 s for exactly that reason).
3. **The realistic threat here is not MitM.** This is a LAN device whose whole HTTP
   surface is unauthenticated video (§3). An attacker positioned to MitM its
   outbound TLS can already watch the stream directly on port 81. Certificate
   validation would be hardening the strongest link in the chain.

If your deployment has a different threat model, the fix is localized: replace
`setInsecure()` with `setCACert()` and a pinned root, and accept the rotation
maintenance.

**MQTT is different.** `src/mqtt_handler.cpp` does validate, *if* you give it
something to validate against: with `mqtt_tls_enabled` set, it loads `/ca.pem` from
LittleFS and calls `setCACert()`; only when that file is absent does it fall back to
`setInsecure()`. So for MQTT, certificate validation is opt-in and available. Upload
`data/ca.pem` before `pio run -t uploadfs` (the file is gitignored).

---

## 5. Gallery previews are full-size JPEGs

`gallery.html` shows previews of the images on the SD card by fetching each one
through `GET /api/sd/download` — the **complete** file. A grid of twelve UXGA
captures is 2–3 MB over the wire, served by a single-core-bound async web server
from an SPI-attached SD card.

### Why

The firmware cannot generate thumbnails. Producing one means a full JPEG decode plus
a downscale plus a re-encode per file — several hundred milliseconds and a large
PSRAM working set each, on a device whose capture task, three detection tasks and
two MJPEG streams are already competing for the JPEG decoder (which has to be
serialized behind `cameraDecodeLock()` because tjpgd is not reentrant). Doing it on
demand would stall the browser; doing it at capture time would double the write cost
of every detection event and need a cache directory to invalidate.

The UI says so out loud rather than pretending otherwise:

> The device cannot generate thumbnails, so every preview is the full JPEG.

### Mitigations in place

* **Pagination**: `PAGE_SIZE = 24`, and only the current page's rows exist in the
  DOM at any time.
* **Lazy loading**: an `IntersectionObserver` sets `img.src` only when a row scrolls
  into view, with `loading="lazy"` as the fallback for browsers without it.
* **A toggle**: “Show thumbnails” can be switched off (persisted in
  `localStorage`), leaving a placeholder and a click-to-open button, which is the
  right mode on a slow link.

---

## 6. AVI recording is not wired up

`src/avi_writer.cpp` compiles (`-DINCLUDE_AVI_WRITER` is enabled) and is a correct
RIFF/AVI 1.0 MJPEG muxer as far as it goes — but **nothing calls it**. There is no
recorder module. `POST /record` always answers:

```json
{"success":false,"message":"AVI recording is not enabled on CamS3 yet"}
```

with HTTP `501`. `/api/status` reports `"is_recording": false` as a hardcoded stub,
and the `recording_started` / `recording_stopped` event types exist in the event log
enum but are never emitted. The `/recordings` directory is created on the SD card at
boot and stays empty; it is in the SD path whitelist so a future recorder needs no
API changes.

### The header is also incomplete

`begin()` sets `dwFlags = 0x10` (`AVIF_HASINDEX`) in the `avih` header, but `end()`
never writes an `idx1` chunk — it only patches the RIFF size, `movi` size,
`dwTotalFrames` and `strh.dwLength`. Any file produced by this muxer today would
therefore *claim* to have an index and not have one.

Most players cope (VLC and ffmpeg rebuild the index by scanning `movi`), but
strict readers may reject the file or refuse to seek. Whoever wires up the recorder
must either accumulate `(offset, size)` per frame and emit a real `idx1`, or clear
the `AVIF_HASINDEX` flag. The second option is a two-character change and honest;
the first is what a real recorder should do.

---

## 7. Stubbed endpoints for hardware this board does not have

| Endpoint | Always returns |
| --- | --- |
| `GET /audio-status` | `{"enabled":false,"available":false,"reason":"audio_not_enabled"}` |
| `GET /ir-status` | `{"ir_led_state":false,"auto_mode":false,"available":false}` |
| `POST /ir-control` | `{"success":true,"ir_led_state":false,"available":false}` |

`POST /ir-control` accepts and discards any body. It requires Basic Auth but not a
CSRF token, which is safe precisely because it mutates nothing.

Related hardcoded stubs in `/api/status`: `ir_led` (always `false`),
`is_recording` (always `false`), `motion_telegram_video` (always `false`),
`telegram_queue_depth`/`telegram_sent`/`telegram_fail`/`telegram_drops` (always
`0`), `telegram_queue_ready`/`telegram_task_ready` (always `true`),
`telegram_uploading` (always `false`).

### Why they exist at all

The M5Stack Unit CamS3 has **no IR LED, no ambient light sensor and no microphone**.
These routes exist so a dashboard or integration written against a board that does
have them gets a well-formed “not available” instead of a 404 that it may treat as
“device offline”. The Telegram counters are the same story: parity with another
firmware's status document, not measurements. Nothing in this build increments them.

One field deserves calling out because its name lies: **`ambient_light_lux` is not
lux.** It is the motion detector's average frame brightness, 0–255. `camera_profile`
(`NIGHT` / `DUSK` / `DAY`) is derived from it with thresholds of 15 and 40 on that
same 0–255 scale.

---

## 8. The person detection model is not in this repository

`lib/ei-person-fomo/` is in `.gitignore`. A fresh clone with the default flags
**will not build**:

```
error: "Edge Impulse FOMO model not found in lib/ei-person-fomo/. Export your
model as an Arduino library (see docs/fomo_setup.md), or comment out
-DINCLUDE_PERSON_DETECT in platformio.ini to build without person detection."
```

### Why

An Edge Impulse Arduino export is ~24 MB and 1300+ generated files (the EI SDK plus
a vendored TensorFlow Lite Micro). Committing it would bloat every clone forever,
bury real changes under generated diffs, and publish one specific trained network as
if it were part of the firmware.

The hard `#error` is also deliberate. A silent no-op would be worse: you would flash
a camera that quietly never detects anyone and only find out weeks later.

Two ways forward: follow `docs/fomo_setup.md` to bring your own model, or comment out
`-DINCLUDE_PERSON_DETECT` in `platformio.ini`. Everything else around the model —
the motion cascade, JPEG decode, resize, contrast normalization, the tracker, the
three-state `NONE`/`UNCERTAIN`/`CONFIDENT` decision, the Telegram and MQTT paths —
is in this repository.

---

## 9. Frames larger than 768 kB are dropped

`MAX_FRAME_SIZE` in `src/camera_manager.cpp` is 768 kB per ring-buffer slot
(3 slots, PSRAM; 256 kB before v2.3.0, 512 kB in v2.3.0). 512 kB still let a QXGA
camera at quality 12 drop about one frame a day on a bright, detailed midday scene;
768 kB is above the driver's own QXGA JPEG buffer (width x height / 5, ~614 kB).
The capture task publishes a frame only `if (fb->len <= MAX_FRAME_SIZE)`. An
oversized frame is skipped and counted in `ringDroppedFrames` (`ring_dropped` in
`/api/status` and `/health`, with `ring_oversize` for the oversized subset); the
first and every 50th are logged. The same `ring_dropped` counter also covers the
case where every slot is held by a reader. `/health` raises `frames being dropped`
only for that ring-full case (a drop within the last 65 minutes); oversize drops
raise `oversize frames (raise jpeg quality number or lower resolution)` and only
when more than 10 happen within 65 minutes, so a rare oversize frame no longer marks
the device degraded.

### When it bites

Extreme resolution/quality combinations (e.g. QXGA 2048×1536 or UXGA 1600×1200 at
very high JPEG quality like 2–4 on a detailed, high-contrast scene). The symptom is
a stream that stutters or freezes while `capture_fps` stays healthy, because
capture *is* working — the frames just never reach the ring buffer, and every
consumer (both MJPEG streams, all three detectors, `/api/snapshot`, timelapse,
`/save_frame`) reads exclusively from the ring.

### Workaround

Raise `jpeg_quality` (numerically higher = more compression = smaller frames). The
default of 8 keeps UXGA frames comfortably under the limit, and QXGA at quality 12
fits with ample headroom. If you need even larger frames, you can raise `MAX_FRAME_SIZE`
(defined from `IMG_JPEG_COPY_MAX` in `include/image_utils.h`) further — the cost is
3 × the increase in PSRAM for the ring plus the same increase once for each per-task
JPEG copy buffer (motion, person, timelapse), of the 8 MB.

---

## 10. Notification text is Czech only

Every string the firmware sends outward is Czech, hardcoded: Telegram captions,
command replies, the boot message, the `/ticho` (mute) confirmations.
`include/cz_text.h` exists specifically to get Czech plural agreement right
(`1 osoba` / `3 osoby` / `7 osob`), which is not a structure that generalizes to a
translation table.

The **web UI** is separate and does have i18n (`data/www/i18n.js`, English and
Czech). Only the outbound notifications are monolingual.

Changing this means either accepting English-only captions (delete `cz_text.h` and
the `czPlural()` calls) or building a real message catalogue in the firmware. There
is no language setting today.

---

## 11. Smaller deliberate constraints

Things that are limits rather than bugs, worth knowing before you file an issue.

**One MJPEG client at a time per stream port.** Each stream server is a single
`esp_http_server` task; an open stream occupies it, so further requests on that port
wait until it closes. That is why there are two: analytics (A12) hold
`:81/detection-stream`, people watch `:82/stream`, and neither waits for the other.
A second viewer on port 82 still waits for the first. `:81/stream` remains for
existing setups but queues behind A12 — point viewers at `stream_url` from
`/api/status`, which names port 82. A dropped peer is noticed after ~2 s idle (socket
`MSG_PEEK` probe); use port 80 `/api/snapshot` for stills while a stream is open.

**Telegram silent mode is lost on reboot.** `/ticho <minutes>` suppresses
notifications until a `millis()` deadline held in RAM only. This is intentional: a
crash or power cycle cancels the silence rather than accidentally muting a security
camera for hours. `/ticho` with no argument is a permanent mute and *is* persisted.

**Event log timestamps are uptime, not wall clock.** Entries carry `uptime_s`
(seconds since **that** boot), so values reset across reboots. Correlate with the
`boot` entries in the same list. Capacity is `EVENT_LOG_SIZE` = 100 entries in a RAM
ring mirrored to `/events.jsonl`, and `detail` is capped at 48 bytes.

**`/log` holds 100 lines of 256 characters.** A PSRAM ring, ~25 kB. Anything older
is gone, and only output written through `logCapture()` appears — a module calling
`Serial.printf()` directly is invisible to `/log` and `/log-viewer`.

**Core dumps are decoded off the device.** The partition table reserves 64 kB for
them; `/api/status` reports `coredump_present` and `coredump_size`,
`GET /api/coredump/summary` gives the crashing task, PC and backtrace, and
`GET /api/coredump` downloads the raw ELF dump. Turning addresses into source lines
needs the ELF of the exact build that crashed (`app_elf_sha256` in the summary;
8 hex digits on core 3.x, 16 on 2.0.x), so keep the `firmware.elf` of every build you
flash.

**All numeric settings are range-checked** by `sanitizeConfig()`, both when
`POST /api/settings` applies them and when `config.json` is loaded, so a hand-edited or
older file cannot persist an out-of-range value (a `telegram_poll_interval` above the
task watchdog limit used to boot-loop the device).

**`http_pass` shorter than 4 characters is ignored**, not rejected: the
request still returns `{"success":true}` and the password is unchanged, but the key is
now listed in the `ignored` array. Same for an over-long `http_user` or an invalid
`hostname` (`[a-z0-9-]`, 1-32 characters).

**Zones are capped at 8, with 4 rectangles each.** Rectangles beyond the fourth are
**silently dropped**, not rejected. Zone names are the primary key and are truncated
to 23 usable characters. `color` is a UI hint the firmware never reads.

**Streams never repeat a frame,** so stream frame rate is bounded by capture rate.
With the default `idle_fps = 1`, a newly connected viewer can wait up to a second
for its first frame before the rate climbs to `active_fps`.

**A factory reset does not clear secrets.** `POST /api/reset` clears
`/config.json`; WiFi credentials, the HTTP password, the Telegram token and chat id
and the MQTT credentials live in AES-256-CTR-encrypted NVS, which is a separate
store. Use `POST /api/secrets/clear?target=telegram|mqtt` for those, and note that
there is no endpoint at all to clear the stored WiFi password.

**The default admin password is not auto-randomized.** It stays
`DEFAULT_HTTP_PASS` until you change it; the firmware logs a warning at boot and
`/api/status` reports `default_password: true`, which drives a banner in the UI. A
generated password was rejected deliberately — a user without a UART connection
would be locked out of their own camera.

---

## 12. Toolchain: arduino-esp32 3.3.x, face detection unavailable

`platformio.ini` uses the pioarduino platform 55.03.39, i.e. arduino-esp32 **3.3.9**
on ESP-IDF 5.5. The move from 2.0.17 was forced by newer Unit CamS3 5MP units that
carry a MEGA_CCM sensor module (PID 0x039E): the esp32-camera component in 2.0.x
cannot probe it ("Camera probe failed 0x105"), the one in 3.3.x can.

What that costs and changes:

* **Face detection cannot be built** (§1). esp-dl's `dl_lib` detector is gone from
  core 3.1+; `-DINCLUDE_FACE_DETECT` now stops at an `#error` that points here. The
  code is kept for whoever ports it to a FOMO face model.
* **`frame_size` numbers are unchanged on the wire.** esp32-camera 3.x inserted two
  sizes into `framesize_t`, so the driver's 13 is now HD. `config.json`, the API, the
  UI and A12 keep the 2.0.x numbering (13 = UXGA); `cameraFrameSizeFromApi()`
  converts at the driver boundary.
* **MEGA_CCM sensors** take a different settings path (`applyConfigToCamera()`):
  different value ranges, no raw register access (`/api/sensor` reports no data),
  and only QVGA / VGA / HD / UXGA among the offered sizes — others round down.
* `lib_ldf_mode = chain`, not `deep+`: deep+ evaluates `#if SOC_WIFI_SUPPORTED`
  without sdkconfig.h and drops the Network library that WiFi and AsyncTCP need.

---

## 13. Large single flash writes can kill the chip on some boards

On at least one unit, `pio run -t upload` (esptool) writes the small regions —
bootloader, partition table, otadata — and verifies them, then fails on the first large
write with `A fatal error occurred: The chip stopped responding` or `Packet content
transfer stopped`. `esptool erase_flash` fails the same way, and `dmesg` shows the USB
device re-enumerating repeatedly.

### What was observed

One 1.4 MB write kept failing; the same image written in 64 kB pieces succeeded. The
cause is **not established** — power or the USB link is the suspect.

### Mitigation

`python3 tools/flash_chunked.py --port /dev/ttyACM0` writes the app in 64 kB pieces
with retries (`--dry-run` prints the plan). `--fs` adds the web UI image but is
experimental and has not been run on hardware. After a chunked firmware write the board
has no filesystem: the web UI answers `404` until it is written, the JSON API works.
See `docs/FIRST_FLASH.md` §5.

---

## 14. /api/status reports configuration, not live sensor state

`ae_level`, `aec_value`, `agc_gain`, `gainceiling`, `aec`, `agc` and the other camera
fields are echoed from `appConfig` (`src/web_server.cpp`, lines ~273-282). They are
what was last configured, not what the sensor is doing, so they cannot show what auto
exposure actually chose. Only images or sensor register reads can.

---

## 15. No illumination output, and auto exposure leaves faces dark against a bright background

There is no light output of any kind:

* `ir_led` in `/api/status` is hard-coded `false` (`src/web_server.cpp` ~436);
* `led_enabled` only drives a status blink LED (`src/main.cpp` ~84);
* `camera_profile` is a label derived from `ambient_light_lux` (~434-435), which is the
  motion detector's frame brightness (see §7) and not a light measurement. It does not
  change exposure.

### What was observed

On 2026-10-01, with a bright wall behind a person, auto exposure — even with
`ae_level=2` — rendered the face as a silhouette (centre luminance about 35-51 out of
255). Manual exposure (`aec=false`, `agc=false`, `aec_value=700`, `agc_gain=12`) brought
it to about 108/255.

### Workaround

Try `ae_metering` 1-3 (centre / upper-centre / lower-centre weighting of the auto-exposure zones, OV3660 only). The register writes are verified by read-back; the effect on a backlit face is not yet measured. Otherwise use manual exposure for a fixed scene. It does not adapt to day and night. The real fix
is front lighting on the subject.

## 16. Sibling-API gaps and A12 settings

No microphone code and no light sensor: set A12 `AUDIO_ENABLED=false` and keep `camera_profiles.apply_from_a12=false`. `/sd-clear`, `/sd-log`, `/wifi-save`, RTSP and audio are not implemented. See `docs/A12_INTEGRATION.md`.
