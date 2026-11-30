#ifndef MOTION_DETECT_H
#define MOTION_DETECT_H

#include <Arduino.h>
#include <freertos/semphr.h>
#include "jpeg_dc_luma.h"

// Motion analysis size (grid): 80x60 grayscale -> 20x15 block grid (4x4 averaging).
// The JPEG decoder writes at (sensor_W/8 x sensor_H/8); at UXGA that's 200x150
// RGB565 = 60 KB, so the decode buffer is sized for the largest frame the sensor
// can produce (see IMG_DECODE_MAX_* in image_utils.h), not for the analysis size.
// We subsample from the frame's actual decoded dimensions to MOTION_DECODE_W x H.
#define MOTION_DECODE_W     80
#define MOTION_DECODE_H     60
#define MOTION_GRID_W       20
#define MOTION_GRID_H       15
#define MOTION_GRID_SIZE    (MOTION_GRID_W * MOTION_GRID_H)
#define MOTION_REL_THRESHOLD        0.12f
// Background learning rate for blocks currently flagged as motion, per frame AT
// MOTION_EMA_DESIGN_PERIOD_MS. Time constant = period / (1 - alpha) = ~100 s.
// It is rescaled to the real time between analysed frames (alpha^(dt/period)):
// as a per-frame constant it silently depended on the decode speed, and at QXGA,
// where one analysis pass takes ~1.4 s (0.7 Hz instead of 5 Hz), the time constant
// stretched to ~12 minutes, so a moved object or a parked car kept re-firing
// "motion ongoing" every cooldown for that long.
#define MOTION_EMA_ALPHA_MOTION     0.998f
#define MOTION_EMA_DESIGN_PERIOD_MS 200      // the 5 Hz loop the alphas were tuned at
// Ghost absorption: a block flagged as motion without a break for longer than this
// is folded into the background in one step. Real motion (a person walking through)
// moves across blocks within seconds; a block that stays "changed" for a full
// minute is a ghost (an object moved or left, a lit window, a parked car) and only
// produces "motion ongoing (cooldown re-fire)" events. 60 s is long enough that
// someone loitering in view is still reported (the first event fires within a
// second or two, and re-fires continue for a minute), short enough to stop a ghost
// from spamming every cooldown for the ~100 s+ the EMA alone needs.
#define MOTION_GHOST_ABSORB_MS      60000UL
// Clamp for the measured frame interval used in the EMA rescale: a pause (motion
// disabled, camera reinit, slow decode under lock contention) must not be read as
// "minutes passed" and let one frame overwrite the background.
#define MOTION_EMA_MAX_DT_MS        3000
#define MOTION_NIGHT_THRESHOLD_MULT 2.5f
// At night the per-block threshold alone is not enough: sensor noise still trips
// individual blocks, so require a proportionally larger changed area as well.
#define MOTION_NIGHT_AREA_MULT      2.5f

// How long motion waits for the person detector to reach a verdict before sending
// its own notification. With person detection enabled, an immediate motion photo is
// mostly noise (a car, a branch) and a duplicate whenever a person IS found. But if
// the detector returns UNCERTAIN — which is the common case in poor light — nothing
// was sent at all and the event was lost. So: defer, then send only if person
// detection stayed quiet.
#define MOTION_AI_FALLBACK_MS       5000
#define MOTION_BRIGHTNESS_JUMP      80

struct MotionDebugInfo {
    float changed_pct;           // Percentage of changed blocks
    float avg_brightness;        // Average frame brightness (0-255)
    int sensor_gain;             // Current sensor AGC gain
    float adaptive_threshold;    // Current adaptive threshold
    int active_blocks;           // Blocks exceeding threshold
    int clustered_blocks;        // Blocks after spatial filtering
    int consecutive_frames;      // Consecutive motion frames
    bool night_mode;             // Night suppression active
    bool training;               // Background model still training
    uint32_t decode_ms;          // JPEG decode step time (DC decoder and/or jpg2rgb565, without lock wait)
    uint32_t decode_wait_ms;     // Time spent waiting for the shared decode lock
    uint32_t analysis_ms;        // Motion analysis time
    uint32_t ghost_absorbed;     // Blocks forced into the background (since boot)
    bool dc_decoder;             // DC-only luma decoder active (else jpg2rgb565 only)
    uint32_t decode_fallbacks;   // Frames the DC decoder could not handle (since boot)
    JpegDcFallbackStats fallback;  // Why: per-reason counters and details of the last one
};

bool motionDetectInit();  // false = buffers not allocated, do NOT start the task
void motionDetectSetSemaphore(SemaphoreHandle_t sem);

// Region of interest: one character per grid block, row-major, MOTION_GRID_SIZE
// characters long. '0' masks the block out, anything else keeps it. Blocks outside
// the ROI never contribute to motion, and the trigger percentage is computed over
// the ROI area rather than the whole grid.
// Passing NULL (or a wrong-length string) clears the mask = whole frame active.
// Until this existed the mask saved through /api/roi was stored and then ignored.
bool motionDetectSetRoiMask(const char* mask, int len);
void motionDetectClearRoiMask();
int  motionDetectRoiActiveBlocks();
void motionDetectTask(void* param);
bool isMotionDetected();
unsigned long getLastMotionTime();
uint32_t getMotionEventCount();
MotionDebugInfo getMotionDebugInfo();
void motionDetectResetBackground();

#endif // MOTION_DETECT_H
