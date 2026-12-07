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
- **Release 2.5.0 (prepared 2026-12-07, soak passed: no panic/wdt, 41 fallbacks in 6 days, all `corrupt`, 0 `unsupported`; one unexplained `POWERON` reset 2026-12-03, no brownout):** the DC-only luma decoder for motion and
  person, the FOMO input and crash fixes, person detection on core 1 (CHANGELOG
  `[Unreleased]`, Phase 5 steps 12 and 13). It waits for the soak below.
- **Soak on the test camera** (QXGA, streaming to A12, FOMO in shadow since
  2026-11-28 22:39, an external guard disables FOMO on a reboot and after 72 h):
  after 37 h no reboot, no new panic, `ring_dropped` 0, free internal heap ~94-97 kB,
  largest block ~53 kB. Person timing per frame: decode ~180 ms, DSP 2 ms, inference
  ~110 ms, ~550 ms in total (2.4.0: 1.5-2.8 s). Open: the motion decoder fell back
  30 times (see step 12), and the 191 person events still have to be matched
  against A12's PIR and door log to count false alarms and lead time (step 13).
- **Soak restarted 2026-11-30 22:33** (firmware 22:16, filesystem and config restore 22:33): the test camera now runs the build with the
  fallback diagnostics and the Telegram `telegram_allowed_user_ids` allow-list
  (commit cf8dbcc; the filesystem flash reset the restart counters). Samples every 5 min for
  72 h; evaluate after ~2026-12-03 22:33: reboots/panics, heap drift, and
  `fallback_last_reason` / `fallback_counts` from `/api/motion/debug`.
- **Release gate for 2.5.0:** soak ends without a reboot or panic; the cause of the
  motion fallbacks is known and harmless (or fixed); FOMO either shows few false
  alarms and some lead over PIR, or ships disabled by default (the decoder and the
  crash fixes are worth releasing on their own; decided 2026-11-30: off by default).
  Then: version bump, CHANGELOG
  `[Unreleased]` -> `[2.5.0]`, tag, check that CI attaches the binaries.

## Waiting on (2026-12-01)

| What | Waiting for | Then |
| --- | --- | --- |
| **2.5.0 release** | Soak on the test camera ends ~2026-12-03 22:33 (10 h so far: no reboot, no panic, heap 94-112 kB, 0 fallbacks overnight) | Read `soak-2026-11-30.csv` and `fallback_counts`; bump version, CHANGELOG, tag, push after the owner's go-ahead, check that CI attaches binaries (first run of the fixed `release.yml`) |
| **Motion fallback cause** (step 12) | Daytime traffic; the 37 earlier fallbacks came mostly by day | `corrupt` = truncated frame (harmless); `unsupported` = decoder gap, fix with the host test `tools/jpeg_dc_test/run.sh` |
| **Backlit faces** (step 11) | Owner: one daytime session with a person in front of a bright wall, `/frame` snapshots per `ae_metering` mode | Change the default or record the result in known_issues §15 |
| **Standalone face recognition** (step 7) | Owner's decision whether to continue, plus a door-camera impostor set (guests, relatives) | Impostor test on LFW is done (0 of 477 false accepts at 0.45, but only about half of resident frames pass); next is 7b integration |
| **Push** | Owner: local commits are not pushed on purpose | Run the github-push skill, check CI |
| **Telegram certificate validation** (step 10) | A measurement of peak heap during the handshake | Implement behind a setting |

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

7. **Standalone face recognition on the camera (§1, §12)** - the goal is a camera
   that can open a door without A12, for users of this repository who do not run a
   companion. A FOMO model cannot do it: it says *someone* is there, not *who*.
   The candidate is Espressif's esp-dl (`human_face_detect` + `human_face_recognition`,
   the models behind ESP-WHO), which now targets ESP-IDF 5.5, the IDF this firmware
   has built on since 2.2.0; the old esp-dl path is what stops at `#error` today.
   Published figures for the ESP32-S3: detection ~40 ms, recognition ~255-290 ms
   per face. Steps:
   a. **(done 2026-11-30, feasible with caveats) Feasibility spike**, outside this
      repository: a bare ESP-IDF 5.5.4 project on a spare ESP32-S3 N16R8 board, fed
      140 labelled person crops from the door camera (two residents, five arrivals).
      Best pipeline: ESPDet pico 224 (face box, ~133 ms) -> MSRMNP on a crop around
      the box (five landmarks, ~44 ms) -> MFN feature (~251 ms); with the JPEG decode
      ~0.5 s per frame, the budget FOMO uses today. ESPDet found a face in 62 crops
      (A12's YuNet: 68, none that YuNet missed); landmarks came out for 38. Matching
      against frames from *other* arrivals: 38/38 right, no confusion between the two
      residents (same person median similarity 0.62, other person at most 0.39);
      A12's SFace on the same 38: 36 right, 2 rejected. MSRMNP alone finds almost
      nothing in door frames (4/140): it expects a face that fills the image.
      **Memory, measured with this firmware's allocation policy** (arduino-esp32
      3.3.9: allocations up to 4 kB stay internal) and a PSRAM task stack:
      - Internal RAM: ~70 kB if the models load under that policy (many small
        objects), **~3.5 kB** if every malloc goes to PSRAM while they load
        (`heap_caps_malloc_extmem_enable(0)`, restored to 4096 afterwards); per frame
        <= 18 kB transient in blocks of <= 3 kB; stack use ~3.5 kB, PSRAM stack works;
        no speed change. The camera has ~104 kB free, so this is solved.
      - PSRAM: esp-dl copies the weights from flash by default (~3.2 MB for the three
        models). With `param_copy = false` they stay in flash: **~1.6 MB** (ESPDet 224
        ~0.45, MSRMNP ~0.17, MFN ~0.94), identical features, ~50 ms slower per frame.
        The camera has ~2.2 MB PSRAM free at QXGA with FOMO running. Add a scaled
        decode for detection (1/4 = 512x384, ~0.6 MB) and a decode of the face region
        only for recognition (~0.3 MB): ~2.5 MB peak, so it fits **in place of FOMO**
        (which frees its buffers, including a 768 kB frame copy) or with a smaller ring.
      - `SPIRAM_XIP_FROM_PSRAM` must stay off (it puts the 6 MB image into PSRAM).
      **Whole QXGA frames**: esp-dl's decoder (esp_new_jpeg) decodes a 200 kB QXGA
      frame in 16-line blocks in ~412 ms with ~9 kB internal RAM (its built-in 1/4
      and 1/2 scaling need 67 and 124 kB internal RAM, unusable here; tjpgd needs
      ~0.65 s even at 1/8). Pipeline on the board: pass 1 decodes in blocks and
      averages down to 512x384 for ESPDet; pass 2 decodes again, copies only the face
      region at full resolution and stops below it; landmarks and MFN run on that
      region. On 140 frames built from the test crops pasted into a real QXGA frame at
      their original size: faces found in 65 (62 on the crops, so 1/4 scale costs
      nothing; faces are 128-348 px wide in QXGA), 37 with landmarks, 37/37
      recognised, no confusion; **~1.37 s per frame** (pass 1 ~590 ms, detection 141,
      pass 2 ~300, landmarks 44, MFN 292), internal RAM peak ~9.7 kB. Untried
      savings: reuse the previous frame's face region (one pass, -300 ms). On the
      camera it shares core 1 with capture and motion, so expect more.
      **Impostor test (2026-11-30):** 600 strangers from the public LFW set (one image
      per identity, 477 with landmarks) against the 140-image resident gallery: best
      similarity to a resident median 0.16, p99 0.31, **max 0.42**; false accepts 6 at
      0.30, 2 at 0.35, 1 at 0.40, **0 at 0.45**. Residents (38 images) pass 34 at 0.4 but
      only 28 at 0.5, so a 0.45 threshold leaves about half of the resident frames
      accepted. 0 of 477 bounds the rate only below ~0.6 %, not enough on its own for a
      lock; LFW is not door-camera quality (no kids, relatives, dusk, photo attack).
      Still open before step b: a door-camera impostor set (guests, relatives), landmark
      yield (37 of 65; 80 % of the LFW crops). PlatformIO's
      SCons build fails on esp-dl; plain CMake works.
   b. Integration into this Arduino build (pioarduino component handling), on
      core 1 in place of FOMO.
   c. Liveness: esp-dl returns five keypoints, enough for the parallax check A12
      already uses against photos.
   d. Security before any lock action: no default password, authenticated API and
      MQTT, an explicit opt-in. A camera that opens a door is a different threat
      model from one that sends pictures.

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
    task uses the same decoder (own workspace) and runs on core 1. Fallback
    diagnostics (last reason, header/ring sizes, per-reason counters) are in
    `/api/motion/debug` and `/api/status`, to tell a decoder gap from a bad frame.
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
    ~180, inference ~110). **Verdict 2026-11-30** (28 PIR arrivals): the camera's first
    person event came 3-10 s *after* PIR on every fresh arrival, so there is no lead
    to gain; 25 of 28 arrivals were caught within 30 s; 125 of 191 events had no one
    at the door (PIR and YOLO quiet), mostly at dusk and night. As an early hint for
    A12 it is useless; as a standalone person detector it is not reliable enough to
    notify on. Ship 2.5.0 with person detection off by default (experimental).
14. **(measured, no gain) Pick the sharpest frame for face
    recognition.** In the PIR window A12 decodes ~10 frames/s but a face check uses
    only the newest one every 0.5 s. A12 now scores each frame's face region
    (Laplacian variance, <1 ms) and logs what recognition would have scored on the
    sharpest one, without changing the unlock path. Turn it on only if the shadow log
    shows higher scores and fewer "not recognised" results. Camera side stays out of
    it: a per-frame sharpness header is not affordable at 11 fps; a per-block AC
    energy from step 12's decoder is the cheap option if it is ever needed.
    **Verdict 2026-11-30** (1267 shadow checks): mean score +0.005, the threshold
    flips 13 times one way and 9 the other. Stays off. The unlock itself takes 0.6 s
    from the first good frontal face plus 1.3-4.3 s for the lock; the time goes to
    people not facing the camera, which no frame choice fixes.

## Where we can go next (after 2.5.0)

Rough order by value for the face-unlock use case, with what each one needs:

1. ~~Use the FOMO hint in A12~~ and ~~sharpest-frame selection~~: both measured,
   no gain (steps 13 and 14).
3. **Backlit faces, daylight measurement** (step 11): the `ae_metering` modes are
   shipped but unmeasured; a single daytime session with `/frame` snapshots decides
   whether they help or whether only a front light does.
4. **Standalone face recognition** (step 7): the spike says the ESP32-S3 can do it in
   ~1.4 s per whole QXGA frame and it fits in memory in place of FOMO; next is the
   impostor test.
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
