#include "motion_detect.h"
#include "ws_log.h"

#ifdef INCLUDE_MOTION_DETECT

#include "config.h"
#include "camera_manager.h"
#include "image_utils.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_task_wdt.h>
#include <math.h>
#include <string.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "jpeg_dc_luma.h"

// 1 = decode frames with the DC-only luma decoder (src/jpeg_dc_luma.cpp) and use
// jpg2rgb565 only for frames it cannot handle; 0 = always jpg2rgb565, the 2.4.0
// behaviour. Build with -DMOTION_DC_DECODE=0 to rule the new decoder out when
// chasing a motion problem.
#ifndef MOTION_DC_DECODE
#define MOTION_DC_DECODE 1
#endif

#ifdef INCLUDE_SD_CARD
#include <SD.h>
#include "sd_store.h"
#endif

#ifdef INCLUDE_TELEGRAM
#include "telegram.h"
#endif

#if defined(INCLUDE_PERSON_DETECT) && !defined(LITE_MODE)
#include "person_detection.h"
#endif

#ifdef INCLUDE_ZONES
#include "zone_manager.h"
#endif

#ifdef INCLUDE_EVENT_LOG
#include "event_log.h"
#endif

static const char* TAG = "Motion";

// PSRAM buffers
// decodeBuffer is sized for the MAX decoded JPEG output at JPG_SCALE_8X
// (tjpgd writes source_W/8 * source_H/8 * 2 bytes and does not honour any
// target-size hint). grayFrame stays at the analysis size — we subsample.
// The DC decoder writes 1 byte per pixel into the same buffer, so it always fits.
static uint8_t*  decodeBuffer = NULL;  // RGB565 or 8-bit luma, up to MAX_W*MAX_H*2
static uint8_t*  grayFrame    = NULL;  // Grayscale 80x60 = 4800 bytes
static uint8_t*  blockGrid    = NULL;  // Block averages 20x15 = 300 bytes
static float*    bgModel      = NULL;  // EMA background model 20x15 floats
static uint8_t*  diffMask     = NULL;  // Current diff mask 20x15
static uint8_t*  prevDiffMask = NULL;  // Previous diff mask for temporal filter
// millis() since which each block has been continuously flagged (0 = not flagged).
// Drives ghost absorption (MOTION_GHOST_ABSORB_MS). PSRAM like the other grids.
static uint32_t* flaggedSince = NULL;

// State
static volatile bool motionDetected = false;
static volatile unsigned long lastMotionTime = 0;
static volatile uint32_t motionEventCount = 0;
static int trainingCount = 0;
static int consecutiveMotionFrames = 0;
static bool bgResetRequested = false;
static int prevAvgBrightness = -1;
// Timestamp of the last ring frame analysed / millis() of the last fired event.
static uint32_t lastAnalysedTs = 0;
static unsigned long lastEventTime = 0;
static MotionDebugInfo debugInfo = {};
// millis() of the previous analysed frame, for the time-based motion-block EMA.
static uint32_t lastAnalysisMs = 0;
static uint32_t ghostAbsorbedTotal = 0;
// True once the current motion episode (motionDetected run) has fired an event.
static bool episodeFired = false;

// Every path that rebuilds the background (reset, brightness jump, lighting reject,
// training) also restarts the ghost timers, or a block flagged before the rebuild
// would be absorbed early after it.
static void clearGhostTimers() {
    if (flaggedSince) memset(flaggedSince, 0, MOTION_GRID_SIZE * sizeof(uint32_t));
}
static portMUX_TYPE debugMux = portMUX_INITIALIZER_UNLOCKED;

// Cascade semaphore — signals person detection task
static SemaphoreHandle_t cascadeSemaphore = NULL;

// Region of interest. roiMask[i] == 0 means "ignore this block".
// roiActiveBlocks is the denominator for the trigger percentage, so masking off
// half the frame does not halve the effective sensitivity in the rest of it.
// The HTTP task writes it while the motion task reads it, so writers build the new
// mask in a local copy and publish it (mask + count together) under a short
// critical section; the motion task takes one snapshot per frame.
static uint8_t roiMask[MOTION_GRID_SIZE];
static int     roiActiveBlocks = MOTION_GRID_SIZE;
static portMUX_TYPE roiMux = portMUX_INITIALIZER_UNLOCKED;

void motionDetectClearRoiMask() {
    uint8_t all[MOTION_GRID_SIZE];
    memset(all, 1, sizeof(all));
    portENTER_CRITICAL(&roiMux);
    memcpy(roiMask, all, sizeof(roiMask));
    roiActiveBlocks = MOTION_GRID_SIZE;
    portEXIT_CRITICAL(&roiMux);
}

bool motionDetectSetRoiMask(const char* mask, int len) {
    if (!mask || len != MOTION_GRID_SIZE) {
        motionDetectClearRoiMask();
        return false;
    }
    int active = 0;
    uint8_t local[MOTION_GRID_SIZE];
    for (int i = 0; i < MOTION_GRID_SIZE; i++) {
        local[i] = (mask[i] == '0') ? 0 : 1;
        if (local[i]) active++;
    }
    // An all-zero mask would make detection impossible; treat it as "no mask".
    if (active == 0) {
        motionDetectClearRoiMask();
        return false;
    }
    portENTER_CRITICAL(&roiMux);
    memcpy(roiMask, local, sizeof(roiMask));
    roiActiveBlocks = active;
    portEXIT_CRITICAL(&roiMux);
    return true;
}

int motionDetectRoiActiveBlocks() { return roiActiveBlocks; }

// PSRAM scratch for a JPEG copied out of its ring slot, allocated once in
// motionDetectInit() and held. Two uses, both so a ring slot is never held across
// slow work:
//  - every analysed frame is copied here and its slot released BEFORE the decode.
//    At QXGA a jpg2rgb565 1/8 decode takes ~0.65 s (1.1-1.7 s on core 0) and, worse, may first wait
//    for the decode lock while the person/face task decodes (the DC decoder is much
//    faster, but jpg2rgb565 remains the fallback); holding the slot all that time pinned
//    one of the 3 ring slots and pushed the capture task towards ring-full drops.
//  - Telegram enqueue and SD writes (SD can block for hundreds of ms, and
//    telegramSendPhoto may persist synchronously when its queue is full).
// Reusing it for both is safe: the decode has finished before an event copies the
// latest frame for SD/Telegram. Only the motion task touches this buffer.
// NULL when the 768 kB allocation failed: motion then decodes straight from the slot
// as it used to (and SD/Telegram send no photo) rather than stopping altogether.
static uint8_t* jpegCopy = NULL;

#if defined(INCLUDE_SD_CARD) || defined(INCLUDE_TELEGRAM)

// Copies the latest frame into jpegCopy and releases its slot. Returns the length,
// or 0 when there is no frame, no buffer, or the frame exceeds the buffer.
static size_t copyLatestJpeg() {
    if (!jpegCopy) return 0;
    const uint8_t* b = NULL;
    size_t l = 0;
    int h = ringBufferGetLatest(&b, &l);
    if (h < 0) return 0;
    size_t out = 0;
    if (l > 0 && l <= IMG_JPEG_COPY_MAX) {
        memcpy(jpegCopy, b, l);
        out = l;
    }
    ringBufferRelease(h);
    return out;
}
#endif

#ifdef INCLUDE_TELEGRAM
// millis() when a motion notification was deferred pending the person verdict.
// 0 = nothing pending.
static unsigned long fallbackArmedAt = 0;

static void sendMotionNotification() {
    if (appConfig.telegram.photo_on_motion) {
        size_t tgLen = copyLatestJpeg();
        if (tgLen > 0) {
            telegramSendPhoto(jpegCopy, tgLen, "Pohyb detekován");
        }
    } else {
        telegramSendText("Pohyb detekován");
    }
}

// Send the deferred motion notification once the fallback window has elapsed,
// unless person detection notified in the meantime.
static void serviceMotionFallback() {
    if (fallbackArmedAt == 0) return;
    if (millis() - fallbackArmedAt < MOTION_AI_FALLBACK_MS) return;

    unsigned long armedAt = fallbackArmedAt;
    fallbackArmedAt = 0;

    #if defined(INCLUDE_PERSON_DETECT) && !defined(LITE_MODE)
    unsigned long personNotified = getLastPersonNotifyTime();
    // Notified after we armed → the person path already told the user; stay quiet.
    if (personNotified != 0 && (long)(personNotified - armedAt) >= 0) {
        return;
    }
    #endif

    if (!appConfig.telegram.enabled || !appConfig.telegram.notify_on_motion) return;
    if (!isWithinActiveHours()) return;
    logCapture("[%s] Person detection did not confirm in %dms — motion fallback\n",
               TAG, MOTION_AI_FALLBACK_MS);
    sendMotionNotification();
}
#endif  // INCLUDE_TELEGRAM

#if MOTION_DC_DECODE
// Workspace of the DC-only decoder (Huffman lookup tables, ~26 kB, PSRAM). Owned by
// the motion task alone, which is what makes the decoder safe without
// cameraDecodeLock(): jpeg_dc_luma keeps no globals, all its state is here.
// NULL when the allocation failed: every frame then goes through jpg2rgb565.
static JpegDcWork* dcWork = NULL;
static uint32_t dcFallbacks = 0;        // frames the DC decoder handed to jpg2rgb565
static JpegDcFallbackStats dcStats;     // why (last + per-reason counters); motion task is the only writer
static uint32_t dcLastFallbackLog = 0;  // millis(), rate-limits the fallback log line
#endif

// Pixel readers for subsampleToGrayscale: one per decoder output format.
struct Rgb565Px {
    static inline uint8_t gray(const uint8_t* buf, int i) {
        return imgRgb565ToGray(((const uint16_t*)buf)[i]);
    }
};
struct LumaPx {
    static inline uint8_t gray(const uint8_t* buf, int i) { return buf[i]; }
};

// Box-filter (area-average) downsample from the decoder output at srcW x srcH to
// grayscale at dstW x dstH. Used to bring the JPEG decoder's actual output (e.g.
// 200x150 at UXGA) down to the motion analysis size (80x60). Averaging every source
// pixel that falls into a destination cell avoids the aliasing / noise amplification
// that nearest-neighbour caused on sensor-noise dominated scenes.
template <typename Px>
static void subsampleToGrayscale(const uint8_t* src, int srcW, int srcH,
                                 uint8_t* gray, int dstW, int dstH) {
    for (int y = 0; y < dstH; y++) {
        int sy0 = (y * srcH) / dstH;
        int sy1 = ((y + 1) * srcH) / dstH;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < dstW; x++) {
            int sx0 = (x * srcW) / dstW;
            int sx1 = ((x + 1) * srcW) / dstW;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            uint32_t sum = 0;
            int count = 0;
            for (int iy = sy0; iy < sy1; iy++) {
                int row = iy * srcW;
                for (int ix = sx0; ix < sx1; ix++) {
                    sum += Px::gray(src, row + ix);
                    count++;
                }
            }
            gray[y * dstW + x] = (uint8_t)(sum / count);
        }
    }
}

// 4x4 block averaging: 80x60 grayscale -> 20x15 block grid
static void computeBlockGrid(const uint8_t* gray, uint8_t* blocks) {
    for (int by = 0; by < MOTION_GRID_H; by++) {
        for (int bx = 0; bx < MOTION_GRID_W; bx++) {
            uint32_t sum = 0;
            for (int dy = 0; dy < 4; dy++) {
                for (int dx = 0; dx < 4; dx++) {
                    int px = bx * 4 + dx;
                    int py = by * 4 + dy;
                    sum += gray[py * MOTION_DECODE_W + px];
                }
            }
            blocks[by * MOTION_GRID_W + bx] = (uint8_t)(sum / 16);
        }
    }
}

// Compute average brightness of block grid
static float computeAvgBrightness(const uint8_t* blocks) {
    uint32_t sum = 0;
    for (int i = 0; i < MOTION_GRID_SIZE; i++) {
        sum += blocks[i];
    }
    return (float)sum / MOTION_GRID_SIZE;
}

// Get current sensor AGC gain
static int getSensorGain() {
    sensor_t* s = esp_camera_sensor_get();
    if (s && s->status.agc_gain >= 0) {
        return s->status.agc_gain;
    }
    return 0;
}

// Spatial filter: count neighbors with motion for each block
static int spatialFilter(const uint8_t* mask, uint8_t* filtered, int minNeighbors) {
    int clustered = 0;
    for (int y = 0; y < MOTION_GRID_H; y++) {
        for (int x = 0; x < MOTION_GRID_W; x++) {
            int idx = y * MOTION_GRID_W + x;
            if (!mask[idx]) {
                filtered[idx] = 0;
                continue;
            }
            // Count active neighbors (8-connectivity)
            int neighbors = 0;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (dx == 0 && dy == 0) continue;
                    int nx = x + dx, ny = y + dy;
                    if (nx >= 0 && nx < MOTION_GRID_W && ny >= 0 && ny < MOTION_GRID_H) {
                        if (mask[ny * MOTION_GRID_W + nx]) neighbors++;
                    }
                }
            }
            // Keep block only if it has enough neighboring motion blocks.
            filtered[idx] = (neighbors >= minNeighbors) ? 1 : 0;
            if (filtered[idx]) clustered++;
        }
    }
    return clustered;
}

bool motionDetectInit() {
    // decodeBuffer must accommodate the JPEG decoder's actual output size
    // (source_W/8 * source_H/8 * 2). Allocate for the sensor's largest frame so
    // no frame_size can ever overflow it (QSXGA 2560x1920 / 8 = 320x240).
    decodeBuffer = (uint8_t*)ps_malloc(IMG_DECODE_MAX_SZ);
    grayFrame    = (uint8_t*)ps_malloc(MOTION_DECODE_W * MOTION_DECODE_H);
    blockGrid    = (uint8_t*)ps_malloc(MOTION_GRID_SIZE);
    bgModel      = (float*)ps_malloc(MOTION_GRID_SIZE * sizeof(float));
    diffMask     = (uint8_t*)ps_calloc(MOTION_GRID_SIZE, 1);
    prevDiffMask = (uint8_t*)ps_calloc(MOTION_GRID_SIZE, 1);
    flaggedSince = (uint32_t*)ps_calloc(MOTION_GRID_SIZE, sizeof(uint32_t));

    if (!decodeBuffer || !grayFrame || !blockGrid || !bgModel || !diffMask || !prevDiffMask ||
        !flaggedSince) {
        logCapture("[%s] Failed to allocate PSRAM buffers!\n", TAG);
        return false;
    }

    // Optional: without it motion still works, holding the ring slot during decode.
    // Allocated here, once, so a failure is logged once instead of retried per frame.
    jpegCopy = (uint8_t*)ps_malloc(IMG_JPEG_COPY_MAX);
    if (!jpegCopy) {
        logCapture("[%s] No PSRAM for the %u kB JPEG copy buffer: decoding from the ring slot "
                   "(slot held during decode), no SD/Telegram motion photos\n",
                   TAG, (unsigned)(IMG_JPEG_COPY_MAX / 1024));
    }

    #if MOTION_DC_DECODE
    dcWork = (JpegDcWork*)ps_malloc(sizeof(JpegDcWork));
    if (dcWork) {
        logCapture("[%s] Frame decoder: DC-only luma (jpg2rgb565 fallback for unsupported frames)\n",
                   TAG);
    } else {
        logCapture("[%s] Frame decoder: jpg2rgb565 (no PSRAM for the %u B DC decoder workspace)\n",
                   TAG, (unsigned)sizeof(JpegDcWork));
    }
    #else
    logCapture("[%s] Frame decoder: jpg2rgb565 (DC decoder disabled at build time)\n", TAG);
    #endif

    // Initialize background model
    for (int i = 0; i < MOTION_GRID_SIZE; i++) {
        bgModel[i] = 128.0f;
    }
    trainingCount = 0;

    // Whole frame active unless a stored ROI mask is applied (see main.cpp).
    motionDetectClearRoiMask();

    logCapture("[%s] Advanced motion detection initialized (decode %dx%d, grid %dx%d)\n",
                  TAG, MOTION_DECODE_W, MOTION_DECODE_H, MOTION_GRID_W, MOTION_GRID_H);
    return true;
}

void motionDetectSetSemaphore(SemaphoreHandle_t sem) {
    cascadeSemaphore = sem;
}

void motionDetectResetBackground() {
    bgResetRequested = true;
}

void motionDetectTask(void* param) {
    logCapture("[%s] Motion detection task started\n", TAG);
    esp_task_wdt_add(NULL);

    while (true) {
        esp_task_wdt_reset();

        #ifdef INCLUDE_TELEGRAM
        // Serviced first and unconditionally: several paths below `continue`, and a
        // deferred notification must not be stranded by one of them.
        serviceMotionFallback();
        #endif

        if (!appConfig.motion.enabled) {
            motionDetected = false;
            episodeFired = false;
            clearGhostTimers();   // a block flagged before the pause is not a 60 s ghost
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        // Handle background reset request
        if (bgResetRequested) {
            for (int i = 0; i < MOTION_GRID_SIZE; i++) {
                bgModel[i] = 128.0f;
            }
            trainingCount = 0;
            consecutiveMotionFrames = 0;
            prevAvgBrightness = -1;
            clearGhostTimers();
            bgResetRequested = false;
            logCapture("[%s] Background model reset\n", TAG);
        }

        // Get latest frame from ring buffer, together with the dimensions it was
        // actually captured at — the config can change between capture and decode.
        const uint8_t* buf = NULL;
        size_t len = 0;
        uint16_t srcW = 0, srcH = 0;
        int rh = ringBufferGetLatest(&buf, &len, &srcW, &srcH);
        if (rh < 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        // Same frame as last pass (idle_fps < 5 Hz poll): skip, otherwise one frame
        // counts as several "consecutive" frames and defeats the temporal filter.
        uint32_t frameTs = ringBufferGetTimestamp(rh);
        if (frameTs == lastAnalysedTs) {
            ringBufferRelease(rh);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        // Refuse to decode anything that would not fit — checked before the
        // decode, not after, because jpg2rgb565 has no output bound.
        int decW = 0, decH = 0;
        if (!imgDecodeFits(srcW, srcH, IMG_DECODE_MAX_SZ, decW, decH)) {
            ringBufferRelease(rh);
            logCapture("[%s] Frame %ux%u would decode to %dx%d, over buffer — skipping\n",
                          TAG, srcW, srcH, decW, decH);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        // Copy the JPEG out and give the slot back before anything slow (see
        // jpegCopy). decW/decH above were derived from the dimensions the ring
        // reported for THIS frame, so they stay valid for the copy. The ring never
        // holds a frame larger than IMG_JPEG_COPY_MAX (it is the slot size); the
        // length check is only a guard. Without a copy buffer (or on that guard)
        // decode from the slot and release it afterwards, the pre-copy behaviour.
        const uint8_t* src = buf;
        bool slotHeld = true;
        if (jpegCopy && len > 0 && len <= IMG_JPEG_COPY_MAX) {
            memcpy(jpegCopy, buf, len);
            ringBufferRelease(rh);
            slotHeld = false;
            src = jpegCopy;
            buf = NULL;   // the slot may be overwritten from here on
        }

        lastAnalysedTs = frameTs;
        uint32_t t0 = millis();

        // Step 1: JPEG decode at 1/8 scale.
        // Lock wait and decode are timed separately: a long decode_ms used to mix
        // "the decoder is slow at this resolution" with "another task held the lock",
        // and the two need opposite fixes. decode_ms is the whole decode step: a
        // failed DC attempt plus the jpg2rgb565 fallback both count.
        bool decoded = false;
        bool lumaOut = false;   // decodeBuffer holds 8-bit luma, not RGB565
        bool tryTjpgd = true;
        uint32_t decodeWaitTime = 0;
        uint32_t decodeTime = 0;

        #if MOTION_DC_DECODE
        // Why a purpose-built decoder (see jpeg_dc_luma.h): motion needs only a
        // 1/8 grey image, i.e. one DC value per luma block. jpg2rgb565 spends
        // ~0.65 s per QXGA frame in tjpgd's bit-serial Huffman decoder; skipping
        // AC values by length with lookup tables does the same pass several times
        // faster. bitbank2 JPEGDEC would also be faster, but it outputs RGB, adds
        // a library, and gives no access to per-block coefficients (a later
        // sharpness metric wants exactly those).
        // No cameraDecodeLock(): the decoder keeps all state in dcWork, which only
        // this task touches, so it cannot collide with tjpgd in other tasks.
        if (dcWork) {
            int dw = 0, dh = 0;
            JpegDcResult r = jpegDcLumaDecode(src, len, decodeBuffer, IMG_DECODE_MAX_SZ,
                                              &dw, &dh, dcWork);
            decodeTime = millis() - t0;
            if (r == JDC_OK && dw == decW && dh == decH) {
                decoded = true;
                lumaOut = true;
                tryTjpgd = false;
            } else {
                // The header's own size disagreeing with what the ring reported
                // for this frame means jpg2rgb565 would size its output from a
                // number imgDecodeFits() never checked: skip the frame instead.
                if (dw != 0 && (dw != decW || dh != decH)) tryTjpgd = false;
                if (r == JDC_TOO_BIG) tryTjpgd = false;
                dcFallbacks++;
                jpegDcStatsRecord(&dcStats, r, dcWork, dw, dh, decW, decH, len, millis());
                if (dcLastFallbackLog == 0 || millis() - dcLastFallbackLog > 60000) {
                    dcLastFallbackLog = millis();
                    logCapture("[%s] DC decoder: %s (%dx%d, expected %dx%d), %s; %lu so far\n",
                               TAG, jpegDcResultName(r), dw, dh, decW, decH,
                               tryTjpgd ? "using jpg2rgb565" : "frame skipped",
                               (unsigned long)dcFallbacks);
                }
            }
        }
        #endif

        if (tryTjpgd) {
            // tjpgd is not reentrant — serialize with other detection tasks.
            uint32_t tWait = millis();
            if (cameraDecodeLock()) {
                uint32_t tLocked = millis();
                decodeWaitTime = tLocked - tWait;
                decoded = jpg2rgb565(src, len, decodeBuffer, JPG_SCALE_8X);
                decodeTime += millis() - tLocked;
                cameraDecodeUnlock();
            } else {
                decodeWaitTime = millis() - tWait;
            }
        }
        if (slotHeld) ringBufferRelease(rh);

        if (!decoded) {
            portENTER_CRITICAL(&debugMux);
            debugInfo.decode_wait_ms = decodeWaitTime;
            portEXIT_CRITICAL(&debugMux);
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        uint32_t t1 = millis();

        // Step 2: decoder output (decW x decH) -> Grayscale (MOTION_DECODE_W x
        // MOTION_DECODE_H), box-filtered so the whole frame contributes, not just the
        // top-left corner. The DC decoder's luma is the JPEG's own Y; the RGB565
        // path loses the low bits of each channel first, so it reads ~3 levels
        // darker on the same scene (measured on a real frame: 41.6 vs 45.0).
        if (lumaOut) {
            subsampleToGrayscale<LumaPx>(decodeBuffer, decW, decH,
                                         grayFrame, MOTION_DECODE_W, MOTION_DECODE_H);
        } else {
            subsampleToGrayscale<Rgb565Px>(decodeBuffer, decW, decH,
                                           grayFrame, MOTION_DECODE_W, MOTION_DECODE_H);
        }
        taskYIELD();

        // Step 3: 4x4 block averaging
        computeBlockGrid(grayFrame, blockGrid);
        taskYIELD();

        // Step 4: Compute brightness and sensor state
        float avgBrightness = computeAvgBrightness(blockGrid);
        int sensorGain = getSensorGain();
        bool isNight = (avgBrightness < appConfig.motion.brightness_min);

        // Step 5: Determine EMA alpha
        float alpha = isNight ? appConfig.motion.ema_alpha_night : appConfig.motion.ema_alpha_day;

        // Step 6: Update background model (EMA)
        bool isTraining = (trainingCount < appConfig.motion.training_frames);
        if (isTraining) {
            // Fast learning during training phase
            float trainAlpha = 0.5f;
            for (int i = 0; i < MOTION_GRID_SIZE; i++) {
                bgModel[i] = bgModel[i] * trainAlpha + (float)blockGrid[i] * (1.0f - trainAlpha);
            }
            trainingCount++;
            prevAvgBrightness = (int)avgBrightness;
            clearGhostTimers();
            motionDetected = false;
            episodeFired = false;
            vTaskDelay(pdMS_TO_TICKS(200));

            // Update debug info
            portENTER_CRITICAL(&debugMux);
            debugInfo.avg_brightness = avgBrightness;
            debugInfo.training = true;
            debugInfo.decode_ms = decodeTime;
            debugInfo.decode_wait_ms = decodeWaitTime;
            portEXIT_CRITICAL(&debugMux);
            continue;
        }

        // Step 7: AGC-adaptive threshold + hysteresis.
        // Night suppression keeps detection active, but raises the per-block
        // threshold and later requires denser clusters instead of muting all
        // night-time motion.
        bool nightSuppressionActive = appConfig.motion.night_suppress && isNight;
        float adaptiveThreshold = (float)appConfig.motion.threshold +
                                  (float)sensorGain * appConfig.motion.agc_gain_factor;
        if (motionDetected) {
            adaptiveThreshold *= 0.70f;
        }
        if (nightSuppressionActive) {
            adaptiveThreshold *= MOTION_NIGHT_THRESHOLD_MULT;
        }

        // Sudden frame-wide brightness jumps are global illumination events,
        // not object motion. Reset the model to the current frame immediately.
        int brightnessDelta = (prevAvgBrightness >= 0)
            ? abs((int)avgBrightness - prevAvgBrightness)
            : 0;
        if (prevAvgBrightness >= 0 && brightnessDelta > MOTION_BRIGHTNESS_JUMP) {
            for (int i = 0; i < MOTION_GRID_SIZE; i++) {
                bgModel[i] = (float)blockGrid[i];
            }
            motionDetected = false;
            episodeFired = false;
            consecutiveMotionFrames = 0;
            clearGhostTimers();
            int oldBrightness = prevAvgBrightness;
            prevAvgBrightness = (int)avgBrightness;

            uint32_t analysisTime = millis() - t1;
            portENTER_CRITICAL(&debugMux);
            debugInfo.changed_pct = 0.0f;
            debugInfo.avg_brightness = avgBrightness;
            debugInfo.sensor_gain = sensorGain;
            debugInfo.adaptive_threshold = adaptiveThreshold;
            debugInfo.active_blocks = 0;
            debugInfo.clustered_blocks = 0;
            debugInfo.consecutive_frames = 0;
            debugInfo.night_mode = isNight;
            debugInfo.training = false;
            debugInfo.decode_ms = decodeTime;
            debugInfo.decode_wait_ms = decodeWaitTime;
            debugInfo.analysis_ms = analysisTime;
            portEXIT_CRITICAL(&debugMux);

            logCapture("[%s] Brightness jump %d -> %.0f, background reset\n",
                          TAG, oldBrightness, avgBrightness);
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        prevAvgBrightness = (int)avgBrightness;

        // Step 8: Compare against background model. Motion blocks still drift
        // slowly toward the current frame so gradual light changes do not build
        // permanent false positives.
        memcpy(prevDiffMask, diffMask, MOTION_GRID_SIZE);
        memset(diffMask, 0, MOTION_GRID_SIZE);

        // One consistent ROI snapshot per frame (HTTP task may replace it any time).
        uint8_t roiLocal[MOTION_GRID_SIZE];
        int roiActiveLocal;
        portENTER_CRITICAL(&roiMux);
        memcpy(roiLocal, roiMask, MOTION_GRID_SIZE);
        roiActiveLocal = roiActiveBlocks;
        portEXIT_CRITICAL(&roiMux);

        // Motion-block learning rate for the time that really passed since the
        // previous analysed frame (see MOTION_EMA_ALPHA_MOTION). The day/night alphas
        // for quiet blocks stay per frame: they are user-tuned values, and a slower
        // loop only makes quiet blocks adapt more slowly, never fire more often.
        uint32_t nowMs = millis();
        uint32_t frameDt = lastAnalysisMs ? (nowMs - lastAnalysisMs) : MOTION_EMA_DESIGN_PERIOD_MS;
        lastAnalysisMs = nowMs;
        if (frameDt > MOTION_EMA_MAX_DT_MS) frameDt = MOTION_EMA_MAX_DT_MS;
        if (frameDt < 1) frameDt = 1;
        const float alphaMotion = powf(MOTION_EMA_ALPHA_MOTION,
                                       (float)frameDt / (float)MOTION_EMA_DESIGN_PERIOD_MS);

        int activeBlocks = 0;
        int ghostsNow = 0;
        for (int i = 0; i < MOTION_GRID_SIZE; i++) {
            float diff = fabsf((float)blockGrid[i] - bgModel[i]);
            float relDiff = diff / (bgModel[i] + 1.0f);
            if (diff > adaptiveThreshold && relDiff > MOTION_REL_THRESHOLD) {
                // Ghost absorption (MOTION_GHOST_ABSORB_MS): flagged without a break
                // for too long -> take the current block as the new background and do
                // not count it this frame. |1 keeps 0 free as "not flagged".
                if (flaggedSince[i] == 0) {
                    flaggedSince[i] = nowMs | 1;
                } else if (nowMs - flaggedSince[i] > MOTION_GHOST_ABSORB_MS) {
                    bgModel[i] = (float)blockGrid[i];
                    flaggedSince[i] = 0;
                    ghostsNow++;
                    continue;
                }
                // Masked-out blocks still track the background (so re-enabling the
                // ROI later does not fire a false positive) but never count as motion.
                if (roiLocal[i]) {
                    diffMask[i] = 1;
                    activeBlocks++;
                }
                bgModel[i] = bgModel[i] * alphaMotion +
                             (float)blockGrid[i] * (1.0f - alphaMotion);
            } else {
                flaggedSince[i] = 0;
                bgModel[i] = bgModel[i] * alpha + (float)blockGrid[i] * (1.0f - alpha);
            }
        }
        if (ghostsNow > 0) {
            ghostAbsorbedTotal += ghostsNow;
            logCapture("[%s] %d block(s) flagged >%lus absorbed into background (total %lu)\n",
                       TAG, ghostsNow, (unsigned long)(MOTION_GHOST_ABSORB_MS / 1000),
                       (unsigned long)ghostAbsorbedTotal);
        }

        // Step 9: Calculate changed percentage, over the ROI area rather than the
        // full grid — otherwise masking off part of the frame silently raises the
        // effective trigger threshold for the part that is still watched.
        float roiArea = (float)(roiActiveLocal > 0 ? roiActiveLocal : MOTION_GRID_SIZE);
        float changedPct = (float)activeBlocks * 100.0f / roiArea;

        // Step 10: Upper reject - if too many blocks changed, it is likely a lighting change
        if (changedPct > (float)appConfig.motion.max_area_pct) {
            // Lighting change - force update entire background model
            for (int i = 0; i < MOTION_GRID_SIZE; i++) {
                bgModel[i] = bgModel[i] * 0.7f + (float)blockGrid[i] * 0.3f;
            }
            motionDetected = false;
            episodeFired = false;
            consecutiveMotionFrames = 0;
            clearGhostTimers();

            uint32_t analysisTime = millis() - t1;
            portENTER_CRITICAL(&debugMux);
            debugInfo.changed_pct = changedPct;
            debugInfo.avg_brightness = avgBrightness;
            debugInfo.sensor_gain = sensorGain;
            debugInfo.adaptive_threshold = adaptiveThreshold;
            debugInfo.active_blocks = activeBlocks;
            debugInfo.clustered_blocks = 0;
            debugInfo.consecutive_frames = 0;
            debugInfo.night_mode = isNight;
            debugInfo.training = false;
            debugInfo.decode_ms = decodeTime;
            debugInfo.decode_wait_ms = decodeWaitTime;
            debugInfo.analysis_ms = analysisTime;
            portEXIT_CRITICAL(&debugMux);

            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        // Step 12: Spatial filter - reject isolated blocks
        int clusteredBlocks = activeBlocks;
        if (appConfig.motion.spatial_filter && activeBlocks > 0) {
            uint8_t filteredMask[MOTION_GRID_SIZE];
            clusteredBlocks = spatialFilter(diffMask, filteredMask, nightSuppressionActive ? 2 : 1);
            memcpy(diffMask, filteredMask, MOTION_GRID_SIZE);
        }

        float clusteredPct = (float)clusteredBlocks * 100.0f / roiArea;

        // Step 13: Area gate. Night suppression raises the required area as well as
        // the per-block threshold — raising only the threshold left noise-driven
        // single-block clusters able to trigger.
        float requiredPct = (float)appConfig.motion.min_area_pct;
        if (nightSuppressionActive) requiredPct *= MOTION_NIGHT_AREA_MULT;
        bool motionConfirmed = (clusteredPct >= requiredPct);

        // Temporal filter: 2+ consecutive frames whose motion regions overlap.
        // The overlap was already being computed here and then thrown away, which
        // let two unrelated single-frame noise bursts pass as "consecutive motion".
        if (appConfig.motion.temporal_filter) {
            if (motionConfirmed) {
                int overlapCount = 0;
                for (int i = 0; i < MOTION_GRID_SIZE; i++) {
                    if (diffMask[i] && prevDiffMask[i]) overlapCount++;
                }
                consecutiveMotionFrames++;
                motionConfirmed = (consecutiveMotionFrames >= 2) && (overlapCount > 0);
            } else {
                consecutiveMotionFrames = 0;
            }
        }

        // Step 14: Trigger motion event.
        // Event semantics: one event = one episode of motion bounded by quiet
        // periods. While motion continues, we keep motionDetected=true and
        // bump lastMotionTime but don't re-fire the event / notification /
        // cascade — that's what was causing the "10s re-spam" pattern.
        // A new event fires when:
        //   (a) we were idle (motionDetected=false), OR
        //   (b) the configured cooldown has passed since the last trigger,
        //       allowing intentional periodic re-notifications for long events.
        if (motionConfirmed) {
            unsigned long now = millis();
            int cooldownSec = appConfig.motion.cooldown_sec;
            if (cooldownSec < 0) cooldownSec = 0;
            unsigned long cooldownMs = (unsigned long)cooldownSec * 1000UL;
            // Rising edge also needs cooldown_sec since the last fired event: motionDetected
            // clears after 5 s quiet, which capped the effective cooldown at ~5 s.
            // lastMotionTime is bumped on every confirmed frame, so measuring the
            // cooldown from it (the old cooldownExpired) could never fire during
            // continuous motion. lastEventTime only moves when an event fires.
            bool cooldownOver = (motionEventCount == 0) || (now - lastEventTime >= cooldownMs);
            // "First fire of this episode", not "!motionDetected": a rising edge that
            // falls inside the cooldown does not fire, and the fire a few seconds later
            // (motionDetected already true) is still the episode's first event. It
            // gates the event-log entry and picks the log text.
            bool risingEdge = !episodeFired;
            bool fire = cooldownOver;

            motionDetected = true;
            lastMotionTime = now;

            if (fire) {
                lastEventTime = now;
                motionEventCount++;
                episodeFired = true;

                // Zone hit detection — fills comma-separated zone names if any match
                #ifdef INCLUDE_ZONES
                char zoneHits[64] = "";
                getActiveZones(diffMask, MOTION_GRID_W, MOTION_GRID_H, zoneHits, sizeof(zoneHits));
                #endif

                #ifdef INCLUDE_EVENT_LOG
                // Only the start of an episode goes to the persisted event log. The
                // cooldown re-fires of one long episode (a ghost, a tree in wind) used
                // to be ~all of the 1300+ motion entries in 2.5 days, and since the log
                // is a 100-entry ring they pushed boot, watchdog and low-memory events
                // out of it within hours. Re-fires still count (motion_event_count),
                // cascade to person detection and notify; they are just not "events".
                if (risingEdge) {
                    char evDetail[EVENT_DETAIL_LEN];
                    #ifdef INCLUDE_ZONES
                    if (zoneHits[0])
                        snprintf(evDetail, sizeof(evDetail), "pct=%.1f zones=%s", clusteredPct, zoneHits);
                    else
                    #endif
                        snprintf(evDetail, sizeof(evDetail), "pct=%.1f", clusteredPct);
                    logEvent(EVT_MOTION, evDetail);
                }
                #endif

                logCapture("[%s] Motion %s! (%.1f%% clustered, gain=%d, thresh=%.1f, event #%lu%s%s)\n",
                              TAG,
                              risingEdge ? "detected" : "ongoing (cooldown re-fire)",
                              clusteredPct, sensorGain, adaptiveThreshold, motionEventCount
                              #ifdef INCLUDE_ZONES
                              , zoneHits[0] ? " zones=" : "", zoneHits[0] ? zoneHits : ""
                              #else
                              , "", ""
                              #endif
                              );

                // Signal person detection task via cascade semaphore
                if (cascadeSemaphore) {
                    xSemaphoreGive(cascadeSemaphore);
                }

                #ifdef INCLUDE_SD_CARD
                // sdStoreWriteJpeg handles rotation and the failure breaker; the old
                // inline SD.open() silently did nothing once the card was full.
                if (appConfig.motion.save_to_sd && sdStoreAvailable()) {
                    // Grab a fresh frame for saving (full resolution), copy it out
                    // and release the slot before touching the card.
                    size_t saveLen = copyLatestJpeg();
                    if (saveLen > 0) {
                        sdStoreWriteJpeg("/captures", "motion_", jpegCopy, saveLen);
                    }
                }
                #endif

                #ifdef INCLUDE_TELEGRAM
                if (appConfig.telegram.enabled && appConfig.telegram.notify_on_motion && isWithinActiveHours()) {
                    #if defined(INCLUDE_PERSON_DETECT) && !defined(LITE_MODE)
                    if (appConfig.person_detect.enabled) {
                        // Person detection is about to look at this event — arm the
                        // fallback instead of notifying now (see MOTION_AI_FALLBACK_MS).
                        fallbackArmedAt = now;
                    } else {
                        sendMotionNotification();
                    }
                    #else
                    sendMotionNotification();
                    #endif
                }
                #endif
            }
        } else {
            // Clear motion flag after timeout
            if (motionDetected && (millis() - lastMotionTime > 5000)) {
                motionDetected = false;
                episodeFired = false;   // the next confirmed motion is a new episode
            }
        }

        uint32_t analysisTime = millis() - t1;

        // Update debug info (thread-safe)
        portENTER_CRITICAL(&debugMux);
        debugInfo.changed_pct = changedPct;
        debugInfo.avg_brightness = avgBrightness;
        debugInfo.sensor_gain = sensorGain;
        debugInfo.adaptive_threshold = adaptiveThreshold;
        debugInfo.active_blocks = activeBlocks;
        debugInfo.clustered_blocks = clusteredBlocks;
        debugInfo.consecutive_frames = consecutiveMotionFrames;
        debugInfo.night_mode = isNight;
        debugInfo.training = false;
        debugInfo.decode_ms = decodeTime;
        debugInfo.decode_wait_ms = decodeWaitTime;
        debugInfo.analysis_ms = analysisTime;
        debugInfo.ghost_absorbed = ghostAbsorbedTotal;
        portEXIT_CRITICAL(&debugMux);

        // 200 ms pause between passes: 5 Hz when decode is fast, but each pass also
        // costs a full decode, so the rate depends on resolution and decoder (with
        // jpg2rgb565 at QXGA, ~0.65 s on core 1, only ~1.2 Hz). Anything
        // time-dependent must use real time, not frame counts.
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

bool isMotionDetected() { return motionDetected; }
unsigned long getLastMotionTime() { return lastMotionTime; }
uint32_t getMotionEventCount() { return motionEventCount; }

MotionDebugInfo getMotionDebugInfo() {
    MotionDebugInfo info;
    portENTER_CRITICAL(&debugMux);
    info = debugInfo;
    portEXIT_CRITICAL(&debugMux);
    #if MOTION_DC_DECODE
    info.dc_decoder = (dcWork != NULL);
    info.decode_fallbacks = dcFallbacks;   // 32-bit, written only by the motion task
    info.fallback = dcStats;               // single writer, torn read tolerated (diagnostic)
    #else
    info.dc_decoder = false;
    info.decode_fallbacks = 0;
    memset(&info.fallback, 0, sizeof(info.fallback));
    #endif
    return info;
}

#endif // INCLUDE_MOTION_DETECT
