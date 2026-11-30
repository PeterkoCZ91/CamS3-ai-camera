#ifndef PERSON_DETECTION_H
#define PERSON_DETECTION_H

#include <Arduino.h>
#include <freertos/semphr.h>
#include "jpeg_dc_luma.h"

enum class PersonDecision : uint8_t { NONE = 0, UNCERTAIN = 1, CONFIDENT = 2 };

struct PersonDetectResult {
    bool detected;
    int person_count;         // Number of confirmed tracked persons
    int raw_detections;       // Raw FOMO detections before tracking
    float top_score;          // Highest confidence
    uint32_t inference_ms;    // Last frame, total: JPEG copy + decode + preprocess + inference
    uint32_t decode_ms;       // Last frame: decode step (DC decoder, or jpg2rgb565 incl. lock wait)
    uint32_t preprocess_ms;   // Last frame: crop/resize to the model input + contrast stretch
    uint32_t dsp_ms;          // Last frame: EI DSP block (result.timing.dsp_us; 0 without a model)
    uint32_t infer_ms;        // Last frame: EI neural network only (result.timing.classification_us)
    bool dc_decoder;          // DC-only luma decoder active (else jpg2rgb565 only)
    uint32_t decode_fallbacks;  // Frames the DC decoder could not handle (since boot)
    JpegDcFallbackStats fallback;  // Why: per-reason counters and details of the last one
    int track_count;          // Active tracks (all states)
    PersonDecision decision;  // Last three-state classification
};

// Initialize person detection (allocate buffers, load model). Returns false on allocation failure.
bool personDetectInit();

// FreeRTOS task entry point — waits on motion semaphore
void personDetectTask(void* param);

// Set the motion semaphore (called from main.cpp after creating it)
void personDetectSetSemaphore(SemaphoreHandle_t sem);

PersonDecision classifyDecision(float confidence);
const char* personDecisionToString(PersonDecision decision);

// millis() of the last notification person detection actually sent out (0 = never).
// Motion detection uses this to decide whether its own fallback notification is
// still needed — see MOTION_AI_FALLBACK_MS in motion_detect.h.
unsigned long getLastPersonNotifyTime();

// Query state
bool isPersonDetected();
unsigned long getLastPersonTime();
uint32_t getPersonEventCount();
PersonDetectResult getPersonDetectResult();

#endif // PERSON_DETECTION_H
