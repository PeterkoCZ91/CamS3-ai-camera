#include "person_detection.h"
#include "ws_log.h"

#ifdef INCLUDE_PERSON_DETECT

#include "config.h"
#include "camera_manager.h"
#include "cz_text.h"
#include "image_utils.h"
#include "jpeg_dc_luma.h"
#include "person_preprocess.h"
#include "tracker.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <esp_task_wdt.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "esp_heap_caps.h"
#include <string.h>

// Override Edge Impulse's heap allocator. The default ei_malloc uses
// MALLOC_CAP_DEFAULT which resolves to internal DRAM — the tensor arena
// (~140 kB for this FOMO model) eats internal heap that async web server,
// TLS handshake and camera buffers all compete for. Steering it to PSRAM
// frees that much DRAM for the rest of the system. Fall back to internal
// if PSRAM allocation fails (keeps small allocations working at boot).
extern "C" void* ei_malloc(size_t size) {
    void* p = heap_caps_aligned_alloc(16, size, MALLOC_CAP_SPIRAM);
    if (!p) p = heap_caps_aligned_alloc(16, size, MALLOC_CAP_DEFAULT);
    return p;
}
extern "C" void* ei_calloc(size_t nitems, size_t size) {
    size_t total = nitems * size;
    void* p = heap_caps_aligned_alloc(16, total, MALLOC_CAP_SPIRAM);
    if (!p) {
        p = heap_caps_calloc(nitems, size, MALLOC_CAP_DEFAULT);
    } else {
        memset(p, 0, total);
    }
    return p;
}
extern "C" void ei_free(void* ptr) { heap_caps_free(ptr); }

// Edge Impulse FOMO integration.
// Direct include — PlatformIO LDF needs to see the header reference to pull the
// library onto the link line. When lib/ei-person-fomo is a real EI Arduino export,
// EI_CLASSIFIER_* macros are defined and EI_FOMO_AVAILABLE is set below.
//
// The model is deliberately NOT in this repository (24 MB of generated code — see
// docs/fomo_setup.md), so a fresh clone hits the #error below rather than a bare
// "file not found". Failing loudly is intentional: a silently model-less build would
// flash a camera that never detects anyone.
#if defined(__has_include)
#  if !__has_include(<Person_detection_FOMO_inferencing.h>)
#    error "Edge Impulse FOMO model not found in lib/ei-person-fomo/. Export your model as an Arduino library (see docs/fomo_setup.md), or comment out -DINCLUDE_PERSON_DETECT in platformio.ini to build without person detection."
#  endif
#endif
#include <Person_detection_FOMO_inferencing.h>
#if defined(EI_CLASSIFIER_INPUT_WIDTH) && defined(EI_CLASSIFIER_INPUT_HEIGHT)
  #define EI_FOMO_AVAILABLE 1
#endif

// 1 = decode frames with the DC-only luma decoder (src/jpeg_dc_luma.cpp), as motion
// detection does, and use jpg2rgb565 only for frames it cannot handle; 0 = always
// jpg2rgb565, the 2.4.0 behaviour. The model input is 64x64 taken from a 1/8-scale
// frame, so the 1/8 block means the DC decoder produces are all it ever needed.
#ifndef PERSON_DC_DECODE
#define PERSON_DC_DECODE 1
#endif

// How the frame is mapped onto the model input (PD_RESIZE_SQUASH = 0 or
// PD_RESIZE_CROP = 1, see person_preprocess.h). Defaults to the resize mode the
// linked model was trained with (EI_CLASSIFIER_RESIZE_MODE in model_metadata.h):
// Edge Impulse applies it to every training and test image, so feeding the model
// anything else changes the proportions of everything it sees. Before this switch
// the firmware always squashed the 4:3 frame into the square input, while the
// current model is FIT_SHORTEST (centre crop). Override with -DPD_RESIZE_MODE=0/1.
#ifndef PD_RESIZE_MODE
#  if defined(EI_FOMO_AVAILABLE) && defined(EI_CLASSIFIER_RESIZE_MODE) && \
      defined(EI_CLASSIFIER_RESIZE_FIT_SHORTEST) && \
      EI_CLASSIFIER_RESIZE_MODE == EI_CLASSIFIER_RESIZE_FIT_SHORTEST
#    define PD_RESIZE_MODE PD_RESIZE_CROP
#  elif defined(EI_FOMO_AVAILABLE) && defined(EI_CLASSIFIER_RESIZE_MODE) && \
        defined(EI_CLASSIFIER_RESIZE_FIT_LONGEST) && \
        EI_CLASSIFIER_RESIZE_MODE == EI_CLASSIFIER_RESIZE_FIT_LONGEST
     // Letterboxing would put black bars into the input, which pdStretchContrast's
     // histogram would then treat as scene content. Not implemented rather than
     // silently squashed: set -DPD_RESIZE_MODE explicitly if you accept a mismatch.
#    error "Model uses EI_CLASSIFIER_RESIZE_FIT_LONGEST (letterbox), which person_detection.cpp does not implement; define PD_RESIZE_MODE to override."
#  else
#    define PD_RESIZE_MODE PD_RESIZE_SQUASH
#  endif
#endif
#if PD_RESIZE_MODE != PD_RESIZE_SQUASH && PD_RESIZE_MODE != PD_RESIZE_CROP
#  error "PD_RESIZE_MODE must be PD_RESIZE_SQUASH (0) or PD_RESIZE_CROP (1)"
#endif

#ifdef INCLUDE_SD_CARD
#include <SD.h>
#endif

#ifdef INCLUDE_TELEGRAM
#include "telegram.h"
#endif

#ifdef INCLUDE_MOTION_DETECT
#include "motion_detect.h"
#endif

#ifdef INCLUDE_MQTT
#include "mqtt_handler.h"
#endif

#ifdef INCLUDE_EVENT_LOG
#include "event_log.h"
#endif

static const char* TAG = "PersonDet";

// Semaphore from motion detection cascade
static SemaphoreHandle_t motionSem = NULL;

// Buffers (PSRAM). Sized for the sensor's largest frame at 1/8 scale (QSXGA ->
// 320x240) so no frame_size can overflow them. The previous 256x160 sizing was
// derived from a hand-maintained frame_size table that never learned about
// QXGA/QSXGA, and selecting those wrote ~72 kB past the end of the buffer.
#define PD_DECODE_BUF_SZ  IMG_DECODE_MAX_SZ
#define PD_GRAY_BUF_SZ    (IMG_DECODE_MAX_W * IMG_DECODE_MAX_H)

// Inference input size. When an EI model is linked in, we honour the
// dimensions it was trained on; otherwise fall back to PD_INPUT_SIZE from config.
#ifdef EI_FOMO_AVAILABLE
  #define PD_MODEL_W  EI_CLASSIFIER_INPUT_WIDTH
  #define PD_MODEL_H  EI_CLASSIFIER_INPUT_HEIGHT
#else
  #define PD_MODEL_W  PD_INPUT_SIZE
  #define PD_MODEL_H  PD_INPUT_SIZE
#endif

static uint8_t* decodeBuffer = NULL;   // RGB565 from jpg2rgb565 (fallback path only)
static uint8_t* grayBuffer = NULL;     // 1/8-scale grey frame (DC decoder writes here directly)
static uint8_t* fomoInput = NULL;      // PD_MODEL_W x PD_MODEL_H grayscale for FOMO

// State
static volatile bool personDetected = false;
static volatile unsigned long lastPersonTime = 0;
static volatile uint32_t personEventCount = 0;
static PersonDetectResult lastResult = {};
static portMUX_TYPE pdMux = portMUX_INITIALIZER_UNLOCKED;

// Temporal filter
static int consecutiveDetections = 0;
static unsigned long lastUncertainPublishTime = 0;
// After a motion cascade signal keep inferring for this long, so the tracker gets
// enough consecutive frames to reach confirm_hits. The semaphore is binary and
// motion fires it once per event, which used to give exactly one frame per event.
#define PD_BURST_MS  8000
static unsigned long burstUntil = 0;
static bool burstArmed = false;
// True once trackerUpdate() has run since the last trackerReset().
static bool trackerDirty = false;

// PSRAM copy of a JPEG (IMG_JPEG_COPY_MAX, allocated once in personDetectInit and
// held). Two uses, both so a ring slot is never held across slow work:
//  - every analysed frame is copied here and its slot released BEFORE the decode
//    (the motion task does the same). Holding the slot through a decode - and,
//    with jpg2rgb565, through the wait for the shared decode lock - pinned one of
//    the 3 ring slots and pushed the capture task towards ring-full drops.
//  - the Telegram photo (telegramSendPhoto may do slow SD I/O). That overwrites the
//    analysed frame, which is fine: the decode is finished by then.
// NULL when the allocation failed: decode straight from the slot and release it
// afterwards (the 2.4.0 behaviour).
static uint8_t* jpegCopy = NULL;

#if PERSON_DC_DECODE
// Workspace of the DC-only decoder (Huffman tables, ~26 kB, PSRAM). Owned by this
// task alone - motion has its own - which is what makes the decoder safe without
// cameraDecodeLock(): jpeg_dc_luma keeps no globals, all its state is here.
// NULL when the allocation failed: every frame then goes through jpg2rgb565.
static JpegDcWork* dcWork = NULL;
static uint32_t dcLastFallbackLog = 0;  // millis(), rate-limits the fallback log line
#endif
static uint32_t dcFallbacks = 0;  // frames the DC decoder could not handle (32-bit: read without a lock)
static JpegDcFallbackStats dcStats;  // why (last + per-reason counters); person task is the only writer

// Drop tracker + temporal state, e.g. when the detector goes idle or is disabled:
// stale tentative tracks must not combine with detections from a later event.
static void resetTrackingState() {
    if (trackerDirty) trackerReset();
    trackerDirty = false;
    consecutiveDetections = 0;
}
// Timestamp of the last notification we actually sent (photo or text).
static volatile unsigned long lastPersonNotifyTime = 0;

PersonDecision classifyDecision(float confidence) {
    // Both thresholds come from config now; the upper one used to be the
    // compile-time PD_CONFIDENT_THRESHOLD_DEFAULT and could not be tuned.
    float confidentAt = appConfig.person_detect.confident_threshold;
    float uncertainAt = appConfig.person_detect.confidence_threshold;
    if (confidentAt < uncertainAt) confidentAt = uncertainAt;  // never invert the bands
    if (confidence >= confidentAt) return PersonDecision::CONFIDENT;
    if (confidence >= uncertainAt) return PersonDecision::UNCERTAIN;
    return PersonDecision::NONE;
}

const char* personDecisionToString(PersonDecision decision) {
    switch (decision) {
        case PersonDecision::CONFIDENT: return "CONFIDENT";
        case PersonDecision::UNCERTAIN: return "UNCERTAIN";
        case PersonDecision::NONE:
        default: return "NONE";
    }
}

// --- Image processing helpers ---
// pdInputRect / pdBilinearResize / pdStretchContrast live in person_preprocess.h
// so tools/jpeg_dc_test can exercise them on the host.

bool personDetectInit() {
    decodeBuffer = (uint8_t*)ps_malloc(PD_DECODE_BUF_SZ);
    grayBuffer   = (uint8_t*)ps_malloc(PD_GRAY_BUF_SZ);
    fomoInput    = (uint8_t*)ps_malloc(PD_MODEL_W * PD_MODEL_H);

    if (!decodeBuffer || !grayBuffer || !fomoInput) {
        logCapture("[%s] Failed to allocate PSRAM buffers!\n", TAG);
        if (decodeBuffer) { free(decodeBuffer); decodeBuffer = NULL; }
        if (grayBuffer)   { free(grayBuffer);   grayBuffer   = NULL; }
        if (fomoInput)    { free(fomoInput);    fomoInput    = NULL; }
        return false;
    }

    trackerInit();

    // Optional buffers: without them the task still works, only slower or holding
    // the ring slot longer, so a failure is logged and not fatal.
    if (!jpegCopy) jpegCopy = (uint8_t*)ps_malloc(IMG_JPEG_COPY_MAX);
    if (!jpegCopy) {
        logCapture("[%s] No PSRAM for the %u kB JPEG copy buffer - decoding from the ring slot\n",
                   TAG, (unsigned)(IMG_JPEG_COPY_MAX / 1024));
    }
    #if PERSON_DC_DECODE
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
    logCapture("[%s] Model input: %s\n", TAG,
               PD_RESIZE_MODE == PD_RESIZE_CROP ? "centre crop to the model aspect ratio (fit shortest)"
                                                : "whole frame squashed");

#ifdef EI_FOMO_AVAILABLE
    logCapture("[%s] Person detection initialized — EI FOMO model %dx%d, %d class(es)\n",
                  TAG, PD_MODEL_W, PD_MODEL_H, EI_CLASSIFIER_LABEL_COUNT);
#else
    logCapture("[%s] Person detection initialized — NO MODEL (placeholder, see lib/ei-person-fomo)\n",
                  TAG);
#endif
    return true;
}

void personDetectSetSemaphore(SemaphoreHandle_t sem) {
    motionSem = sem;
}

void personDetectTask(void* param) {
    logCapture("[%s] Person detection task started\n", TAG);
    esp_task_wdt_add(NULL);

    while (true) {
        esp_task_wdt_reset();
        if (!appConfig.person_detect.enabled || !decodeBuffer || !grayBuffer || !fomoInput) {
            personDetected = false;
            burstArmed = false;
            resetTrackingState();
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        // Keep inferring while motion is ongoing or the post-signal burst window
        // is open; only block on the semaphore when idle.
        bool active = burstArmed && (long)(burstUntil - millis()) > 0;
        #ifdef INCLUDE_MOTION_DETECT
        if (isMotionDetected()) active = true;
        #endif
        if (motionSem && xSemaphoreTake(motionSem, 0) == pdTRUE) {
            // A fresh motion event (also drains a signal given during a burst so
            // it cannot start a phantom burst later).
            burstUntil = millis() + PD_BURST_MS;
            burstArmed = true;
            active = true;
        }
        if (!active) {
            burstArmed = false;
            resetTrackingState();
            if (motionSem) {
                if (xSemaphoreTake(motionSem, pdMS_TO_TICKS(2000)) != pdTRUE) {
                    // Timeout — no motion, clear state
                    if (personDetected && (millis() - lastPersonTime > 5000)) {
                        personDetected = false;
                    }
                    continue;
                }
                burstUntil = millis() + PD_BURST_MS;
                burstArmed = true;
            } else {
                // No semaphore wired: nothing to wait on, poll again shortly.
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
        }

        // Cooldown check
        if (lastPersonTime > 0) {
            int cooldownSec = appConfig.person_detect.cooldown_sec;
            if (cooldownSec < 0) cooldownSec = 0;
            unsigned long cooldownMs = (unsigned long)cooldownSec * 1000UL;
            if (millis() - lastPersonTime < cooldownMs) {
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
        }

        // Get latest frame, with the dimensions it was captured at
        const uint8_t* buf = NULL;
        size_t len = 0;
        uint16_t srcW = 0, srcH = 0;
        int rh = ringBufferGetLatest(&buf, &len, &srcW, &srcH);
        if (rh < 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        // Bound-check before decoding — jpg2rgb565 writes as much as the frame needs.
        // The DC decoder is bounded by itself, but its 1-byte output must fit the
        // grey buffer, which is half the size of the RGB565 one: same check.
        int decW = 0, decH = 0;
        if (!imgDecodeFits(srcW, srcH, PD_DECODE_BUF_SZ, decW, decH) ||
            (size_t)decW * (size_t)decH > PD_GRAY_BUF_SZ) {
            ringBufferRelease(rh);
            logCapture("[%s] Frame %ux%u would decode to %dx%d, over buffer — skipping\n",
                          TAG, srcW, srcH, decW, decH);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        uint32_t t0 = millis();

        // Copy the JPEG out and give the slot back before decoding (see jpegCopy).
        // decW/decH were derived from the dimensions the ring reported for THIS
        // frame, so they stay valid for the copy. The ring never holds a frame
        // larger than IMG_JPEG_COPY_MAX (it is the slot size); the length check is
        // only a guard.
        const uint8_t* src = buf;
        bool slotHeld = true;
        if (jpegCopy && len > 0 && len <= IMG_JPEG_COPY_MAX) {
            memcpy(jpegCopy, buf, len);
            ringBufferRelease(rh);
            slotHeld = false;
            src = jpegCopy;
            buf = NULL;   // the slot may be overwritten from here on
        }

        // Step 1: JPEG -> 1/8-scale grey frame in grayBuffer (decW x decH).
        // decodeMs is the whole decode step: a failed DC attempt, the wait for the
        // decode lock and the jpg2rgb565 fallback all count (the lock wait is 0
        // whenever the DC decoder handles the frame, which is every frame from this
        // camera's encoder).
        uint32_t tDecode = millis();
        bool decoded = false;
        bool tryTjpgd = true;

        #if PERSON_DC_DECODE
        // No cameraDecodeLock(): the decoder's state lives in dcWork, which only
        // this task touches. It writes luma straight into grayBuffer, so the RGB565
        // buffer and the grey conversion are skipped too.
        if (dcWork) {
            int dw = 0, dh = 0;
            JpegDcResult r = jpegDcLumaDecode(src, len, grayBuffer, PD_GRAY_BUF_SZ,
                                              &dw, &dh, dcWork);
            if (r == JDC_OK && dw == decW && dh == decH) {
                decoded = true;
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
            // tjpgd is not reentrant — serialize with the other decoding tasks.
            if (cameraDecodeLock()) {
                decoded = jpg2rgb565(src, len, decodeBuffer, JPG_SCALE_8X);
                cameraDecodeUnlock();
            }
            // RGB565 -> grey (decW/decH validated above).
            if (decoded) imgRgb565ToGrayscale(decodeBuffer, grayBuffer, decW, decH);
        }
        if (slotHeld) ringBufferRelease(rh);
        uint32_t decodeMs = millis() - tDecode;

        if (!decoded) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        // Step 2: the part of the frame the model sees (centre crop or whole frame,
        // PD_RESIZE_MODE), bilinear-resized to the model input size.
        uint32_t tPre = millis();
        PdRect roi = pdInputRect(decW, decH, PD_MODEL_W, PD_MODEL_H, PD_RESIZE_MODE);
        pdBilinearResize(grayBuffer, decW, roi, fomoInput, PD_MODEL_W, PD_MODEL_H);

        // Step 3: normalize contrast so low-light frames reach the model with a
        // usable dynamic range (see pdStretchContrast).
        pdStretchContrast(fomoInput, PD_MODEL_W * PD_MODEL_H);
        uint32_t preprocessMs = millis() - tPre;

        // Step 4: FOMO inference (only when the EI model is linked in)
        Detection dets[TRACKER_MAX_DETECTIONS];
        int numDets = 0;
        float topScore = 0.0f;
        uint32_t dspMs = 0;     // EI DSP block (0 without a model)
        uint32_t inferMs = 0;   // EI network only (0 without a model)

#ifdef EI_FOMO_AVAILABLE
        // EI callback pulls grayscale from our fomoInput buffer. The Edge Impulse
        // image DSP block expects every pixel as a float holding packed 0xRRGGBB
        // (extract_image_features_quantized does `(uint32_t)value >> 16 & 0xff`
        // etc.), also for a grayscale model — it converts to gray itself. This used
        // to pass value/255.0f, which truncates to 0 or 1: the model saw an all-black
        // frame and could never detect anyone.
        signal_t signal;
        signal.total_length = PD_MODEL_W * PD_MODEL_H;
        signal.get_data = [](size_t offset, size_t length, float* out) -> int {
            for (size_t i = 0; i < length; i++) {
                uint32_t g = fomoInput[offset + i];
                out[i] = (float)((g << 16) | (g << 8) | g);
            }
            return 0;
        };

        ei_impulse_result_t result = {};
        EI_IMPULSE_ERROR err = run_classifier(&signal, &result, false);
        // EI's own timers: dsp_us = its image DSP block (packed RGB -> features),
        // classification_us = the network alone, which is what an ESP-NN/arena
        // investigation needs; millis() around run_classifier would mix the two.
        dspMs = (uint32_t)(result.timing.dsp_us / 1000);
        inferMs = (uint32_t)(result.timing.classification_us / 1000);
        if (err != EI_IMPULSE_OK) {
            logCapture("[%s] FOMO inference error: %d\n", TAG, err);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        for (size_t i = 0; i < result.bounding_boxes_count && numDets < TRACKER_MAX_DETECTIONS; i++) {
            ei_impulse_result_bounding_box_t& bb = result.bounding_boxes[i];
            if (bb.value < appConfig.person_detect.confidence_threshold) continue;
            // topScore only from boxes that pass the threshold, so a sub-threshold
            // box cannot inflate the score of a confirmed track.
            if (bb.value > topScore) topScore = bb.value;
            dets[numDets].x = bb.x + bb.width / 2;
            dets[numDets].y = bb.y + bb.height / 2;
            dets[numDets].w = bb.width;
            dets[numDets].h = bb.height;
            dets[numDets].score = bb.value;
            dets[numDets].label = 0;
            numDets++;
        }
#endif  // EI_FOMO_AVAILABLE
        // Without the EI model, numDets stays 0 — tracker sees no detections,
        // the task still runs (buffers, motion cascade, cooldown) so it can
        // be smoke-tested end-to-end without the real inference backend.

        // Total per-frame time, copy + decode + preprocess + inference: what
        // inference_ms / person_inference_ms has always reported (since 2.x it
        // started just before the decode). The parts are reported separately.
        uint32_t inferenceMs = millis() - t0;

        // Step 5: Update tracker
        int confirmedCount = trackerUpdate(dets, numDets);
        trackerDirty = true;

        // Step 6: Temporal filter
        bool confirmed = false;
        if (confirmedCount > 0) {
            consecutiveDetections++;
            int temporalFrames = appConfig.person_detect.temporal_frames;
            if (temporalFrames < 1) temporalFrames = 1;
            if (consecutiveDetections >= temporalFrames) {
                confirmed = true;
            }
        } else {
            consecutiveDetections = 0;
        }

        // Step 7: Classify confirmed tracker output into NONE / UNCERTAIN / CONFIDENT.
        PersonDecision decision = confirmed ? classifyDecision(topScore) : PersonDecision::NONE;
        if (decision == PersonDecision::CONFIDENT) {
            personDetected = true;
            lastPersonTime = millis();
            personEventCount++;

            logCapture("[%s] Person CONFIDENT! (%d tracked, score=%.2f, %dms, event #%lu)\n",
                          TAG, confirmedCount, topScore, inferenceMs, personEventCount);

            // EVT_PERSON existed in the enum but was never emitted, so /api/events
            // only ever showed motion.
            #ifdef INCLUDE_EVENT_LOG
            {
                char detail[EVENT_DETAIL_LEN];
                snprintf(detail, sizeof(detail), "n=%d score=%.2f %lums",
                         confirmedCount, topScore, (unsigned long)inferenceMs);
                logEvent(EVT_PERSON, detail);
            }
            #endif

            // Notify for newly confirmed tracks (prevents duplicate notifications)
            #ifdef INCLUDE_TELEGRAM
            if (appConfig.telegram.enabled && appConfig.telegram.notify_on_person && isWithinActiveHours()) {
                const Track* newTracks[4];
                int newCount = trackerGetNewlyConfirmed(newTracks, 4);

                if (newCount > 0) {
                    // Czech agrees the verb and the noun with the count — see cz_text.h.
                    char caption[96];
                    snprintf(caption, sizeof(caption), "%s %d %s (%.0f %%)",
                             czPlural(confirmedCount, "Detekována", "Detekovány", "Detekováno"),
                             confirmedCount,
                             czPlural(confirmedCount, "osoba", "osoby", "osob"),
                             topScore * 100.0f);

                    // Only count the notification as delivered when Telegram actually
                    // accepted it (its cooldown can drop a send); otherwise the track
                    // stays un-notified and is retried instead of being lost.
                    bool sent = false;
                    if (appConfig.telegram.photo_on_person) {
                        size_t tgLen = 0;
                        if (!jpegCopy) jpegCopy = (uint8_t*)ps_malloc(IMG_JPEG_COPY_MAX);
                        if (jpegCopy) {
                            const uint8_t* tgBuf = NULL;
                            size_t l = 0;
                            int th = ringBufferGetLatest(&tgBuf, &l);
                            if (th >= 0) {
                                if (l > 0 && l <= IMG_JPEG_COPY_MAX) {
                                    memcpy(jpegCopy, tgBuf, l);
                                    tgLen = l;
                                }
                                ringBufferRelease(th);
                            }
                        }
                        if (tgLen > 0) {
                            sent = telegramSendPhoto(jpegCopy, tgLen, caption);
                        }
                    } else {
                        sent = telegramSendText(caption);
                    }

                    if (sent) {
                        // Tell motion detection a person notification went out, so
                        // its fallback does not follow up with a duplicate photo.
                        lastPersonNotifyTime = millis();

                        for (int i = 0; i < newCount; i++) {
                            trackerMarkNotified(newTracks[i]->id);
                        }
                    }
                }
            }
            #endif
        } else if (decision == PersonDecision::UNCERTAIN) {
            personDetected = false;
            unsigned long now = millis();
            unsigned long cooldownMs = appConfig.person_detect.cooldown_sec * 1000UL;
            if (lastUncertainPublishTime == 0 || now - lastUncertainPublishTime >= cooldownMs) {
                lastUncertainPublishTime = now;
                logCapture("[%s] Person UNCERTAIN (tracks=%d, score=%.2f, %dms)\n",
                              TAG, confirmedCount, topScore, inferenceMs);
                #ifdef INCLUDE_MQTT
                mqttPublishPersonUncertain(topScore, confirmedCount);
                #endif
            }
        } else {
            if (personDetected && (millis() - lastPersonTime > 5000)) {
                personDetected = false;
            }
        }

        // Update result
        int totalTracks = 0;
        trackerGetTracks(&totalTracks);

        PersonDetectResult res = {};
        res.detected = personDetected;
        res.person_count = confirmedCount;
        res.raw_detections = numDets;
        res.top_score = topScore;
        res.inference_ms = inferenceMs;
        res.decode_ms = decodeMs;
        res.preprocess_ms = preprocessMs;
        res.dsp_ms = dspMs;
        res.infer_ms = inferMs;
        res.track_count = totalTracks;
        res.decision = decision;

        portENTER_CRITICAL(&pdMux);
        lastResult = res;
        portEXIT_CRITICAL(&pdMux);

        // ~3-4 fps for person detection
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

unsigned long getLastPersonNotifyTime() { return lastPersonNotifyTime; }
bool isPersonDetected() { return personDetected; }
unsigned long getLastPersonTime() { return lastPersonTime; }
uint32_t getPersonEventCount() { return personEventCount; }

PersonDetectResult getPersonDetectResult() {
    PersonDetectResult r;
    portENTER_CRITICAL(&pdMux);
    r = lastResult;
    portEXIT_CRITICAL(&pdMux);
    #if PERSON_DC_DECODE
    r.dc_decoder = (dcWork != NULL);
    #else
    r.dc_decoder = false;
    #endif
    r.decode_fallbacks = dcFallbacks;   // 32-bit, written only by the person task
    r.fallback = dcStats;               // single writer, torn read tolerated (diagnostic)
    return r;
}

#endif // INCLUDE_PERSON_DETECT
