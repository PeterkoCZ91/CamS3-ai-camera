// Host test for include/person_preprocess.h (person-detection model input).
// Built and run by run.sh under ASan/UBSan.
//
//  1. pdInputRect(PD_RESIZE_CROP) equals Edge Impulse's calculate_crop_dims() plus
//     the (src - crop) / 2 centring of crop_and_interpolate_image(), reimplemented
//     here from the SDK source, for every source size up to 400x400.
//  2. pdBilinearResize reads only inside the rectangle: the source is allocated at
//     exactly W*H on the heap (ASan catches reads past it) and everything outside
//     the rectangle is 255 while the inside is < 255, so any stray read shows up in
//     the output. Corners map to the rectangle's corner pixels (within 1).
//  3. With the whole frame as the rectangle (PD_RESIZE_SQUASH) the output is
//     bit-identical to the firmware's previous bilinearResize().

#include "person_preprocess.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

static int g_fail = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); if (++g_fail > 20) std::exit(1); } } while (0)

// Edge Impulse dsp/image/processing.cpp, calculate_crop_dims() + offsets.
static void eiCrop(int srcW, int srcH, int dstW, int dstH, int& x, int& y, int& w, int& h) {
    if (srcW > srcH) { w = (uint32_t)(dstW * srcH) / dstH; h = srcH; }
    else             { h = (uint32_t)(dstH * srcW) / dstW; w = srcW; }
    x = (srcW - w) / 2;
    y = (srcH - h) / 2;
}

// The firmware's bilinearResize() before person_preprocess.h, verbatim.
static void oldBilinearResize(const uint8_t* src, int srcW, int srcH,
                              uint8_t* dst, int dstW, int dstH) {
    float xRatio = (float)(srcW - 1) / (float)(dstW - 1);
    float yRatio = (float)(srcH - 1) / (float)(dstH - 1);
    for (int y = 0; y < dstH; y++) {
        float srcY = y * yRatio;
        int y0 = (int)srcY;
        int y1 = std::min(y0 + 1, srcH - 1);
        float yFrac = srcY - y0;
        for (int x = 0; x < dstW; x++) {
            float srcX = x * xRatio;
            int x0 = (int)srcX;
            int x1 = std::min(x0 + 1, srcW - 1);
            float xFrac = srcX - x0;
            float top = src[y0 * srcW + x0] * (1.0f - xFrac) + src[y0 * srcW + x1] * xFrac;
            float bot = src[y1 * srcW + x0] * (1.0f - xFrac) + src[y1 * srcW + x1] * xFrac;
            dst[y * dstW + x] = (uint8_t)(top * (1.0f - yFrac) + bot * yFrac);
        }
    }
}

int main() {
    const int MW = 64, MH = 64;

    // 1. Crop geometry.
    PdRect q = pdInputRect(256, 192, MW, MH, PD_RESIZE_CROP);   // QXGA at 1/8
    CHECK(q.x == 32 && q.y == 0 && q.w == 192 && q.h == 192, "QXGA crop %d,%d %dx%d", q.x, q.y, q.w, q.h);
    PdRect sq = pdInputRect(256, 192, MW, MH, PD_RESIZE_SQUASH);
    CHECK(sq.x == 0 && sq.y == 0 && sq.w == 256 && sq.h == 192, "squash rect");
    long cases = 0;
    for (int w = 1; w <= 400; w++) {
        for (int h = 1; h <= 400; h++) {
            int ex, ey, ew, eh;
            eiCrop(w, h, MW, MH, ex, ey, ew, eh);
            PdRect r = pdInputRect(w, h, MW, MH, PD_RESIZE_CROP);
            CHECK(r.x == ex && r.y == ey && r.w == ew && r.h == eh,
                  "crop %dx%d: got %d,%d %dx%d, EI %d,%d %dx%d", w, h, r.x, r.y, r.w, r.h, ex, ey, ew, eh);
            CHECK(r.x >= 0 && r.y >= 0 && r.x + r.w <= w && r.y + r.h <= h && r.w >= 1 && r.h >= 1,
                  "crop %dx%d out of frame", w, h);
            cases++;
        }
    }
    // A non-square model, both orientations (the EI formula keeps the short axis).
    for (int w = 2; w <= 200; w += 7) for (int h = 2; h <= 200; h += 5) {
        int ex, ey, ew, eh;
        eiCrop(w, h, 96, 48, ex, ey, ew, eh);
        PdRect r = pdInputRect(w, h, 96, 48, PD_RESIZE_CROP);
        bool eiFits = ew <= w && eh <= h;
        if (eiFits) CHECK(r.x == ex && r.y == ey && r.w == ew && r.h == eh, "96x48 crop %dx%d", w, h);
        CHECK(r.x >= 0 && r.y >= 0 && r.x + r.w <= w && r.y + r.h <= h, "96x48 crop %dx%d out of frame", w, h);
        cases++;
    }

    // 2. Reads stay inside the rectangle; corners land on corners.
    const int sizes[][2] = {{256, 192}, {320, 240}, {200, 150}, {80, 60}, {75, 57}, {192, 256}, {64, 64}, {3, 2}};
    for (auto& sz : sizes) {
        int W = sz[0], H = sz[1];
        for (int mode : {PD_RESIZE_CROP, PD_RESIZE_SQUASH}) {
            PdRect r = pdInputRect(W, H, MW, MH, mode);
            uint8_t* src = (uint8_t*)std::malloc((size_t)W * H);   // exact size for ASan
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
                bool in = x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
                src[y * W + x] = in ? (uint8_t)((x * 7 + y * 13) % 200) : 255;
            }
            std::vector<uint8_t> dst(MW * MH);
            pdBilinearResize(src, W, r, dst.data(), MW, MH);
            int stray = 0;
            for (uint8_t v : dst) if (v >= 200) stray++;
            CHECK(stray == 0, "%dx%d mode %d: %d output pixels came from outside the rect", W, H, mode, stray);
            // Within 1: the float ratio can land a hair below the last pixel
            // (e.g. 63 * (255/63.f) = 254.99998) and the result is truncated. The old
            // resize did the same (see 3.), so this is kept for bit-compatibility.
            auto at = [&](int x, int y) { return src[(r.y + y) * W + r.x + x]; };
            auto near = [](int a, int b) { return a - b <= 1 && b - a <= 1; };
            CHECK(near(dst[0], at(0, 0)), "%dx%d mode %d: top-left", W, H, mode);
            CHECK(near(dst[MW - 1], at(r.w - 1, 0)), "%dx%d mode %d: top-right", W, H, mode);
            CHECK(near(dst[(MH - 1) * MW], at(0, r.h - 1)), "%dx%d mode %d: bottom-left", W, H, mode);
            CHECK(near(dst[MH * MW - 1], at(r.w - 1, r.h - 1)), "%dx%d mode %d: bottom-right %d vs %d",
                  W, H, mode, dst[MH * MW - 1], at(r.w - 1, r.h - 1));
            std::free(src);
            cases++;
        }
    }

    // 3. Squash == the previous firmware resize, bit for bit.
    srand(7);
    for (auto& sz : sizes) {
        int W = sz[0], H = sz[1];
        if (W < 2 || H < 2) continue;
        std::vector<uint8_t> src((size_t)W * H);
        for (auto& v : src) v = (uint8_t)(rand() & 0xFF);
        std::vector<uint8_t> a(MW * MH), b(MW * MH);
        pdBilinearResize(src.data(), W, pdInputRect(W, H, MW, MH, PD_RESIZE_SQUASH), a.data(), MW, MH);
        oldBilinearResize(src.data(), W, H, b.data(), MW, MH);
        CHECK(a == b, "%dx%d: squash differs from the old resize", W, H);
        cases++;
    }

    // Stretch: a narrow band is spread to 0..255, a flat or full-range image untouched.
    {
        std::vector<uint8_t> img(MW * MH);
        for (size_t i = 0; i < img.size(); i++) img[i] = (uint8_t)(40 + i % 41);   // 40..80
        pdStretchContrast(img.data(), (int)img.size());
        auto mm = std::minmax_element(img.begin(), img.end());
        CHECK(*mm.first == 0 && *mm.second == 255, "stretch 40..80 -> %d..%d", *mm.first, *mm.second);
        std::vector<uint8_t> flat(MW * MH, 90);
        pdStretchContrast(flat.data(), (int)flat.size());
        CHECK(flat[0] == 90 && flat.back() == 90, "flat image changed");
        cases++;
    }

    std::printf("preprocess: %ld cases, %d failures\n", cases, g_fail);
    return g_fail ? 1 : 0;
}
