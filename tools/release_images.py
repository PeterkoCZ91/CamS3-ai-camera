#!/usr/bin/env python3
"""Assemble the release binaries from a finished PlatformIO build.

Run after `pio run -e <env>` and `pio run -e <env> -t buildfs`, with the output of
`pio project metadata -e <env> --json-output-path <file>`:

    python3 tools/release_images.py --metadata meta.json --env ci --out dist

Writes to --out:
    firmware.bin       application image (web OTA, "Firmware" mode)
    littlefs.bin       web UI filesystem image (web OTA, "Filesystem" mode)
    cams3-factory.bin  bootloader + partition table + boot_app0 + app + LittleFS,
                       flashable at offset 0x0
    SHA256SUMS         `sha256sum -c` compatible

Nothing is hardcoded about the flash layout: the bootloader, partition table and
boot_app0 offsets come from the platform's FLASH_EXTRA_IMAGES (metadata
`extra.flash_images`), the app offset from `extra.application_offset` (or the
ota_0 partition when the platform does not report it, as pioarduino does), and the
filesystem offset from the built partitions.bin. The flash mode/frequency/size in
the bootloader header are kept exactly as the build produced them, and the result
is checked byte for byte against the platform's own firmware.factory.bin.
"""

import argparse
import hashlib
import json
import shutil
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _esp import find_esptool  # noqa: E402

PART_MAGIC = b"\xaa\x50"
PART_TYPE_DATA = 0x01
FS_SUBTYPES = {0x82: "spiffs", 0x83: "littlefs"}
APP_TYPE = 0x00
APP_SUBTYPE_OTA0 = 0x10


def die(msg: str) -> None:
    sys.exit(f"release_images: {msg}")


def parse_partitions(path: Path) -> list:
    """[(type, subtype, offset, size, label)] from a binary partition table."""
    data = path.read_bytes()
    entries = []
    for pos in range(0, len(data), 32):
        entry = data[pos:pos + 32]
        if entry[:2] != PART_MAGIC:
            break  # 0xEBEB MD5 marker or 0xFF padding ends the table
        ptype, subtype, offset, size = struct.unpack_from("<BBII", entry, 2)
        label = entry[12:28].split(b"\0", 1)[0].decode("ascii", "replace")
        entries.append((ptype, subtype, offset, size, label))
    if not entries:
        die(f"no partition entries in {path}")
    return entries


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--metadata", required=True, type=Path,
                    help="JSON written by `pio project metadata --json-output-path`")
    ap.add_argument("--env", required=True, help="PlatformIO environment name")
    ap.add_argument("--out", required=True, type=Path, help="output directory")
    ap.add_argument("--chip", default="esp32s3")
    ap.add_argument("--factory-name", default="cams3-factory.bin")
    args = ap.parse_args()

    meta = json.loads(args.metadata.read_text())
    if args.env not in meta:
        die(f"env '{args.env}' not in {args.metadata} (has: {', '.join(meta)})")
    meta = meta[args.env]
    extra = meta.get("extra", {})

    build_dir = Path(meta["prog_path"]).parent
    firmware = build_dir / "firmware.bin"
    littlefs = build_dir / "littlefs.bin"
    platform_factory = build_dir / "firmware.factory.bin"
    for f in (firmware, littlefs):
        if not f.is_file():
            die(f"missing {f} - run the firmware build and buildfs first")

    images = [(int(i["offset"], 0), Path(i["path"])) for i in extra.get("flash_images", [])]
    if not images:
        die("metadata has no extra.flash_images")
    for off, path in images:
        if not path.is_file():
            die(f"flash image {path} (offset {off:#x}) does not exist")
    part_bin = next((p for _, p in images if p.name == "partitions.bin"), None)
    if part_bin is None:
        die("partitions.bin is not among the flash images")
    table = parse_partitions(part_bin)

    ota0 = [e for e in table if e[0] == APP_TYPE and e[1] == APP_SUBTYPE_OTA0]
    if not ota0:
        die(f"no ota_0 partition in {part_bin}")
    # pioarduino (arduino-esp32 3.x) leaves extra.application_offset out of the
    # metadata; the app then goes where the bootloader boots it, ota_0. When the
    # platform does report an offset, it must agree with the table.
    app_offset = int(extra.get("application_offset", "0"), 0) or ota0[0][2]
    if ota0[0][2] != app_offset:
        die(f"application_offset {app_offset:#x} does not match ota_0 in {part_bin}")
    app_size = ota0[0][3]
    if firmware.stat().st_size > app_size:
        die(f"firmware.bin ({firmware.stat().st_size} B) exceeds ota_0 ({app_size} B)")

    fs = [e for e in table if e[0] == PART_TYPE_DATA and e[1] in FS_SUBTYPES]
    if len(fs) != 1:
        die(f"expected exactly one spiffs/littlefs partition, found {len(fs)}")
    _, _, fs_offset, fs_size, fs_label = fs[0]
    if littlefs.stat().st_size > fs_size:
        die(f"littlefs.bin ({littlefs.stat().st_size} B) exceeds '{fs_label}' ({fs_size} B)")

    layout = sorted(images + [(app_offset, firmware), (fs_offset, littlefs)])
    for (a_off, a_path), (b_off, _) in zip(layout, layout[1:]):
        if a_off + a_path.stat().st_size > b_off:
            die(f"{a_path.name} at {a_off:#x} overlaps the image at {b_off:#x}")

    args.out.mkdir(parents=True, exist_ok=True)
    factory = args.out / args.factory_name

    print("Factory image layout:")
    for off, path in layout:
        print(f"  {off:#08x}  {path.name}  ({path.stat().st_size} B)")

    # "keep" leaves the bootloader header (flash mode/freq/size) exactly as the
    # platform built it - the same bytes `pio run -t upload` and the platform's own
    # firmware.factory.bin use.
    cmd = find_esptool() + [
        "--chip", args.chip, "merge-bin", "-o", str(factory),
        "--flash-mode", "keep", "--flash-freq", "keep", "--flash-size", "keep",
    ]
    for off, path in layout:
        cmd += [hex(off), str(path)]
    subprocess.run(cmd, check=True)

    # Self-checks against what the build itself produced.
    merged = factory.read_bytes()
    if merged[fs_offset:fs_offset + littlefs.stat().st_size] != littlefs.read_bytes():
        die("LittleFS region of the factory image does not match littlefs.bin")
    if merged[app_offset:app_offset + firmware.stat().st_size] != firmware.read_bytes():
        die("app region of the factory image does not match firmware.bin")
    if platform_factory.is_file():
        ref = platform_factory.read_bytes()
        if merged[:len(ref)] != ref:
            die(f"factory image differs from the platform's {platform_factory.name}")
        print(f"Matches the platform's {platform_factory.name} up to the app end.")
    else:
        print(f"note: {platform_factory} not found, skipped the cross-check")

    shutil.copyfile(firmware, args.out / "firmware.bin")
    shutil.copyfile(littlefs, args.out / "littlefs.bin")

    names = ["firmware.bin", "littlefs.bin", args.factory_name]
    sums = "".join(f"{sha256(args.out / n)}  {n}\n" for n in names)
    (args.out / "SHA256SUMS").write_text(sums)
    print(sums, end="")


if __name__ == "__main__":
    main()
