#ifndef PERSON_PREPROCESS_H
#define PERSON_PREPROCESS_H

#include <stdint.h>

// Person-detection model input preparation: pick the part of the 1/8-scale grey
// frame the model should see, resize it to the model input, stretch its contrast.
//
// Pure C with no Arduino/ESP-IDF dependency (like jpeg_dc_luma) so
// tools/jpeg_dc_test can check the crop geometry and the resize on the host.

// How the 4:3 frame is mapped onto the (square) model input. Must match the
// resize mode the model was trained with: Edge Impulse applies that mode to every
// training image, so a model trained on centre-cropped squares and fed a squashed
// frame sees people ~25 % narrower than anything it learned from.
#define PD_RESIZE_SQUASH  0   // whole frame, aspect ratio ignored (EI "squash")
#define PD_RESIZE_CROP    1   // centred crop to the model's aspect ratio (EI "fit shortest axis")

struct PdRect {
    int x, y, w, h;
};

// The source rectangle for `mode`. PD_RESIZE_CROP reproduces Edge Impulse's
// calculate_crop_dims() + crop_and_interpolate_image() exactly, integer rounding
// included: the shorter axis is kept whole, the longer one trimmed to the model's
// aspect ratio and centred with (src - crop) / 2. At QXGA (256x192 decoded) and a
// 64x64 model that is x = 32, w = 192: the outer 1/8 of the frame on each side is
// not looked at. Anything else (PD_RESIZE_SQUASH) returns the whole frame.
static inline PdRect pdInputRect(int srcW, int srcH, int dstW, int dstH, int mode) {
    PdRect r = {0, 0, srcW, srcH};
    if (mode != PD_RESIZE_CROP || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return r;
    if (srcW > srcH) {
        r.w = (int)((uint32_t)dstW * (uint32_t)srcH / (uint32_t)dstH);
        if (r.w > srcW) r.w = srcW;   // model wider than the frame: EI would read past it
    } else {
        r.h = (int)((uint32_t)dstH * (uint32_t)srcW / (uint32_t)dstW);
        if (r.h > srcH) r.h = srcH;
    }
    if (r.w < 1) r.w = 1;
    if (r.h < 1) r.h = 1;
    r.x = (srcW - r.w) / 2;
    r.y = (srcH - r.h) / 2;
    return r;
}

// Bilinear resize of the rectangle `r` of a grey image (row stride `srcStride`) to
// dstW x dstH. Corner-aligned (the first and last output pixels sample the
// rectangle's edge pixels), which is the firmware's resize since 2.x; Edge Impulse's
// own resize_image() is top-left aligned, a sub-pixel difference. Only pixels inside
// `r` are read.
static inline void pdBilinearResize(const uint8_t* src, int srcStride, PdRect r,
                                    uint8_t* dst, int dstW, int dstH) {
    float xRatio = dstW > 1 ? (float)(r.w - 1) / (float)(dstW - 1) : 0.0f;
    float yRatio = dstH > 1 ? (float)(r.h - 1) / (float)(dstH - 1) : 0.0f;

    for (int y = 0; y < dstH; y++) {
        float srcY = y * yRatio;
        int y0 = (int)srcY;
        if (y0 > r.h - 1) y0 = r.h - 1;   // float rounding at the last row
        int y1 = y0 + 1 < r.h ? y0 + 1 : r.h - 1;
        float yFrac = srcY - y0;
        const uint8_t* row0 = src + (r.y + y0) * srcStride + r.x;
        const uint8_t* row1 = src + (r.y + y1) * srcStride + r.x;

        for (int x = 0; x < dstW; x++) {
            float srcX = x * xRatio;
            int x0 = (int)srcX;
            if (x0 > r.w - 1) x0 = r.w - 1;
            int x1 = x0 + 1 < r.w ? x0 + 1 : r.w - 1;
            float xFrac = srcX - x0;

            float top = row0[x0] * (1.0f - xFrac) + row0[x1] * xFrac;
            float bot = row1[x0] * (1.0f - xFrac) + row1[x1] * xFrac;
            dst[y * dstW + x] = (uint8_t)(top * (1.0f - yFrac) + bot * yFrac);
        }
    }
}

// Contrast-stretch the model input using the 1st/99th percentile of its histogram.
//
// FOMO was trained on well-exposed images. A night frame from this sensor occupies a
// narrow band of the range (say 20..70), so every feature the model looks for is
// compressed into a fraction of the input scale and scores hover just above the
// UNCERTAIN threshold. Stretching that band to 0..255 recovers the contrast the model
// expects, without touching the frame that gets saved or sent. It also makes the
// input independent of a constant brightness offset between decoders (the DC luma
// decoder reads ~3 levels brighter than the jpg2rgb565 round trip).
//
// Guard rails: if the band is already wide (>200) there is nothing to gain, and if it
// is extremely narrow (<20) the "signal" is sensor noise and stretching it would
// manufacture detail that is not there. Both cases are left alone.
#define PD_STRETCH_MIN_RANGE  20
#define PD_STRETCH_MAX_RANGE  200

static inline void pdStretchContrast(uint8_t* img, int pixels) {
    uint32_t hist[256] = {0};
    for (int i = 0; i < pixels; i++) hist[img[i]]++;

    const uint32_t tail = (uint32_t)(pixels * 0.01f);  // 1 % on each side
    uint32_t acc = 0;
    int lo = 0, hi = 255;
    for (int v = 0; v < 256; v++) { acc += hist[v]; if (acc > tail) { lo = v; break; } }
    acc = 0;
    for (int v = 255; v >= 0; v--) { acc += hist[v]; if (acc > tail) { hi = v; break; } }

    int range = hi - lo;
    if (range < PD_STRETCH_MIN_RANGE || range > PD_STRETCH_MAX_RANGE) return;

    // Precompute the mapping — 256 divisions instead of one per pixel.
    uint8_t lut[256];
    for (int v = 0; v < 256; v++) {
        int out = ((v - lo) * 255) / range;
        lut[v] = (uint8_t)(out < 0 ? 0 : (out > 255 ? 255 : out));
    }
    for (int i = 0; i < pixels; i++) img[i] = lut[img[i]];
}

#endif // PERSON_PREPROCESS_H
