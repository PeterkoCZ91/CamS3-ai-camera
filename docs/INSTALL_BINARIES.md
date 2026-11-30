# Installing from release binaries

Every `v*` tag gets prebuilt images attached to its GitHub release, so you can flash
a camera without installing PlatformIO. They are built by
`.github/workflows/release.yml` from the **`ci` environment**: the full firmware
**without person detection** (the Edge Impulse model is not in the repository, see
`docs/fomo_setup.md`). If you want person detection, build from source
(`docs/FIRST_FLASH.md`).

The first release with attached images is 2.5.0: the workflow failed on the 2.4.0
tag (fixed afterwards), so 2.4.0 has to be built from source.

| File | What it is | Use it for |
| --- | --- | --- |
| `cams3-factory.bin` | Bootloader + partition table + `boot_app0` + firmware + web UI filesystem, merged | First install over USB, at offset `0x0` |
| `firmware.bin` | Application image only | Updates over the web OTA page (or USB at `0x10000`) |
| `littlefs.bin` | Web UI filesystem (LittleFS) image | Updating the web UI; **resets settings**, see below |
| `SHA256SUMS` | SHA-256 of the three images | Verifying the download |

Verify the download first:

```bash
sha256sum -c SHA256SUMS
```

You need `esptool` (`pip install esptool`, v4.x or v5.x) for the USB steps. Replace
`/dev/ttyACM0` with your port (`/dev/cu.usbmodem*` on macOS, `COMx` on Windows).
If the board is not detected, enter download mode as described in
`docs/FIRST_FLASH.md` §5.

## First install — factory image over USB

```bash
esptool --chip esp32s3 --port /dev/ttyACM0 --baud 460800 \
  write-flash 0x0 cams3-factory.bin
```

(esptool v4 spells it `esptool.py ... write_flash`.)

The image covers flash from `0x0` up to the end of the web UI filesystem (about
16 MB), gaps included, so this takes a few minutes. It **overwrites the NVS
region**: stored WiFi credentials, the HTTP password and the Telegram/MQTT secrets
are erased, and all settings start from defaults. The camera then comes up as
described in `docs/FIRST_FLASH.md` §7 (AP mode and the captive portal). The coredump partition at the
very end of flash is left untouched; add `--erase-all` before `write-flash` if you
want a completely clean chip.

If a long write fails halfway on an unreliable USB link, see "If the upload dies
halfway" in `docs/FIRST_FLASH.md`.

## Updating — firmware over the web OTA page

Open `http://<camera-ip>/update`, choose **Firmware** mode and upload
`firmware.bin`. The camera reboots by itself; settings and secrets are kept. After
the reboot, `fw_sha256` in `/api/status` should equal the SHA-256 the device logged
for the new partition (`docs/FIRST_FLASH.md` §9).

Equivalent over USB, if the camera is not on the network:

```bash
esptool --chip esp32s3 --port /dev/ttyACM0 write-flash 0x10000 firmware.bin
```

## Updating the web UI — `littlefs.bin`

Only needed when a release changes the web UI or the filesystem layout (the release
notes / `CHANGELOG.md` say so). Upload it on the same OTA page in **Filesystem**
mode, or over USB at the filesystem partition offset from `partitions.csv`:

```bash
esptool --chip esp32s3 --port /dev/ttyACM0 write-flash 0x610000 littlefs.bin
```

> **Uploading `littlefs.bin` resets the settings.** `config.json`, zones, the ROI
> mask, the event log and restart counters live on that filesystem and are replaced
> by the image's defaults. Secrets in NVS (WiFi, HTTP password, Telegram, MQTT)
> survive. Save `GET /api/status`, `GET /api/zones` and `GET /api/roi` first and
> replay the values through `POST /api/settings`, `POST /api/zones` and
> `POST /api/roi` afterwards.

Upload the firmware before the filesystem when a release needs both.
