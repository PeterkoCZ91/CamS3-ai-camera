# Changelog

All notable changes to this firmware. Versions follow semantic versioning, where
"breaking" means *an upgrade needs manual steps*, not an API change.

## [Unreleased]

## [2.5.2] — 2026-12-12

### Upgrading
- Firmware only (`firmware.bin`); no filesystem image or settings change needed.

### Fixed
- **The Telegram task could overflow its stack and reset the camera.** One `getUpdates` poll nests `HTTPClient`, `WiFiClientSecure` and the mbedTLS handshake on top of the poll's own locals, and the 8 kB task stack had 96 bytes left when FreeRTOS's stack check fired (task `telegram`, reset reason `PANIC`; seen right after Telegram was switched on for the first time in a long while). The stack is now 16 kB (it lives in PSRAM, so no internal RAM is used) and the poll's command buffer is static instead of on the stack.

### Added
- `/api/status` reports `telegram_stack_min_free`, the lowest free stack the Telegram task has had, in bytes.

## [2.5.1] — 2026-12-12

### Upgrading
- Firmware only (`firmware.bin`); no filesystem image or settings change needed.

### Added
- `/api/status` reports `telegram_last_poll_code` and `telegram_poll_conflicts`, and the log says so when `getUpdates` answers HTTP 409. Telegram lets only one client read a bot's updates, so a camera and an A12 sharing one bot token silently steal each other's commands. `docs/A12_INTEGRATION.md` now explains why an A12-paired camera should keep its own Telegram off and how to use a group chat.

## [2.5.0] — 2026-12-07

### Upgrading
- Flash both `firmware.bin` and the LittleFS image (the Telegram allow-list field is new in the UI); same steps as for 2.4.0: back up with `GET /api/config/backup`, flash, restore. Release binaries are attached by CI.
- Person detection stays **off by default**; only the FOMO input and crash fixes are in this release. The DC decoder is on by default (`-DMOTION_DC_DECODE=0` / `-DPERSON_DC_DECODE=0` restore the old path).
- 72 h soak on a QXGA camera streaming to A12: no panic, no watchdog reset, no dropped frames, heap 85-115 kB without drift. Motion fell back to `jpg2rgb565` ~6 times a day, always `corrupt` (a truncated frame), never `unsupported`.


### Fixed
- Release workflow: `tools/release_images.py` stopped with "metadata has no extra.application_offset", because pioarduino does not report that field. The app offset now comes from the `ota_0` partition when the metadata lacks it (and must still agree with it when present). 2.4.0 was released without binaries because of this.

### Changed
- **Person detection fed the model an all-black image.** The Edge Impulse image DSP block expects every pixel as a float holding packed `0xRRGGBB` (also for a grayscale model); the firmware passed `value / 255.0`, which truncates to 0, so FOMO could never detect anyone. Fixed in `src/person_detection.cpp`. On a live QXGA camera a person now scores 0.92-0.99.
- **Person detection crashed the camera with an EON model export.** Edge Impulse's EON-compiled model plus the ESP-NN kernels corrupts the heap on the ESP32-S3 (panic on the first inference). Use the TensorFlow Lite Micro export; `docs/fomo_setup.md` now says so.
- **Person detection runs on core 1 and uses the DC luma decoder**, copying the frame and releasing the ring slot first, without the shared decode lock. The model input is centre-cropped to match the model's `FIT_SHORTEST` resize mode instead of squashing the 4:3 frame (`PD_RESIZE_MODE`). New `/api/status` fields split the time: `person_decode_ms`, `person_preprocess_ms`, `person_dsp_ms`, `person_infer_ms`, plus `person_decoder` and `person_decode_fallbacks`. Before: 1.5-2.8 s per frame on core 0 with `jpg2rgb565`.
- **Faster motion decode: a DC-only luma decoder.** Motion detection needs only a 1/8-scale grey image, one value per 8x8 luma block, which is the block's DC coefficient. The new `src/jpeg_dc_luma.cpp` reads the baseline JPEG's Huffman data with lookup tables, skips AC values by their bit length (no dequantisation, IDCT or colour conversion) and writes the luma directly; `jpg2rgb565` spent ~0.65 s per QXGA frame in tjpgd's bit-serial Huffman decoder. Measured on a QXGA camera streaming to A12: `decode_ms` 270-340 ms instead of ~650 ms (2.3x; a host benchmark had suggested ~4.4x), 0 fallbacks, so motion runs at roughly 2 Hz instead of ~1.2 Hz. It keeps no global state, so it does not take the shared decode lock and no longer waits for the person/face task. Progressive, arithmetic-coded, 12-bit or otherwise unsupported frames fall back to `jpg2rgb565` per frame; a frame whose JPEG header size disagrees with the size the ring reported is skipped instead of decoded. Build with `-DMOTION_DC_DECODE=0` to use `jpg2rgb565` only. The active decoder is logged once at boot (`Frame decoder: ...`).
- **Person detection uses the DC-only decoder too, and runs on core 1.** The person task now copies the frame out of its ring slot and releases the slot before decoding (as motion does; it used to hold the slot through the decode and the wait for the decode lock), decodes with its own DC-decoder workspace straight into the grey buffer (no decode lock, no RGB565 buffer or grey conversion) and falls back to `jpg2rgb565` per frame like motion. Build with `-DPERSON_DC_DECODE=0` for the 2.4.0 path; the decoder and the model input mode are logged once at boot. The `persondet` task moved from core 0 (~98 % busy with Wi-Fi, lwIP, `cam_task` and the stream servers, where the same decode took 1.4-1.7 s instead of ~0.65 s) to core 1 at priority 2, below capture and motion. On a 2.4.0 camera `person_inference_ms` read ~2.6 s at QXGA.
- **Person model input matches the model's resize mode.** The 4:3 frame used to be squashed into the 64x64 input, while the model was trained with Edge Impulse's "fit shortest axis" (centre crop): people looked ~25 % narrower than in training. The input is now the centred square crop (192x192 of the 256x192 1/8 frame at QXGA, the outer 1/8 on each side is not analysed), computed exactly like the EI SDK's `calculate_crop_dims()`. `PD_RESIZE_MODE` (`0` squash, `1` crop) defaults to the linked model's `EI_CLASSIFIER_RESIZE_MODE`; a letterbox (fit-longest) model stops the build with an `#error` instead of being silently squashed. Tracker coordinates are in model-input pixels, so horizontally `tracker_match_dist` now spans 3/4 of the frame distance it did before (vertically unchanged).
- Motion `avg_brightness` (and therefore `brightness_min`, the night threshold) reads ~3 levels higher on the same scene: the luma now comes from the JPEG's own Y channel instead of an RGB565 round trip that dropped the low bits (measured on a real frame: 45.0 vs 41.6). The background model retrains after the update anyway.

### Added
- Telegram `telegram_allowed_user_ids`: only the listed Telegram user ids may send commands (empty keeps the old behaviour; matters in group chats). UI field in Settings.
- DC decoder fallback diagnostics: `/api/motion/debug` gains `fallback_last_ago_s`, `fallback_last_reason`, `fallback_last_line`, `fallback_last_marker`, `fallback_last_jpeg_bytes`, `fallback_last_w8/h8`, `fallback_last_exp_w8/h8`, `fallback_last_ncomp`, `fallback_last_sampling`, `fallback_last_dri` and `fallback_counts` (per reason); `/api/status` has the same with a `person_` prefix. They record why the decoder handed a frame to `jpg2rgb565` (the log line is rate-limited and rolls out). Decoding and logging are unchanged.
- `/api/motion/debug`: `decoder` (`dc` or `jpg2rgb565`) and `decode_fallbacks` (frames the DC decoder could not handle since boot).
- `/api/status`: person timing breakdown `person_decode_ms`, `person_preprocess_ms`, `person_dsp_ms`, `person_infer_ms` (the last two from Edge Impulse's own timers), plus `person_decoder` and `person_decode_fallbacks`. `person_inference_ms` keeps its meaning (total per frame). The `Perf:` log line gains `pd_decode=` `pd_pre=` `pd_dsp=` `pd_nn=`.
- `tools/jpeg_dc_test/run.sh` also builds `preprocess_test.cpp`, which checks the person-input crop against the EI SDK formula for every size up to 400x400, that the resize reads only inside the crop (ASan), and that squash mode is bit-identical to the previous resize. The crop/resize/stretch helpers moved to `include/person_preprocess.h` for that.
- `tools/jpeg_dc_test/run.sh`: host test for the decoder. Generates synthetic QXGA/VGA/odd-size JPEGs (4:2:0, 4:2:2, 4:4:4, greyscale, with and without restart markers, progressive) with Pillow, compares the output with libjpeg's own 1/8 decode and with 8x8 block means of the full decode, and runs truncated and mutated variants under ASan/UBSan. `run.sh bench` adds a speed run (optionally against tjpgd via `TJPGD_DIR`).

## [2.4.0] — 2026-11-28

### Upgrading
- The web UI changed (Settings: *Time*, Admin: *Configuration backup*), so flash both
  `firmware.bin` and the LittleFS image. The LittleFS upload resets `config.json`:
  snapshot `/api/status` first (2.3.0 has no backup button), flash the firmware, use
  `GET /api/config/backup`, flash LittleFS, then `POST /api/config/restore`. Restore
  skips `auth.user`, `wifi.hostname` and `mqtt.topic_prefix`; set a custom
  `mqtt_topic_prefix` again via `/api/settings`. Secrets in NVS survive.
- Release binaries (`cams3-factory.bin`, `firmware.bin`, `littlefs.bin`) are now
  attached to GitHub releases by CI; see `docs/INSTALL_BINARIES.md`.

### Changed
- **`/health` no longer reports `degraded` for a rare oversize frame.** `frames being dropped` now fires only when a frame was dropped because every ring slot was held by a reader, within the last 65 minutes (a time window instead of a delta since the previous poll, which any other `/health` caller could consume before A12's hourly poll). Frames larger than a ring slot raise a separate issue, `oversize frames (raise jpeg quality number or lower resolution)`, and only when more than 10 arrive within 65 minutes. A QXGA camera used to drop ~1 oversize frame a day on bright midday scenes, and A12 sent a warning for each. `ring_dropped` and `ring_oversize` are unchanged.
- **Ring slots grew from 512 kB to 768 kB** (3 x 768 kB = 2.25 MB PSRAM; the per-task JPEG copy buffers grew with them), above the driver's ~614 kB JPEG buffer at QXGA, so those oversize frames are kept instead of dropped.
- **Motion detection runs on core 1** instead of core 0. `/api/tasks` showed core 0 ~98 % busy (Wi-Fi, lwIP, `cam_task`, stream server) and core 1 ~77 % idle; at QXGA the 1/8 decode dropped from 1.4-1.7 s to ~0.65 s (motion ~0.6 Hz -> ~1.2 Hz) and core 0 got ~27 % headroom back. The capture task on core 1 keeps the higher priority.
- **Motion releases its ring slot before decoding.** The frame is copied into the motion task's own 768 kB PSRAM buffer (now always allocated, once at init; if that allocation fails motion falls back to decoding from the slot as before) and the slot is released at once; the decode runs from the copy. At QXGA the decode took 1.1-1.7 s and could first wait for the shared decode lock, all that time holding one of the three ring slots. `decode_ms` now measures the decoder only; the lock wait is reported separately as `decode_wait_ms` (`/api/motion/debug`, and `decode_wait=` in the `Perf:` log line).
- **Motion-block background learning is time-based.** The α = 0.998 learning rate for blocks currently flagged as motion was applied per frame, so its ~100 s time constant (at the 5 Hz design rate) stretched to ~12 minutes when the loop ran at ~0.7 Hz at QXGA, and a moved object kept re-firing "Motion ongoing (cooldown re-fire)" for that long (1324 motion events in 2.5 days on one camera, mostly re-fires at 5-8 % clustered change). It is now rescaled to the real time between frames; identical at 5 Hz. The day/night α for quiet blocks stays per frame (user-tuned values).
- **Ghost absorption:** a block flagged as motion for more than 60 s without a break (`MOTION_GHOST_ABSORB_MS`) is folded into the background in one step. A person walking through never stays in one block that long; a loiterer still produces the first event and a minute of re-fires. Counted in `ghost_absorbed` (`/api/motion/debug`) and logged.
- **Cooldown re-fires are no longer written to the event log.** Only the first event of a motion episode is; re-fires still count, cascade to person detection and notify. They used to flush `boot`, watchdog and `low_memory` entries out of the 100-entry ring within hours.
- **NTP runs in every build**, not only with Telegram compiled in, and the timezone is configurable (see `timezone` below). Existing configs keep the CET rule that used to be hardcoded.

### Added
- **`GET /api/tasks`** (auth): per-task CPU % (of one core, since the previous call), core affinity, priority, state, stack high-water mark and whether the stack is in PSRAM, plus idle % per core. Calls within 1 s get the cached previous answer. Uses the FreeRTOS run-time stats the arduino-esp32 3.3.x libraries already enable.
- **`/health` fields** (added, none renamed): `ambient_light_lux` (same frame-brightness value as `/api/status`, so A12 can stop polling `/status` every 10 s), `max_alloc_heap`, `min_free_heap`, `chip_temp_c`; new issue `heap fragmented` when the largest free internal block is below 24 kB on two consecutive `/health` evaluations (a single dip is usually a TLS handshake).
- **Event log `epoch`**: every `/api/events` entry carries the Unix time it was logged (0 before NTP sync or for entries from older firmware); `uptime_s` stays.
- **`timezone`** setting (POSIX TZ string, default `CET-1CEST,M3.5.0,M10.5.0/3`): `POST /api/settings`, the Settings page (new *Time* section, shows the camera's current time) and `/api/status` (`timezone`, `time_synced`, `epoch`, `local_time`). Applied without a reboot.
- **Configuration backup/restore**: `GET /api/config/backup` downloads `config.json` (never secrets: those are in encrypted NVS), `POST /api/config/restore` (auth + CSRF) validates and applies it through the boot-time config parser and the `/api/settings` side effects. Restore never changes `auth.user` (the password is not in the backup, so that could lock you out), `wifi.hostname` or `mqtt.topic_prefix` (A12 pairing); the response lists them in `skipped`. Buttons on the Admin page. Use it around a filesystem OTA, which resets `config.json`.
- **`ae_metering`** (0-3, default 0): weights the OV3660 auto-exposure zones (ISP registers 0x5688-0x568F) so a subject standing in the centre, upper-centre or lower-centre of the frame sets the exposure instead of a bright background. 0 keeps the plain frame average. Settable through `POST /api/settings`; the written registers can be read back at `GET /api/sensor`. Only the OV3660 is touched. Whether it lifts a backlit face is not yet measured on a daylight scene (see `docs/known_issues.md` section 15).

## [2.3.0] — 2026-11-20

Upgrade over the air needs the **filesystem image** too (the settings page gained two
controls), which resets `config.json` to defaults: note your settings first.

### Added
- **QXGA (2048x1536)** is selectable. It holds ~11 fps at JPEG quality 12 on core 3.3.9 with an OV3660; the 2.0.x driver could not sustain anything above UXGA. The ring slots grew from 256 kB to 512 kB (3 x 512 kB PSRAM) so a large frame is no longer dropped as oversize.
- **Optional login for the stream and snapshot ports** (`stream_auth`, Settings > Security). Off by default so Home Assistant / A12 keep working; when on, HTTP Basic with the admin credentials is required.

### Changed
- Six task stacks (motion, person, telegram, mqtt, timelapse, focus) live in PSRAM and every flash write/read from them goes through one small worker task. Free internal heap rose from ~70 kB to ~100 kB, largest block from ~31 kB to ~55 kB.

### Verified
- 24-hour continuous soak test completed: 288/288 samples reachable (100%), 0 panics, 0 WDT resets, 0 restarts, average ~98.8 kB internal free heap, zero memory leak, average 10.69 FPS (live uptime >40 h).

## [2.2.0] — 2026-11-18

Moves the firmware from arduino-esp32 2.0.17 / ESP-IDF 4.4 to arduino-esp32 3.3.9 /
ESP-IDF 5.5 (pioarduino platform 55.03.39).

### Fixed
- **Units with the MEGA_CCM sensor (PID 0x039E) did not start** ("Camera probe failed 0x105", issue #1). Only the camera driver in core 3.x can probe it. MEGA_CCM gets its own settings path (different value ranges, no raw register access) and frame sizes round down to the ones it accepts (QVGA, VGA, HD, UXGA, FHD).
- The camera driver's internal task now has a 4 kB stack (2 kB before), the size that overflowed in the 2026-11 panics.

### Added
- **Automatic rollback of a bad update.** A new image is confirmed only after 60 s with Wi-Fi up and the camera delivering frames; a reboot before that (crash, watchdog, power cycle) makes the bootloader start the previous image again. Before, the core confirmed every image before `setup()`, so a crash-looping update stayed installed.

### Changed
- The task watchdog is reconfigured to 20 s (ESP-IDF 5 starts it at boot with 5 s; a plain init failed and silently left 5 s in force).
- `frame_size` keeps the 2.0.x numbering in `config.json`, the API, the UI and A12; the shifted ESP-IDF 5 enum is converted at the driver.
- `app_elf_sha256` in `/api/coredump/summary` is 8 hex digits (16 on 2.0.x).
- Free internal heap is ~30 kB lower (the prebuilt core keeps Wi-Fi/lwIP buffers in internal RAM). Measured largest free block ~30 kB; TLS handshakes allocate in smaller pieces, but see `docs/ROADMAP.md`.

### Removed
- Face detection (`-DINCLUDE_FACE_DETECT`, off by default) cannot be built on core 3.x and stops at an `#error`; see `docs/known_issues.md` §1.

### Upgrading
- Over the air, firmware only: the partition table, `config.json`, LittleFS and the encrypted secrets in NVS are unchanged and carry over. Tested on a unit flashed with 2.1.0, including a forced rollback.
- Building from source needs the pioarduino platform; PlatformIO downloads it from the URL in `platformio.ini`.

## [2.1.0] — 2026-11-18

### Note before downgrading

- Stored secrets are rewritten on first boot in a new format with an integrity tag
  (`ENC2`). Older firmware cannot read them: after a downgrade WiFi, the HTTP password,
  MQTT and Telegram credentials have to be entered again.

### Fixed
- **Black live view while A12 is connected.** The stream server runs every handler on one thread, so A12 holding `:81/detection-stream` left `:81/stream` waiting forever. Viewers now get their own server on **port 82**; `stream_url` in `/api/status`, `/a12/status` and `/stream-stats` points there (and back at port 81 if port 82 could not start). `:81/stream` is unchanged for existing setups. Home Assistant MJPEG cameras should be moved to `:82/stream`.
- `scheduleReboot()` honours its delay argument.
- **Wi-Fi scan froze the web server.** `GET /api/wifi/scan` ran a ~4 s synchronous scan inside the async handler, so the UI, `/health` and every other port-80 request stalled meanwhile. The main loop now runs the scan in the background; the endpoint answers `202 {"scanning":true}` until the result is ready and the Wi-Fi page polls it. The camera is still unreachable for ~3.5-4 s while the radio scans; that part is the radio and cannot be avoided. Scripts calling `/api/wifi/scan` (or `/wifi-scan`) must poll for the `200`.

### Fixed (code review 2026-11)
- **Motion events swallowed** when movement restarted inside `cooldown_sec` after the previous event (dead `cooldownExpired` branch); person detection now keeps inferring for 8 s after a motion trigger so the tracker can reach `confirm_hits` inside one event.
- **Telegram offline queue** no longer deletes queued photos while the network is simply down; every TLS/HTTP client has handshake/connect timeouts and feeds the task watchdog.
- **Boot loops from stored values**: out-of-range `poll_interval`, zone rectangles, tracker and timelapse parameters are clamped on load and on `POST /api/settings` (`sanitizeConfig()`); zone loops are bounded.
- **Use-after-free** in stream/snapshot `X-Framerate`/`X-Timestamp` headers; stream handler and SD writers no longer hold ring slots across slow I/O.
- Camera reinit now triggers on 10 *consecutive* capture errors; a camera that fails at boot is retried and finally rebooted; capture/focus/timelapse stacks raised to 6 KB with periodic high-water-mark logging.
- Atomic writes for zones, ROI mask, lens profiles, event log and stats; mutexes around zones and the event log; event details are JSON-escaped.
- CORS `*` removed; `/log`, `/api/events`, `/api/wifi/scan` require auth; empty auth credentials fail closed.
- UI: coredump card, "clear saved credentials", 401 handling, translated titles and toasts.

### Added
- **Core dump over HTTP**: `GET /api/coredump/summary` (task, PC, backtrace, ELF hash), `GET /api/coredump` (raw) and `POST /api/coredump/erase`, so a camera that panics in place can be diagnosed without USB.
- Opt-in `auto_profile` setting: a NIGHT exposure overlay driven by mean frame brightness (no light sensor on this board), applied from the capture task with hysteresis and a 60 s dwell.

- **`GET /api/focus`** (alias `/focus`): on-demand focus score (Laplacian variance of the centre crop) for focusing a manual lens by number, with a running `peak` and `?reset=1`. Costs nothing until requested, then samples every ~500 ms for 10 s after the last call.
- **Lens profiles**: `GET`/`POST /api/lens-profiles` save, apply and delete named snapshots (up to 4, stored in `/lens_profiles.json`) of `lens_fov_deg` + `lenc` + `sharpness`, so swapping a lens is one action. The `active` name is RAM-only.
- **`lens_ref_fov_deg`** setting (0-220, `0` = off): FOV the pixel thresholds were tuned for. When set together with `lens_fov_deg`, the tracker scales its match distance by `tan(ref/2)/tan(fov/2)`, clamped to 0.5-2 (both angles capped at 170). Only `match_dist` is scaled.

- **DFR1154 API alignment**: alias routes `/motion-status`, `/zones` (GET, POST, delete via
  `{"delete":"<name>"}`), `/roi-mask` (GET now also returns `w`, `h`), `/reg-debug`,
  `/wifi-scan`, `/sd-download`. `/status` and `/settings` gained `sensor`, `lens_fov_deg`
  (new persisted setting, 0-220), `uptime_days`, `uptime_hours`, `mqtt_state`,
  `mqtt_connects`, `mqtt_failures`, `mqtt_link_uptime_s`; `/health` gained `heap_health`,
  `wifi_quality`, `lens_fov_deg`, `sensor`. Not implemented: `/sd-clear`, `/sd-log`,
  `/wifi-save`, RTSP, audio. A12 users: set `AUDIO_ENABLED=false` and keep
  `camera_profiles.apply_from_a12=false`.
- **`GET /api/sensor`** — live sensor state sampled by the capture task: chip ID and the
  raw values of the exposure, gain, AEC target and metering-weight registers. Until now
  `/api/status` only echoed the configuration, so nobody could tell what auto exposure
  actually did. On hardware the sensor reports PID `0x5640` and the OV5640 register map
  holds (the exposure registers equal `aec_value`). `?reg=0xNNNN` reads one register.
- **`POST /reboot`** as an alias of `/api/reboot` for the A12 companion, which calls that
  path; `/health` now reports `device_name`, `ring_dropped` and `ring_oversize`.
- **`tools/flash_chunked.py`** writes the firmware in 64 kB pieces with retries, for boards
  whose single large write dies with "The chip stopped responding" (seen on a CamS3).
- **`tools/provision_wifi.py`** puts WiFi credentials into NVS over USB, so a board in
  AP mode can join the network without a phone.

### Fixed
- Recurring panics every 20-90 minutes (`Stack canary watchpoint triggered (cam_task)`): the camera driver's `cam_task` has a fixed 2 kB stack inside the prebuilt esp32-camera library, and logging a backed-up frame queue (`FBQ-RCV`/`FBQ-SND`) through the esp-insights hook and `vprintf` overflowed it. The `cam_hal` log tag is now silenced before `esp_camera_init()`; dropped frames are still counted.
- OTA updates now reboot into the new image: `ElegantOTA.loop()` was never called (a comment said otherwise), so a successful upload only took effect after the next power cycle or crash.

- **Permanent boot loop once the event log passed 100 lines.** Rotating
  `/events.jsonl` copied the whole ring (5.6 kB) onto the stack of whichever task
  logged the event; the motion task (6 kB) overflowed, and so did `setup()` on
  every following boot because the file was never rewritten. The snapshot now
  lives on the heap. A unit hit this in the field and crashed ~51,000 times
  before it was caught.
- `/status` and `/health` `sensor` is now derived from the sensor PID the driver
  read instead of a hard-coded "PY260" (a unit reporting 0x3660 is an OV3660).
- **The brownout detector was switched off.** `WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0x10000)`
  clears the enable bits on the ESP32-S3, the opposite of its comment. A supply sag now
  gives a clean `BROWNOUT` reset instead of a lock-up or a power-on reset that hides the cause.
- **AP fallback was permanent.** After a power cut the camera often boots before the
  router; it fell back to `CamS3-Setup` and never tried the stored network again. It now
  retries every 45 s and leaves the portal on success; new credentials are stored only
  after they connect.
- **Saving secrets removed all keys first.** A power cut in between lost the WiFi
  credentials. Each key is now written on its own, only when it changed, with errors logged.
- **`config.json` could be replaced by a truncated file** on a full filesystem. The write
  is checked against the expected size, the previous file is kept as `config.json.bak`,
  and loading falls back to it.
- **Camera recovery:** a reinit that followed a failed one never restarted capture, and a
  reinit that "succeeded" without frames repeated forever; the watchdog counted frames that
  were dropped as delivered. All three now escalate to a reboot.
- **A stream client connecting after a failed camera init asserted** on a NULL mutex.
- **Motion analysed the same frame several times** at idle FPS, bypassing the two-frame
  confirmation, and `cooldown_sec` was effectively capped at 5 s.
- **`aec2` was accepted by `POST /api/settings` but never applied**; `frame_size` above
  UXGA (13) is no longer accepted, since it could leave the board rebooting at boot.
  The response now lists keys it ignored.
- **A stream client that disappeared while no frame was due was never released** on port 81.
  Port 81 still serves one stream client at a time; the docs now say so.
- **Telegram `/restart` rebooted the board again on every boot** until Telegram dropped the
  unacknowledged update; stale commands sent while offline also ran at boot. `/ticho` twice
  muted notifications permanently. A permanently rejected photo blocked the SD queue.
- **MQTT:** the person-detection task published from a second task (the client is not
  thread-safe); motion state is republished after reconnect and every second while ON;
  topic prefix and hostname are sanitised; truncated Home Assistant discovery payloads are
  no longer published.
- Docs: download mode on the button-less variant, flashing when large writes fail, and
  three new known issues (large writes, `/api/status` echoes config, no illumination output).

## [2.0.0]

Major because upgrading is not a plain OTA: the partition table changed, so the
filesystem image has to be re-uploaded (see below).

### Breaking

- **Partition table gained a `coredump` partition** (64 kB at `0xFF0000`), taken from
  the filesystem partition. The Arduino core is built with
  `CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y`, so without this partition every panic was
  silently discarded. After flashing, run `pio run -t uploadfs` — the old LittleFS image
  no longer matches the shrunk partition and will not mount, losing `config.json`,
  zones and the event log. Encrypted secrets in NVS survive (same offset and size).
- **Face detection is off by default**, for two independent reasons: `HumanFaceDetectMSR01`
  comes from esp-dl's deprecated `dl_lib` API (arduino-esp32 removed the headers in v3.1+,
  so the pinned core is the last one that compiles it), and it costs ~660 kB of flash — the
  default build dropped from 67.1 % to 45.9 % flash and from 24.7 % to 21.7 % RAM. A
  `LoadStoreError` panic was also observed on this hardware with it enabled; see
  `docs/known_issues.md` for what is verified and what is a single unreproduced report.
  The code is kept and still builds; re-enable by uncommenting `-DINCLUDE_FACE_DETECT`.
- **The Edge Impulse FOMO model is no longer in the repository** (`lib/ei-person-fomo/`
  is gitignored). With `-DINCLUDE_PERSON_DETECT` on and no model present the build now
  fails with an explanatory `#error`. See `docs/fomo_setup.md`.

### Fixed — memory safety and stability

- **Heap corruption in person and face detection.** Both derived the decoded JPEG size
  from a hand-maintained `frame_size` table that never learned about QXGA (17) and
  QSXGA (22), fell through to a too-small default, and let `jpg2rgb565` write up to
  72 kB past the end of their PSRAM buffers. `frame_size` was settable over HTTP with
  no validation. The ring buffer now carries each frame's real dimensions, decoders
  derive the size from *that frame* and bounds-check before decoding, and buffers are
  sized for the sensor's maximum.
- **Use-after-free on camera reinit.** Teardown waited a flat 200 ms — less than one
  UXGA `esp_camera_fb_get()` — then freed ring buffer slots that streaming clients and
  detectors still held pointers into. Teardown now waits for the capture task to
  actually exit (up to 3 s), ring slots are never freed, and `cameraReinit()` reports
  failure instead of proceeding. The health watchdog escalates to a reboot after three
  failed recoveries.
- **SCCB/I²C race.** `applyConfigToCamera()` ran from the async web handler, writing
  sensor registers while the capture task was mid-frame, and called `set_framesize()`
  under a running driver. Sensor writes are now deferred to the capture task
  (`cameraRequestSettingsApply()`) and a resolution change goes through a scheduled
  reinit.
- **Off-by-one write** past the end of the WebSocket receive buffer.
- **Unbounded allocation** from a client-supplied `Content-Length` in POST handlers,
  now capped at 16 kB.
- **`/api/camera/reinit` blocked the async server task**; it now returns 202 and the
  main loop performs the reinit.

### Fixed — data loss and silent failures

- **SD card filled up silently.** `SD_MAX_USAGE_PERCENT` was defined and never read;
  motion, face and manual captures wrote into `/captures` with no rotation. Once the
  card was full `SD.open()` failed and the failure was swallowed — the device reported
  healthy while storing nothing. New `sd_store` module rotates the target directory and
  trips a session breaker after three consecutive failures, raising `EVT_SD_FAILURE` and
  exposing `sd_write_disabled` / `sd_usage_pct` in the status.
- **Saving settings wiped the Telegram credentials.** The settings page posted every
  field on every save, including an empty bot token, and the backend treated `""` as a
  value. Empty now means "leave unchanged" for all secrets and for `mqtt_server`; use
  `POST /api/secrets/clear?target=telegram|mqtt` to erase deliberately.
- **CSRF was disabled on any device that had saved a config**: the loader defaulted
  `csrf_required` to `false` while the struct default was `true`.
- **SD file endpoints had no authentication**, no CSRF and no path restriction — anyone
  on the network could list, download and delete card contents. Now behind Basic Auth
  with a directory whitelist and `..` rejection.
- **Config defaults disagreed with the struct**, so a saved config flipped `vflip` off
  (upside-down image), `contrast` and `sharpness` on the next boot.
- **"AEC" never controlled auto exposure**: it called `set_aec2()` (the DSP stage) and
  never `set_exposure_ctrl()`, so the manual exposure group had no effect. `aec2` is now
  a separate setting.
- **Home Assistant discovery could fail silently** — the MQTT client buffer (512 B) was
  smaller than a discovery payload plus its topic. Raised to 1024 B.
- **Capture frame rate was roughly half the configured value**: the limiter measured
  elapsed time from a timestamp it had just set, so every frame paid the full target
  delay on top of its capture time.

### Fixed — features that existed but did nothing

- **`/log` and `/log-viewer` were always empty.** Nothing ever called `logCapture()`;
  all 163 log sites used `Serial.printf()` directly. Logging now flows through the ring
  buffer, which also moved from BSS to PSRAM — freeing ~20 kB of internal DRAM.
- **The ROI mask was stored and ignored.** `/api/roi` persisted a mask that motion
  detection never read. It is now applied at boot and at runtime, and the trigger
  percentage is normalized over the ROI area instead of the whole grid, so masking part
  of the frame no longer raises the effective threshold for the rest.
- **The event log only recorded motion and boot.** Added person, face, Wi-Fi reconnect,
  low memory and SD failure events.
- **The temporal filter computed a spatial overlap and threw it away**, so two unrelated
  single-frame noise bursts passed as consecutive motion.
- **Night suppression only raised the pixel threshold**, letting noise-driven
  single-block clusters through; it now scales the required area too.

### Added

- **Restart accounting**: counters per reset cause (power-on, brownout, watchdog, panic,
  software), the current reset reason, longest uptime and core dump presence, persisted
  in LittleFS and exposed in `/api/status` and `/health`.
- **Lock-free ring buffer.** The writer claimed slots with a CAS instead of holding a
  mutex across a 256 kB copy, which used to serialize all five consumers (two MJPEG
  streams plus three detectors) behind every frame. Dropped frames are counted and
  logged (`ring_dropped`) instead of vanishing.
- **Motion → person fallback.** With person detection enabled, a motion notification is
  deferred for 5 s and sent only if the person path stayed quiet. Previously an
  `UNCERTAIN` verdict produced no notification at all and the event was lost.
- **FOMO input normalization**: the model input is contrast-stretched to its 1st/99th
  percentile, which is what low-light frames need to score above `UNCERTAIN`.
- **Zone and ROI editor** (`zones.html`): draw the mask and detection zones over the
  live image, with keyboard support.
- **Configuration reachable from the API and UI** that previously required hand-editing
  `config.json`: motion minimum area, EMA alphas, training frames, brightness floor,
  AGC factor, face thresholds, tracker parameters, MQTT username/password/TLS, hostname
  and the person "confident" threshold. All numeric settings are range-clamped.
- **Gzipped web assets**: a build-time pre-script compresses the UI into the filesystem
  image (198 kB → 46 kB) while leaving the sources uncompressed.
- **`Cache-Control` on static assets**, so navigating the UI no longer revalidates every
  file on every click.
- Health log now reports heap fragmentation and drift against a baseline, plus detection
  pipeline counters.
- `POST /api/secrets/clear`, `sd_usage_pct`, `ring_dropped`, restart fields and
  `telegram_token_set` in the status payload.

### Changed

- Gallery paginates (24 per page) and lazy-loads previews instead of downloading every
  full-resolution JPEG in a directory.
- `showToast`, `T` and `esc` consolidated into `common.js`; navigation markup unified.
- Accessibility: labels bound to their inputs, `:focus-visible` rings instead of
  `outline: none`, dialogs with `role="dialog"`, Escape and focus trapping, and
  `prefers-reduced-motion` support.
- Czech localization rewritten with correct diacritics, consistent terminology and
  typography; `aria-label` and `alt` are now translated. Two English strings were
  factually wrong and were corrected: the motion sensitivity label had its direction
  inverted, and "Night suppression" implied it suppressed detection rather than noise.
- Telegram messages use proper Czech diacritics and count-agreeing plurals.
- `/prah` in the Telegram bot accepts the same 5–80 range as the HTTP API (help text
  and validation previously disagreed).
- Shared image helpers extracted to `include/image_utils.h`; the RGB565→gray conversion
  and decoded-size logic were duplicated in three files.
- Event log appends instead of rewriting the whole file on every event.

### Removed

- `MIGRATION_FROM_DFROBOT.md` — stale and factually wrong (claimed this board has no
  microphone and no SD card; it has both).

## [1.0.0]

Initial CamS3 firmware: motion detection, FOMO person detection with tracking, MJPEG
streaming, Telegram, MQTT with Home Assistant discovery, timelapse, zones, event log,
OTA, captive-portal Wi-Fi setup and a bilingual web UI.
