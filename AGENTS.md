# Guide for AI coding agents

Firmware for the M5Stack Unit CamS3 5MP camera (ESP32-S3, PlatformIO + Arduino, built
on pioarduino / arduino-esp32 3.3.x). Read these first, in this order:

1. `docs/ROADMAP.md` - what is planned and what is in progress (update it when a step
   lands or its status changes).
2. `docs/known_issues.md` - deliberate limitations and open problems, numbered.
3. `CHANGELOG.md` - what is released and what sits under `[Unreleased]`.
4. `docs/A12_INTEGRATION.md`, `docs/API.md` - the contract with the A12 companion and
   the HTTP/MQTT API.

## Build and verify

pioarduino overwrites the old espressif32 platform under the same package name, so use
a separate core directory:

```bash
export PLATFORMIO_CORE_DIR=~/.platformio-idf5
pio run -e ci          # what CI builds (no person detection)
pio run                # default; needs the FOMO model, see docs/fomo_setup.md
pio run -t buildfs     # web UI -> LittleFS image
node tools/check_www.js   # inline JS syntax + EN/CS key parity; run after any UI change
```

Feature flags gate whole files, so one green build proves little: build `ci` and the
default. Do not run two `pio` builds at once in the same directory (corrupts
`.pio/build`). `lib/ei-person-fomo/` is gitignored on purpose.

## Concurrency rules (each one was a real bug)

- Touch the camera sensor (SCCB/I2C) only in the capture task. HTTP handlers call
  `cameraRequestSettingsApply()`; a resolution change goes through
  `cameraRequestReinit()`.
- Never block an async web handler (no `delay()`, SD I/O or camera teardown).
- Ring-buffer reads are reference counted: every `ringBufferGetLatest()` needs a
  `ringBufferRelease()`, and a slot must not be held across slow I/O.
- Size every JPEG decode from the dimensions reported for that frame, check with
  `imgDecodeFits()`, and wrap decodes in `cameraDecodeLock()`/`cameraDecodeUnlock()`.
- Tasks whose stacks live in PSRAM (motion, person, Telegram, MQTT, timelapse, focus)
  must not touch flash directly; route it through `flashDefer()` /
  `saveConfigDeferred()` in `src/flash_worker.cpp`.
- Log through `logCapture()`, not `Serial.printf()`.

## Conventions

- Docs, code and comments are English; the web UI is bilingual (`data/www/i18n.js`,
  every user-facing string goes through the table). Comments explain why.
- The `/health` field names are a contract with A12; do not rename them.
- A filesystem (LittleFS) OTA overwrites `config.json` with defaults: save
  `/api/status` first and restore the changed settings afterwards. Firmware-only OTA
  keeps the configuration.
- Treat the repository as public: no home paths, user names, hostnames, internet
  addresses, tokens or coordinates in code, docs or commit messages.
