# Roadmap

What is planned next, in order. Each item names the known issue it closes
(`docs/known_issues.md`) and how we will know it is done. This is a plan, not a
promise; reorder freely.

## Where we are (2026-11-30)

- **Released:** 2.4.0 (tag `v2.4.0`, GitHub release with notes). It has **no
  binaries attached**: `release.yml` failed on its first run because pioarduino
  leaves `extra.application_offset` out of `pio project metadata`. Fixed on master
  (`tools/release_images.py` takes the offset from the `ota_0` partition, checked
  locally byte for byte against the platform's `firmware.factory.bin`); the first
  tag after the fix (2.5.0) is the first real test of the workflow. Do not attach
  locally built images to a release: they embed the build machine's absolute paths
  (`__FILE__`), only the CI build is clean.
- **Next release (2.5.0), not pushed yet:** the DC-only luma decoder for motion and
  person, the FOMO input and crash fixes, person detection on core 1 (CHANGELOG
  `[Unreleased]`, Phase 5 steps 12 and 13). It waits for the soak below.
- **Soak on the test camera** (QXGA, streaming to A12, FOMO in shadow since
  2026-11-28 22:39, an external guard disables FOMO on a reboot and after 72 h):
  after 37 h no reboot, no new panic, `ring_dropped` 0, free internal heap ~94-97 kB,
  largest block ~53 kB. Person timing per frame: decode ~180 ms, DSP 2 ms, inference
  ~110 ms, ~550 ms in total (2.4.0: 1.5-2.8 s). Open: the motion decoder fell back
  30 times (see step 12), and the 191 person events still have to be matched
  against A12's PIR and door log to count false alarms and lead time (step 13).
- **Release gate for 2.5.0:** soak ends without a reboot or panic; the cause of the
  motion fallbacks is known and harmless (or fixed); FOMO either shows few false
  alarms and some lead over PIR, or ships disabled by default (the decoder and the
  crash fixes are worth releasing on their own). Then: version bump, CHANGELOG
  `[Unreleased]` -> `[2.5.0]`, tag, check that CI attaches the binaries.

## Phase 0: the arduino-esp32 3.3.9 port (released in 2.2.0)

The port to pioarduino 55.03.39 (arduino-esp32 3.3.9 / ESP-IDF 5.5.4) shipped in
2.2.0. One cost remains: the prebuilt 3.3.9 core keeps Wi-Fi/lwIP buffers in
internal RAM. Measured on a camera, free internal heap fell from ~103 kB (2.1.0) to
~70 kB and the largest free block from ~85 kB to ~30 kB.

1. **(done in 2.3.0, 24 h soak passed) Win internal RAM back in our own code.** Result: free internal heap ~100 kB (24 h soak avg 98.8 kB, 0 panics, 0 reboots, uptime >40 h), largest block ~55 kB.
   Task stacks for motion, person, Telegram, MQTT, timelapse and focus now reside in PSRAM with flash I/O routed through a dedicated worker task.
2. **Fallback: hybrid compile.** Rebuilding the core with
   `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y` (`custom_sdkconfig`) was tried and
   measured at 86-93 kB heap / 41-49 kB largest block. It was not shipped because
   it needs an older pioarduino core, pinned IDF components and much slower cold
   builds. Revisit only if step 1 is not enough.

## Phase 1: things the new core may already fix (cheap to check)

5. **(done in 2.3.0) Re-test resolutions above UXGA (§2).** QXGA works: ~11 fps, no errors, clamp widened to 17 and ring slots 512 kB (768 kB since, see step 6).
6. **(done in 2.3.0) Frame size vs ring slot (§9).** Sized `MAX_FRAME_SIZE` to 512 kB (PSRAM: 3 slots x 512 kB = 1.5 MB of 8 MB). Raised to 768 kB after QXGA still dropped ~1 oversize frame a day on bright scenes (2.4.0).

## Phase 2: features that are half built

7. **Face detection via a FOMO model (§1, §12).** Train a face model in Edge
   Impulse with the existing person-detection pipeline (`docs/fomo_setup.md`) and
   run it through `src/person_detection.cpp`. Removes the dead esp-dl code path.
   Done when a face event reaches A12 and Telegram on the device.

## Phase 3: security hardening

9. **(done in 2.3.0) Optional auth for port 81 streams (§3).** Basic Auth behind `stream_auth` setting, off by default so existing Home Assistant / A12 consumers keep working.
10. **Optional certificate validation for Telegram (§4).** Use the ESP-IDF CA
    bundle behind a setting. Only after Phase 0 confirms the heap headroom: the
    handshake with validation needs more of it.

## Phase 4: image quality

11. **(in progress) Backlit faces (§15).** First step shipped in 2.4.0:
    `ae_metering` (Settings > Exposure) weights the OV3660 auto-exposure zones
    (ISP registers 0x5688-0x568F) toward the centre, upper centre or lower centre of
    the frame; the register writes are verified by read-back at `/api/sensor`.
    **Not yet measured** on a daylight scene (first test was at night, mean luma
    ~6/255). Done when, with a person in front of a bright wall, one of the modes
    lifts the face luminance clearly above the average-metering value (§15 saw
    35-51/255) without clipping the background, on `/frame` snapshots.
    Open questions: the camera is usually mounted flipped (`vflip`), so check
    whether "upper" and "lower" are swapped; whether an external consumer (A12) should
    be able to send a subject box so the weights follow the person (needs a small API,
    only worth building if the fixed zones prove too coarse). A front light stays the
    real answer.

## Phase 5: faster, more reliable face unlock with A12

The camera is the frame source and A12 does the recognition, so these steps aim at
the time from "someone walks up" to "door opens" and at fewer failed face checks.
Order: free CPU first (12), then use it (13, 14).

12. **(measured, soaking) DC-only JPEG luma decoder** (`src/jpeg_dc_luma.cpp`, host
    test `tools/jpeg_dc_test/run.sh`). Motion needs only a 1/8-scale luma image, so the
    decoder reads just the DC coefficients and skips AC values by bit length. Host:
    output identical to libjpeg's own 1/8 decode, ASan fuzzing clean. Device
    (2026-11-28, QXGA, A12 streaming): `decode_ms` 270-340 ms instead of ~650 ms,
    0 fallbacks. Done when `decode_fallbacks` stays 0 over several days and motion
    behaves as before (brightness reads ~3 levels higher, see CHANGELOG). The person
    task uses the same decoder (own workspace) and runs on core 1.
    **Status 2026-11-30:** decode ~180 ms per QXGA frame, but `decode_fallbacks`
    reached 30 in 37 h (the person task, which samples fewer frames, reports 0). The
    reason is logged at most once a minute and had already scrolled out of the
    `/log` ring. Next: expose the last fallback reason and frame size in
    `/api/motion/debug` (or collect the log line over MQTT), then decide whether it
    is a decoder gap (e.g. a marker the parser does not expect) or a frame that
    really is not baseline.
13. **(shadow test since 2026-11-28) On-camera person detection as an early hint for
    A12.** Two bugs fixed: the EON model export crashed the camera on the first
    inference (heap corruption with ESP-NN on the ESP32-S3, same as on the DFR1154 in
    May; the TensorFlow Lite Micro export of the same model runs), and the model was
    fed an all-black image (pixels passed as 0..1 instead of packed `0xRRGGBB`).
    Supervised test: no crash, a person scores 0.92-0.99, nothing on the empty hall.
    Still too slow to help: 1.5-2.8 s per frame on core 0 with `jpg2rgb565`, so the
    first CONFIDENT came 5 s after the door had already opened. Now on core 1 with the
    DC decoder and a centre crop; `person_decode_ms`/`person_dsp_ms`/`person_infer_ms`
    will show the new split. Running in shadow (A12 only forces an extra YOLO on
    `person_uncertain`, never unlocks on it) with an external guard that disables it if
    the camera reboots. Done when a few days show no crash, few false alarms (dusk,
    night, no IR) and a first detection before the PIR sensor; otherwise drop it.
    **Status 2026-11-30:** 37 h without a crash; ~550 ms per frame on core 1 (decode
    ~180, inference ~110). 191 person events so far; not yet compared with A12's
    PIR/door timestamps, so neither the false-alarm rate nor the lead time is known.
14. **(A12 side, shadow mode since 2026-11-28) Pick the sharpest frame for face
    recognition.** In the PIR window A12 decodes ~10 frames/s but a face check uses
    only the newest one every 0.5 s. A12 now scores each frame's face region
    (Laplacian variance, <1 ms) and logs what recognition would have scored on the
    sharpest one, without changing the unlock path. Turn it on only if the shadow log
    shows higher scores and fewer "not recognised" results. Camera side stays out of
    it: a per-frame sharpness header is not affordable at 11 fps; a per-block AC
    energy from step 12's decoder is the cheap option if it is ever needed.

## Where we can go next (after 2.5.0)

Rough order by value for the face-unlock use case, with what each one needs:

1. **Use the FOMO hint for real** (if step 13 shows lead time): let A12 start its
   face pipeline on `person_uncertain`/CONFIDENT instead of waiting for PIR. A12-side
   change only; the camera already publishes the hint.
2. **Sharpest-frame selection on** (step 14), if the shadow log shows a clear gain.
   A12-side change only.
3. **Backlit faces, daylight measurement** (step 11): the `ae_metering` modes are
   shipped but unmeasured; a single daytime session with `/frame` snapshots decides
   whether they help or whether only a front light does.
4. **Face detection via a FOMO model** (step 7): now realistic, since person FOMO
   runs at ~0.5 s on core 1. Needs a trained face model (Edge Impulse, TFLite Micro
   export, never EON).
5. **Telegram certificate validation** (step 10): heap headroom is back (~94 kB free,
   ~53 kB largest block), so the precondition is met; needs a measurement of the
   handshake's peak heap with person detection running.
6. **Backlog cleanups** (below): CI `build_flags` duplication and the Telegram
   `from.id` allow-list are the cheapest and most useful.
7. **Low-resolution stream plus full-resolution crops on request** (idea below): the
   biggest change; only worth it if Wi-Fi load or A12 decode time becomes the limit.

Ideas, not scheduled: a low-resolution continuous stream plus full-resolution face
crops on request (less Wi-Fi load on core 0, less decode work in A12); stacking
frames at dusk to cut noise (the board has no IR, so it cannot help in the dark).

## Done in 2.4.0 (from a field review of a QXGA camera, 2026-11-28)

- `/health` no longer degrades on a rare oversize frame (§9); ring slots 768 kB.
- Motion on core 1 and slot released before decode: QXGA decode 1.4-1.7 s -> ~0.65 s.
- Time-based motion-block learning and ghost absorption; re-fires kept out of the
  event log; event entries carry epoch time.
- `GET /api/tasks` (per-task CPU, per-core idle); `/health` gains light level, heap
  and chip-temperature fields.
- NTP independent of Telegram, configurable timezone; config backup/restore.
- Release binaries attached by CI (`docs/INSTALL_BINARIES.md`).

## Backlog from the 2026-11 code review (small, unscheduled)

Skipped on purpose when the review findings were fixed; none blocks a release.

- Port 81 serves one streaming client at a time (`MAX_STREAM_CLIENTS` is dead code):
  document it or move to a multi-client design.
- Telegram chat auth checks `chat.id` only; in a group anyone can call `/restart`.
  Add a `from.id` allow-list.
- `[env:ci]` duplicates `build_flags`; a flag added to the main env does not reach CI.
- Gallery pagination in the UI; shared `String` secrets without a lock; a camera
  sensor read outside the capture task during reinit.
- Unauthenticated `/api/status` and `/ws` expose the default-password flag (kept for
  the A12 contract).

## Not planned

- AVI recording on the camera (§6): the board has no SD card in the intended setup,
  and the A12 companion already produces H.264 clips with a pre-roll buffer from the
  detection stream and sends them to Telegram. A camera-side recorder would write
  MJPEG (much larger, not playable inline in Telegram) and only helps when Wi-Fi or
  the companion is down. `/record` keeps returning 501.

- Microphone/audio, RTSP, light sensor (§16): the board has no hardware or the
  cost is out of proportion. A12 settings stay as documented.
- Translations of notification text (§10): Czech only until someone needs another
  language.
