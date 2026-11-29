#!/usr/bin/env python3
"""Generate synthetic test JPEGs and reference luma images for jpeg_dc_test.

Only synthetic pictures are generated: real camera frames never go into the
repository (they show people and property). To also check real frames, put them in
<outdir>/extra/ yourself; references are made for them too, and out/ is gitignored.

For every <name>.jpg this writes:
  <name>.dc   reference 1/8 luma from libjpeg's own 1/8 decode in YCbCr space
              (DC-only reduced IDCT: the exact quantity the decoder under test
              computes, so it must match within rounding)
  <name>.avg  8x8 block mean of the full-resolution decoded Y plane (the physical
              meaning of "1/8 luma"; differs only where the IDCT clips)
  <name>.exp  expected result: "ok" or "unsupported"
Each reference file: 8-byte header (uint32 LE width, height) + width*height bytes.
"""
import os
import random
import struct
import sys

from PIL import Image, ImageDraw, ImageFilter


def synth(w, h, seed):
    """A camera-like scene: gradients, shapes, edges, text-like detail and noise."""
    rnd = random.Random(seed)
    im = Image.new("RGB", (w, h))
    px = im.load()
    # Coarse gradient computed on a small image and upscaled (fast for QXGA).
    sw, sh = max(1, w // 16), max(1, h // 16)
    small = Image.new("RGB", (sw, sh))
    sp = small.load()
    for y in range(sh):
        for x in range(sw):
            sp[x, y] = (int(255 * x / max(1, sw - 1)),
                        int(255 * y / max(1, sh - 1)),
                        int(128 + 100 * ((x * y) % 7) / 7))
    im = small.resize((w, h), Image.BILINEAR)
    d = ImageDraw.Draw(im)
    for _ in range(40):
        x0, y0 = rnd.randrange(w), rnd.randrange(h)
        x1, y1 = x0 + rnd.randrange(w // 3 + 1), y0 + rnd.randrange(h // 3 + 1)
        col = tuple(rnd.randrange(256) for _ in range(3))
        if rnd.random() < 0.5:
            d.rectangle([x0, y0, x1, y1], fill=col)
        else:
            d.ellipse([x0, y0, x1, y1], outline=col, width=rnd.randrange(1, 9))
    for _ in range(200):
        x0, y0 = rnd.randrange(w), rnd.randrange(h)
        d.line([x0, y0, x0 + rnd.randrange(-80, 80), y0 + rnd.randrange(-80, 80)],
               fill=tuple(rnd.randrange(256) for _ in range(3)), width=1)
    # Pure black and white patches: exercise the 0/255 clamp.
    d.rectangle([0, 0, w // 10, h // 10], fill=(0, 0, 0))
    d.rectangle([w - w // 10, h - h // 10, w, h], fill=(255, 255, 255))
    # Sensor-like noise so the AC coefficients are not trivially sparse.
    noise = Image.effect_noise((w, h), 24).convert("RGB")
    im = Image.blend(im, noise, 0.12).filter(ImageFilter.SMOOTH)
    return im


def write_ref(path, w, h, data):
    with open(path, "wb") as f:
        f.write(struct.pack("<II", w, h))
        f.write(data)


def make_refs(jpg, outbase):
    im = Image.open(jpg)
    w, h = im.size
    ow, oh = (w + 7) // 8, (h + 7) // 8
    if im.info.get("progressive") or im.info.get("progression"):
        with open(outbase + ".exp", "w") as f:
            f.write("unsupported\n")
        return
    gray = im.mode == "L"
    space = "L" if gray else "YCbCr"

    dc = Image.open(jpg)
    # draft() picks the scale from floor(size / request): ask for floor(w/8) to get
    # 1/8; libjpeg then returns ceil(w/8) like the decoder under test.
    dc.draft(space, (max(1, w // 8), max(1, h // 8)))   # libjpeg 1/8, no colour conversion
    dc = dc.convert(space) if dc.mode != space else dc
    if dc.size != (ow, oh):
        raise SystemExit(f"{jpg}: libjpeg 1/8 size {dc.size} != {(ow, oh)}")
    y_dc = dc.getchannel(0).tobytes() if not gray else dc.tobytes()

    full = Image.open(jpg)
    full.draft(space, (w, h))          # full size, YCbCr kept (no RGB round trip)
    if full.mode != space:
        raise SystemExit(f"{jpg}: could not decode in {space}")
    yp = full.getchannel(0) if not gray else full
    # 8x8 means, partial blocks at the right/bottom edge averaged over what exists.
    avg = yp.reduce(8) if (w % 8 == 0 and h % 8 == 0) else None
    if avg is None:
        ypx = yp.load()
        out = bytearray(ow * oh)
        for by in range(oh):
            for bx in range(ow):
                s = n = 0
                for y in range(by * 8, min(h, by * 8 + 8)):
                    for x in range(bx * 8, min(w, bx * 8 + 8)):
                        s += ypx[x, y]
                        n += 1
                out[by * ow + bx] = (s + n // 2) // n
        avg_bytes = bytes(out)
    else:
        avg_bytes = avg.tobytes()
    write_ref(outbase + ".dc", ow, oh, y_dc)
    write_ref(outbase + ".avg", ow, oh, avg_bytes)
    with open(outbase + ".exp", "w") as f:
        f.write("ok\n")


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "out"
    os.makedirs(out, exist_ok=True)
    cases = [
        # name, size, PIL subsampling (0=4:4:4, 1=4:2:2, 2=4:2:0), quality, extra save args
        ("qxga_420", (2048, 1536), 2, 85, {}),
        ("qxga_422", (2048, 1536), 1, 85, {}),   # what the OV3660 sends
        ("qxga_422_rst", (2048, 1536), 1, 85, {"restart_marker_blocks": 7}),
        ("qxga_420_rstrow", (2048, 1536), 2, 70, {"restart_marker_rows": 1}),
        ("vga_420", (640, 480), 2, 85, {}),
        ("vga_422", (640, 480), 1, 50, {}),
        ("vga_420_rst", (640, 480), 2, 90, {"restart_marker_blocks": 1}),
        ("vga_444", (640, 480), 0, 85, {}),
        ("odd_420", (1001, 751), 2, 85, {"restart_marker_blocks": 5}),
        ("odd_422", (1003, 749), 1, 95, {}),
        ("tiny_420", (17, 9), 2, 85, {}),
        ("vga_420_q100", (640, 480), 2, 100, {}),
        ("vga_prog", (640, 480), 2, 85, {"progressive": True}),
    ]
    for i, (name, size, sub, q, extra) in enumerate(cases):
        im = synth(size[0], size[1], seed=i + 1)
        path = os.path.join(out, name + ".jpg")
        im.save(path, quality=q, subsampling=sub, optimize=(i % 2 == 0), **extra)
        make_refs(path, os.path.join(out, name))
    g = synth(640, 480, seed=99).convert("L")
    g.save(os.path.join(out, "vga_gray.jpg"), quality=85)
    make_refs(os.path.join(out, "vga_gray.jpg"), os.path.join(out, "vga_gray"))

    extra_dir = os.path.join(out, "extra")
    if os.path.isdir(extra_dir):
        for f in sorted(os.listdir(extra_dir)):
            if f.lower().endswith((".jpg", ".jpeg")):
                p = os.path.join(extra_dir, f)
                make_refs(p, os.path.splitext(p)[0])
    print(f"samples written to {out}")


if __name__ == "__main__":
    main()
