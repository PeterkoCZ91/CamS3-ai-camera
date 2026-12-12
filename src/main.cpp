#include <Arduino.h>
#include <LittleFS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_task_wdt.h>
#include "flash_worker.h"
#include <esp_ota_ops.h>
#include <esp_idf_version.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "config.h"
#include "board_config.h"
#include "camera_manager.h"
#include "wifi_manager.h"
#include "web_server.h"
#include "stream_server.h"

#ifdef INCLUDE_MOTION_DETECT
#include "motion_detect.h"
#endif

#if defined(INCLUDE_FACE_DETECT) && defined(INCLUDE_MOTION_DETECT)
#include "face_detect.h"
#endif

#ifdef INCLUDE_TIMELAPSE
#include "timelapse.h"
#endif

#ifdef INCLUDE_TELEGRAM
#include "telegram.h"
#endif

#ifdef INCLUDE_PERSON_DETECT
#include "person_detection.h"
#include "tracker.h"
#endif

#ifdef INCLUDE_MQTT
#include "mqtt_handler.h"
#endif

#ifdef INCLUDE_ZONES
#include "zone_manager.h"
#endif

#ifdef INCLUDE_EVENT_LOG
#include "event_log.h"
#endif

#ifdef INCLUDE_OTA
#include <ElegantOTA.h>
#endif

#include "ws_log.h"
#include "system_stats.h"

#ifdef INCLUDE_SD_CARD
#include <SD.h>
#include <SPI.h>
#endif

static const char* TAG = "Main";

// Health watchdog
static unsigned long lastHealthCheck = 0;
static const unsigned long HEALTH_CHECK_INTERVAL = 30000;  // 30s
static int consecutiveCaptureFails = 0;
// cameraReinit() can now refuse to run (capture task wedged inside the driver).
// If it keeps refusing there is nothing left to try in-process — reboot.
static int failedReinits = 0;
static const int MAX_FAILED_REINITS = 3;
// Boot-time camera init failed: healthWatchdog retries a few times, then reboots.
static bool cameraBootOk = true;
static int  bootCameraRetries = 0;
static const int MAX_BOOT_CAMERA_RETRIES = 3;
static const unsigned long BOOT_CAMERA_RETRY_MS = 10000;

// LED status indication
#ifdef INCLUDE_LED_CONTROL
static void ledInit() {
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW);
}

static void ledBlink(int count, int onMs, int offMs) {
    for (int i = 0; i < count; i++) {
        digitalWrite(LED_PIN, HIGH);
        delay(onMs);
        digitalWrite(LED_PIN, LOW);
        if (i < count - 1) delay(offMs);
    }
}

static void ledSet(bool on) {
    if (appConfig.led_enabled) {
        digitalWrite(LED_PIN, on ? HIGH : LOW);
    } else {
        digitalWrite(LED_PIN, LOW);
    }
}
#endif

// Forward declaration
extern void webSocketBroadcastStatus();

#ifdef INCLUDE_SD_CARD
static bool sdInit() {
    SPI.begin(SD_CLK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
    // Try 20 MHz first; on breadboard/loose contacts this often fails — retry at 4 MHz.
    bool ok = SD.begin(SD_CS_PIN, SPI, 20000000);
    if (!ok) {
        logCapture("[%s] SD 20MHz mount failed, retrying @4MHz\n", TAG);
        SD.end();
        delay(50);
        ok = SD.begin(SD_CS_PIN, SPI, 4000000);
    }
    if (!ok) {
        logCapture("[%s] SD card mount failed (no card / bad contact / unformatted FAT)\n", TAG);
        return false;
    }

    uint8_t cardType = SD.cardType();
    if (cardType == CARD_NONE) {
        logCapture("[%s] No SD card inserted\n", TAG);
        SD.end();
        return false;
    }

    const char* typeStr = "UNKNOWN";
    if (cardType == CARD_MMC) typeStr = "MMC";
    else if (cardType == CARD_SD) typeStr = "SD";
    else if (cardType == CARD_SDHC) typeStr = "SDHC";

    logCapture("[%s] SD card: %s, %lluMB total, %lluMB used\n",
                  TAG, typeStr,
                  SD.totalBytes() / (1024 * 1024),
                  SD.usedBytes() / (1024 * 1024));

    // Create capture directories
    if (!SD.exists("/captures"))    SD.mkdir("/captures");
    if (!SD.exists("/timelapse"))   SD.mkdir("/timelapse");
    if (!SD.exists("/recordings"))  SD.mkdir("/recordings");

    return true;
}
#endif

// Run a camera reinit and escalate to a reboot if the camera cannot be recovered.
static void attemptCameraRecovery(const char* reason) {
    logCapture("[%s] Camera recovery (%s)\n", TAG, reason);

    // A reinit that "succeeds" but never yields a frame resets failedReinits, so the
    // fb_get-failure -> reinit loop used to repeat forever. Count recovery cycles
    // that follow a successful reinit with no frame published since, and reboot.
    static bool reinitedBefore = false;
    static uint32_t publishedAtReinit = 0;
    static int emptyReinitCycles = 0;
    if (reinitedBefore) {
        emptyReinitCycles = (getLastPublishedMs() == publishedAtReinit) ? emptyReinitCycles + 1 : 0;
        if (emptyReinitCycles >= MAX_FAILED_REINITS) {
            #ifdef INCLUDE_EVENT_LOG
            logEvent(EVT_UNKNOWN, "camera reinit yields no frames, rebooting");
            #endif
            logCapture("[%s] %d reinits produced no frame — rebooting\n", TAG, emptyReinitCycles);
            delay(200);
            ESP.restart();
        }
    }

    if (cameraReinit()) {
        failedReinits = 0;
        consecutiveCaptureFails = 0;
        reinitedBefore = true;
        publishedAtReinit = getLastPublishedMs();
        return;
    }

    failedReinits++;
    logCapture("[%s] Camera reinit failed (%d/%d)\n", TAG, failedReinits, MAX_FAILED_REINITS);
    if (failedReinits >= MAX_FAILED_REINITS) {
        #ifdef INCLUDE_EVENT_LOG
        logEvent(EVT_UNKNOWN, "camera unrecoverable, rebooting");
        #endif
        logCapture("[%s] Camera unrecoverable — rebooting\n", TAG);
        delay(200);
        ESP.restart();
    }
}

// Log stack high-water marks (minimum free stack ever, in bytes) of named tasks.
static void logStackWatermarks() {
    static const char* const names[] = {
        "capture", "focus", "motion", "persondet", "facedet",
        "timelapse", "telegram", "mqtt", "async_tcp", "loopTask"
    };
    char line[256];
    size_t n = 0;
    line[0] = '\0';
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        TaskHandle_t h = xTaskGetHandle(names[i]);
        if (!h) continue;
        int w = snprintf(line + n, sizeof(line) - n, " %s=%u", names[i],
                         (unsigned)uxTaskGetStackHighWaterMark(h));
        if (w < 0 || (size_t)w >= sizeof(line) - n) break;
        n += (size_t)w;
    }
    logCapture("[%s] Stack free min (B):%s\n", TAG, line);
}

static void healthWatchdog() {
    // Boot-time camera failure: nothing else recovers it (WiFi/web keep running).
    if (!cameraBootOk) {
        static unsigned long lastBootRetry = 0;
        if (millis() - lastBootRetry < BOOT_CAMERA_RETRY_MS) return;
        lastBootRetry = millis();
        bootCameraRetries++;
        logCapture("[%s] Camera still down after boot (retry %d/%d)\n",
                   TAG, bootCameraRetries, MAX_BOOT_CAMERA_RETRIES);
        if (cameraInit()) {
            // Detection tasks were skipped at boot; a clean restart brings up everything.
            logCapture("[%s] Camera recovered — rebooting to start all tasks\n", TAG);
            delay(200);
            ESP.restart();
        }
        if (bootCameraRetries >= MAX_BOOT_CAMERA_RETRIES) {
            #ifdef INCLUDE_EVENT_LOG
            logEvent(EVT_UNKNOWN, "camera init failed at boot, rebooting");
            #endif
            logCapture("[%s] Camera never came up — rebooting\n", TAG);
            delay(200);
            ESP.restart();
        }
        return;
    }

    // Handle out-of-band reinit request from capture task (repeated fb_get failures)
    if (cameraReinitRequested()) {
        cameraClearReinitRequest();
        attemptCameraRecovery("requested by capture task");
        lastHealthCheck = millis();
        return;
    }

    if (millis() - lastHealthCheck < HEALTH_CHECK_INTERVAL) return;
    lastHealthCheck = millis();

    systemStatsTick();

    // Check capture health
    // Judge by the last frame PUBLISHED to the ring, not the last fb_get: dropped
    // (ring full) or oversize frames advance getLastCaptureMs() but feed nobody.
    uint32_t lastCapture = getLastPublishedMs();
    bool neverPublished = (lastCapture == 0 && getCaptureCount() > 0 && millis() > 30000);
    if ((lastCapture > 0 && (millis() - lastCapture) > 10000) || neverPublished) {
        consecutiveCaptureFails++;
        logCapture("[%s] WARNING: No frame published for %lums (fails: %d)\n",
                      TAG, lastCapture ? millis() - lastCapture : millis(), consecutiveCaptureFails);

        if (consecutiveCaptureFails >= 3) {
            attemptCameraRecovery("no capture for 30s");
        }
    } else {
        consecutiveCaptureFails = 0;
    }

    // Health line. Free heap alone hides the failure mode that actually bites on
    // this board: the heap stays "big enough" while the largest contiguous block
    // shrinks below what a TLS handshake or a JPEG copy needs. Log fragmentation
    // (1 - largest_block/free) and the drift against the first measurement so a
    // slow leak is visible without external tooling.
    uint32_t freeHeap = ESP.getFreeHeap();
    uint32_t maxBlock = ESP.getMaxAllocHeap();
    int fragPct = freeHeap > 0 ? (int)(100 - (uint64_t)maxBlock * 100 / freeHeap) : 0;

    static uint32_t heapBaseline = 0;
    if (heapBaseline == 0) heapBaseline = freeHeap;
    int32_t drift = (int32_t)freeHeap - (int32_t)heapBaseline;

    logCapture("[%s] Health: heap=%uKB (min=%uKB max_block=%uKB frag=%d%% drift=%+dKB) "
               "psram=%uKB fps=%.1f clients=%d/%d errors=%lu dropped=%lu oversize=%lu\n",
               TAG,
               (unsigned)(freeHeap / 1024),
               (unsigned)(ESP.getMinFreeHeap() / 1024),
               (unsigned)(maxBlock / 1024),
               fragPct,
               (int)(drift / 1024),
               (unsigned)(ESP.getFreePsram() / 1024),
               getCaptureFps(),
               getStreamClientCount(),
               getDetectionStreamClientCount(),
               getCaptureErrors(),
               (unsigned long)getRingDroppedFrames(),
               (unsigned long)getOversizeDroppedFrames());

    // Stack watermarks, low frequency (every ~10 min).
    {
        static unsigned long lastStackLog = 0;
        if (lastStackLog == 0 || millis() - lastStackLog > 600000UL) {
            lastStackLog = millis();
            logStackWatermarks();
        }
    }

    // Detection pipeline counters — the numbers you need when tuning thresholds.
    #if defined(INCLUDE_MOTION_DETECT) || defined(INCLUDE_PERSON_DETECT)
    {
        #ifdef INCLUDE_MOTION_DETECT
        MotionDebugInfo mdi = getMotionDebugInfo();
        #endif
        #ifdef INCLUDE_PERSON_DETECT
        // One snapshot, so total and parts in the line come from the same frame.
        PersonDetectResult pdr = getPersonDetectResult();
        #endif
        logCapture("[%s] Perf:"
                   #ifdef INCLUDE_MOTION_DETECT
                   " motion_events=%lu changed=%.1f%% bright=%.0f night=%d decode=%lums decode_wait=%lums analysis=%lums"
                   #endif
                   #ifdef INCLUDE_PERSON_DETECT
                   " person_events=%lu tracks=%d infer=%lums pd_decode=%lums pd_pre=%lums pd_dsp=%lums pd_nn=%lums last=%s"
                   #endif
                   "\n",
                   TAG
                   #ifdef INCLUDE_MOTION_DETECT
                   , getMotionEventCount(), mdi.changed_pct, mdi.avg_brightness,
                   mdi.night_mode ? 1 : 0, (unsigned long)mdi.decode_ms,
                   (unsigned long)mdi.decode_wait_ms, (unsigned long)mdi.analysis_ms
                   #endif
                   #ifdef INCLUDE_PERSON_DETECT
                   , getPersonEventCount(), pdr.track_count,
                   (unsigned long)pdr.inference_ms, (unsigned long)pdr.decode_ms,
                   (unsigned long)pdr.preprocess_ms, (unsigned long)pdr.dsp_ms,
                   (unsigned long)pdr.infer_ms,
                   personDecisionToString(pdr.decision)
                   #endif
                   );
    }
    #endif

    // Low heap is worth a persisted event, not just a serial line — it is the
    // usual precursor to a watchdog reboot and EVT_LOW_MEMORY was never emitted.
    #ifdef INCLUDE_EVENT_LOG
    static unsigned long lastLowMemEvent = 0;
    const uint32_t LOW_HEAP_KB = 40;
    if (freeHeap / 1024 < LOW_HEAP_KB &&
        (lastLowMemEvent == 0 || millis() - lastLowMemEvent > 600000)) {  // max 1 per 10 min
        lastLowMemEvent = millis();
        char detail[EVENT_DETAIL_LEN];
        snprintf(detail, sizeof(detail), "heap=%uKB frag=%d%%",
                 (unsigned)(freeHeap / 1024), fragPct);
        logEvent(EVT_LOW_MEMORY, detail);
    }
    #endif
}

// ── OTA rollback ──────────────────────────────────────────────────────────────
// The bootloader is built with CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE, but the
// Arduino core marks a freshly flashed OTA image valid in initArduino(), *before*
// setup() runs, so an update that crash-loops right after boot was never rolled
// back. Overriding this weak hook (C linkage, defined in esp32-hal-misc.c on both
// 2.0.x and 3.x) defers that decision to otaConfirmIfHealthy() below, which
// confirms the image only after it has proved it can do its job for a while. If it
// panics, hangs into the task watchdog or loses power before that, the bootloader
// boots the previous slot. For a serial-flashed image the state is not
// PENDING_VERIFY and nothing happens.
extern "C" bool verifyRollbackLater() { return true; }

static void otaConfirmIfHealthy() {
    static bool done = false;
    static uint32_t capturesAtStart = 0;
    if (done || millis() < 60000) return;
    if (capturesAtStart == 0) {
        // First call after the 60 s grace: read the image state once (otadata lives
        // in flash, no need to re-read it every loop).
        const esp_partition_t* running = esp_ota_get_running_partition();
        esp_ota_img_states_t state;
        if (!running || esp_ota_get_state_partition(running, &state) != ESP_OK ||
            state != ESP_OTA_IMG_PENDING_VERIFY) {
            done = true;
            return;
        }
        capturesAtStart = getCaptureCount() + 1;  // +1: never 0
    }
    // 60 s up, Wi-Fi joined, capture task still producing frames (10 more since the
    // grace period ended). Never healthy (no Wi-Fi, no camera) means the image stays
    // unconfirmed and the next reboot rolls it back. The viewer stream server is
    // deliberately not a condition: it is optional (stream_url falls back to port
    // 81), so a unit where only it failed is still a working camera.
    // The async web server has no running flag; reaching loop() means
    // webServerInit() has already returned.
    if (!isWiFiConnected() || getCaptureCount() < capturesAtStart + 10) {
        return;
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    logCapture("[OTA] New firmware passed the health window, rollback cancelled: %s\n",
               esp_err_to_name(err));
    done = true;
}

void setup() {
    // Set ENA + ANA_RST_EN + RST_ENA (read-modify-write, keeps the threshold/wait bits).
    // The old plain write of 0x10000 only set RST_WAIT and cleared all three, i.e. it
    // DISABLED the detector. Enabled, a supply sag now gives a clean BROWNOUT reset
    // (counted in brownout_restarts) instead of undefined behaviour at low voltage.
    REG_SET_BIT(RTC_CNTL_BROWN_OUT_REG, RTC_CNTL_BROWN_OUT_ENA |
                RTC_CNTL_BROWN_OUT_ANA_RST_EN | RTC_CNTL_BROWN_OUT_RST_ENA);
    uint32_t brownOutRegVal = REG_READ(RTC_CNTL_BROWN_OUT_REG);  // logged after logInit()

    // Task watchdog: 20s timeout, panic on trigger so core dump + reset happen.
    // ESP-IDF 5 takes a config struct, and the core already started the TWDT at boot
    // (CONFIG_ESP_TASK_WDT_INIT, 5 s, idle task of CPU0 subscribed). init() then
    // fails with ESP_ERR_INVALID_STATE and leaves the 5 s timeout in force — every
    // long camera reinit would panic. IDF 4.4's init() silently reconfigured, so
    // reconfigure() is the equivalent; init() covers a core built without TWDT.
    // idle_core_mask keeps CPU0's idle task watched, as the sdkconfig default did.
    esp_err_t twdtErr;  // logged once logInit() has run
#if ESP_IDF_VERSION_MAJOR >= 5
    {
        esp_task_wdt_config_t twdt = {
            .timeout_ms = 20000,
            .idle_core_mask = (1 << 0),
            .trigger_panic = true,
        };
        twdtErr = esp_task_wdt_reconfigure(&twdt);
        if (twdtErr == ESP_ERR_INVALID_STATE) twdtErr = esp_task_wdt_init(&twdt);
    }
#else
    twdtErr = esp_task_wdt_init(20, true);  // IDF 4.4: reconfigures when already running
#endif
    esp_task_wdt_add(NULL);  // subscribe loop task

    Serial.begin(115200);
    delay(1000);

    // Initialize log ring buffer early so it captures boot messages
    logInit();

    logCapture("\n========================================\n");
    logCapture("  %s Firmware v%s\n", DEVICE_NAME, FIRMWARE_VERSION);
    logCapture("  M5Stack Unit CamS3 5MP\n");
    logCapture("========================================\n");
    if (twdtErr != ESP_OK) logCapture("[WDT] Task watchdog setup failed: %s\n", esp_err_to_name(twdtErr));
    logCapture("  CPU: %dMHz, SRAM: %dKB\n", ESP.getCpuFreqMHz(), ESP.getHeapSize() / 1024);
    logCapture("  PSRAM: %s (%dMB)\n",
                  psramFound() ? "OK" : "NOT FOUND",
                  ESP.getPsramSize() / (1024 * 1024));
    logCapture("  Flash: %dMB\n", ESP.getFlashChipSize() / (1024 * 1024));
    logCapture("========================================\n");
    logCapture("[%s] Brownout detector enabled, reg=0x%08lX\n", TAG, (unsigned long)brownOutRegVal);

    #ifdef INCLUDE_LED_CONTROL
    ledInit();
    ledBlink(2, 100, 100);  // Boot indicator
    #endif

    // Initialize LittleFS
    if (!LittleFS.begin(true)) {
        logCapture("[%s] LittleFS mount failed!\n", TAG);
    } else {
        logCapture("[%s] LittleFS mounted\n", TAG);
    }

    // Worker for flash writes, so PSRAM-stack tasks never touch flash themselves.
    flashWorkerStart();

    // Restart accounting needs LittleFS and should run before anything can crash.
    systemStatsBegin();

    // Load configuration
    loadConfig();

    #ifdef INCLUDE_EVENT_LOG
    initEventLog();
    #endif

    #ifdef INCLUDE_ZONES
    initZoneManager();
    #endif

    // Default password still in place? Log it, and the admin UI will show a banner
    // (via /api/status → "default_password": true) until the user changes it.
    // We deliberately do NOT auto-generate — users without UART would get locked out.
    if (appConfig.auth.http_pass == String(DEFAULT_HTTP_PASS)) {
        Serial.println("[Main] WARNING: default admin password in use — change it in Settings");
    }

    #ifdef INCLUDE_SD_CARD
    sdInit();
    #endif
    esp_task_wdt_reset();

    // Initialize camera
    // Capture/motion tasks must not start on a failed init (ring slot may be NULL).
    bool cameraOk = cameraInit();
    esp_task_wdt_reset();
    cameraBootOk = cameraOk;
    if (!cameraOk) {
        logCapture("[%s] CRITICAL: Camera init failed!\n", TAG);
        #ifdef INCLUDE_LED_CONTROL
        ledBlink(5, 200, 200);  // Error indicator
        #endif
        // Continue anyway - WiFi and web server can still work for diagnostics
    }

    // Initialize WiFi
    wifiInit();
    esp_task_wdt_reset();

    // Start capture task
    if (cameraOk && !startCaptureTask()) {
        logCapture("[%s] Capture task failed to start\n", TAG);
    }

    // Start servers
    streamServerInit();
    webServerInit();

    // Create cascade semaphore for motion -> person detection pipeline
    #if defined(INCLUDE_MOTION_DETECT) && defined(INCLUDE_PERSON_DETECT)
    SemaphoreHandle_t motionCascadeSem = xSemaphoreCreateBinary();
    #endif

    // Start motion detection task
    #ifdef INCLUDE_MOTION_DETECT
    bool motionOk = cameraOk && motionDetectInit();
    // Apply the stored ROI mask, if any. Before this the mask written through
    // /api/roi was persisted and then never read by the detector.
    #ifdef INCLUDE_ZONES
    {
        char roi[MOTION_GRID_SIZE + 1] = {0};
        if (loadROIMask(roi, sizeof(roi))) {
            int len = strlen(roi);
            if (motionDetectSetRoiMask(roi, len)) {
                logCapture("[%s] ROI mask applied (%d/%d blocks active)\n",
                           TAG, motionDetectRoiActiveBlocks(), MOTION_GRID_SIZE);
            } else {
                logCapture("[%s] Stored ROI mask ignored (len %d, expected %d)\n",
                           TAG, len, MOTION_GRID_SIZE);
            }
        }
    }
    #endif
    #ifdef INCLUDE_PERSON_DETECT
    motionDetectSetSemaphore(motionCascadeSem);
    #endif
    if (motionOk) {
        // Core 1, not 0: /api/tasks on a QXGA camera streaming to A12 showed core 0
        // at ~98 % busy (wifi, lwIP "tiT", cam_task, stream httpd) and core 1 ~77 %
        // idle. Pinned to core 0, the JPG_SCALE_8X decode took 1.4-1.7 s with zero
        // lock wait — pure CPU starvation — so motion ran at ~0.6 Hz. On core 1 it
        // shares only with the capture task, which has the higher priority (6 > 3)
        // and so is never delayed by a decode.
        xTaskCreatePinnedToCoreWithCaps(motionDetectTask, "motion", 6144, NULL, 3, NULL, 1,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        logCapture("[%s] Motion detection task created\n", TAG);
    } else {
        logCapture("[%s] Motion detection NOT started (camera or buffer init failed)\n", TAG);
    }
    #endif

    // Start person detection task (FOMO + tracker, cascade from motion)
    #if defined(INCLUDE_PERSON_DETECT) && defined(INCLUDE_MOTION_DETECT) && !defined(LITE_MODE)
    if (personDetectInit()) {
        personDetectSetSemaphore(motionCascadeSem);
        // Core 1, for the same reason as motion above: core 0 is ~98 % busy with
        // Wi-Fi, lwIP, cam_task and the stream servers, and there the same 1/8
        // decode took 1.4-1.7 s instead of ~0.65 s - CPU starvation, not the
        // decoder. person_inference_ms of ~2.6 s at QXGA was mostly that.
        // Priority 2 sits below capture (6) and motion (3), so frames and motion
        // analysis are never delayed by an inference; it is above the Arduino loop
        // (1), which therefore waits out one inference (~1-2 s, well inside the
        // 20 s task watchdog) before its next pass - it only supervises Wi-Fi,
        // health and OTA, none of which is that latency-sensitive.
        xTaskCreatePinnedToCoreWithCaps(personDetectTask, "persondet", 8192, NULL, 2, NULL, 1,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        logCapture("[%s] Person detection task created\n", TAG);
    } else {
        logCapture("[%s] Person detection init failed — task NOT started\n", TAG);
    }
    #endif

    // Start face detection task (requires motion detection)
    #if defined(INCLUDE_FACE_DETECT) && defined(INCLUDE_MOTION_DETECT) && !defined(LITE_MODE)
    if (faceDetectInit()) {
        xTaskCreatePinnedToCore(faceDetectTask, "facedet", 8192, NULL, 2, NULL, 0);
        logCapture("[%s] Face detection task created\n", TAG);
    } else {
        logCapture("[%s] Face detection init failed — task NOT started\n", TAG);
    }
    #endif

    // Start timelapse task
    #if defined(INCLUDE_TIMELAPSE) && !defined(LITE_MODE)
    timelapseInit();
    // Stack in PSRAM: this task never writes flash (SD only), so it may live there
    // and spare ~6 kB of scarce internal heap. Tasks that call saveConfig()/logEvent()
    // (flash writes with the cache off) must keep internal stacks.
    xTaskCreatePinnedToCoreWithCaps(timelapseTask, "timelapse", 6144, NULL, 2, NULL, 0,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    logCapture("[%s] Timelapse task created\n", TAG);
    #endif

    // NTP time sync. Used to be configured only inside INCLUDE_TELEGRAM (for the
    // active-hours window), so a build or install without Telegram never had wall
    // time: event-log entries carried uptime only. Event epochs and logs need it
    // regardless. SNTP retries on its own until Wi-Fi is up; in AP mode it is idle.
    // The timezone is a config key (`timezone`); its default is the CET rule that
    // used to be hardcoded here.
    configTzTime(appConfig.tz.c_str(), NTP_SERVER);
    logCapture("[%s] NTP time sync configured (TZ %s)\n", TAG, appConfig.tz.c_str());

    // Telegram
    #ifdef INCLUDE_TELEGRAM
    telegramInit();
    // 16 kB, not 8: one getUpdates poll nests HTTPClient -> WiFiClientSecure -> the mbedTLS
    // handshake on top of the poll's own locals, and 8 kB left 96 bytes at the point where
    // the stack check killed the task (core dump 2026-12-12). The stack is in PSRAM, so the
    // extra size costs no internal RAM. /api/status telegram_stack_min_free shows the margin.
    xTaskCreatePinnedToCoreWithCaps(telegramTask, "telegram", 16384, NULL, 2, NULL, 0,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    logCapture("[%s] Telegram task created\n", TAG);
    #endif

    // Start MQTT task
    #ifdef INCLUDE_MQTT
    mqttInit();
    xTaskCreatePinnedToCoreWithCaps(mqttTask, "mqtt", 6144, NULL, 2, NULL, 0,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    logCapture("[%s] MQTT task created\n", TAG);
    #endif

    // Give tasks a chance to run their first iteration
    esp_task_wdt_reset();
    delay(2000);
    esp_task_wdt_reset();

    #ifdef INCLUDE_LED_CONTROL
    ledSet(true);  // Solid LED = running
    #endif

    logCapture("[%s] Boot complete! Access at http://%s\n", TAG, getIPAddress().c_str());
    logCapture("[%s] Stream at http://%s:%d/stream (analytics: :%d/detection-stream)\n", TAG,
               getIPAddress().c_str(),
               viewerStreamServerRunning() ? VIEWER_STREAM_PORT : STREAM_PORT, STREAM_PORT);

    #ifdef INCLUDE_OTA
    logCapture("[%s] OTA at http://%s/update\n", TAG, getIPAddress().c_str());
    #endif

    // Note: rich boot message is sent from telegramTask() once WiFi + TLS
    // are actually up. At this point isTelegramConnected() only checks that
    // creds exist, not that we can reach api.telegram.org.
}

void loop() {
    esp_task_wdt_reset();
    wifiLoop();
    healthWatchdog();
    webSocketBroadcastStatus();
    otaConfirmIfHealthy();

    #ifdef INCLUDE_OTA
    // ElegantOTA only *requests* the post-update reboot; the restart itself happens
    // here, two seconds later. Without this call (an old comment claimed the async
    // server did it — it does not) an OTA flashed fine but the new image only ran
    // after the next power cycle or crash.
    ElegantOTA.loop();
    #endif

    // Small delay to prevent WDT reset
    delay(10);
}
