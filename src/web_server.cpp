#include "web_server.h"
#include "config.h"
#include "camera_manager.h"
#include "wifi_manager.h"
#include "board_config.h"
#include "lens_profiles.h"
#include "stream_server.h"
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Update.h>
#include <WiFi.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_core_dump.h>
#include <esp_flash.h>

#ifdef INCLUDE_OTA
#include <ElegantOTA.h>
#endif

#ifdef INCLUDE_MOTION_DETECT
#include "motion_detect.h"
#endif

#if defined(INCLUDE_FACE_DETECT) && defined(INCLUDE_MOTION_DETECT)
#include "face_detect.h"
#endif

#ifdef INCLUDE_SD_CARD
#include <SD.h>
#include <SPI.h>
#include "sd_store.h"
#endif

#ifdef INCLUDE_TELEGRAM
#include "telegram.h"
#endif

#ifdef INCLUDE_PERSON_DETECT
#include "person_detection.h"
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

#include "ws_log.h"
#include "focus_score.h"
#include "system_stats.h"

static const char* TAG = "WebSrv";
static AsyncWebServer server(HTTP_PORT);
static AsyncWebSocket ws("/ws");

#if defined(INCLUDE_MOTION_DETECT) || defined(INCLUDE_PERSON_DETECT)
// Why the DC-only decoder handed frames elsewhere (diagnostics for the rare
// fallbacks, see jpeg_dc_luma.h). `prefix` is "" for motion, "person_" for person.
// Sizes are the 1/8-scale grid (JPEG pixels / 8). fallback_last_line is a line in
// src/jpeg_dc_luma.cpp of the same firmware version.
static void addDcFallbackStats(JsonDocument& doc, const char* prefix, const JpegDcFallbackStats& st) {
    char k[48];
    auto key = [&](const char* name) { snprintf(k, sizeof(k), "%s%s", prefix, name); return k; };
    static const char* const slotNames[JDC_STAT_SLOTS] = {"size_mismatch", "unsupported", "corrupt", "too_big"};
    uint32_t last = st.lastMs;
    uint32_t now = millis();
    doc[key("fallback_last_ago_s")] = last ? (int)((now - last) / 1000) : -1;
    doc[key("fallback_last_reason")] = last ? slotNames[st.lastSlot < JDC_STAT_SLOTS ? st.lastSlot : 0] : "none";
    doc[key("fallback_last_line")] = st.lastLine;
    doc[key("fallback_last_marker")] = st.lastMarker;   // last JPEG marker byte parsed (e.g. 218 = 0xDA SOS)
    doc[key("fallback_last_jpeg_bytes")] = st.lastLen;
    doc[key("fallback_last_w8")] = st.lastDw;
    doc[key("fallback_last_h8")] = st.lastDh;
    doc[key("fallback_last_exp_w8")] = st.lastExpW;
    doc[key("fallback_last_exp_h8")] = st.lastExpH;
    doc[key("fallback_last_ncomp")] = st.lastNcomp;
    doc[key("fallback_last_sampling")] = st.lastNcomp
        ? (st.lastNcomp == 1 ? String(st.lastSampling[0], HEX)
                             : String(st.lastSampling[0], HEX) + "," + String(st.lastSampling[1], HEX) + "," + String(st.lastSampling[2], HEX))
        : String("");
    doc[key("fallback_last_dri")] = st.lastDri;
    JsonObject c = doc[key("fallback_counts")].to<JsonObject>();
    for (int i = 0; i < JDC_STAT_SLOTS; i++) c[slotNames[i]] = st.counts[i];
}
#endif

// Forward declarations
static void setupApiRoutes();
static void setupWebSocket();
static void setupStaticFiles();

// HTTP Basic Auth check for sensitive endpoints.
// Returns true when authorized; otherwise sends 401 and returns false.
static bool requireAuth(AsyncWebServerRequest* request) {
    // Fail closed: empty credentials (e.g. a blank "user" in config.json) used to
    // disable auth entirely. Fall back to the defaults instead, so the device stays
    // protected and reachable.
    String user = appConfig.auth.http_user.length() ? appConfig.auth.http_user : String(DEFAULT_HTTP_USER);
    String pass = appConfig.auth.http_pass.length() ? appConfig.auth.http_pass : String(DEFAULT_HTTP_PASS);
    if (!request->authenticate(user.c_str(), pass.c_str())) {
        request->requestAuthentication();
        return false;
    }
    return true;
}

// ElegantOTA keeps its own copy of the credentials, set once at startup; without a
// refresh the OTA page kept accepting the OLD password after a change.
static void applyOtaAuth() {
#ifdef INCLUDE_OTA
    String user = appConfig.auth.http_user.length() ? appConfig.auth.http_user : String(DEFAULT_HTTP_USER);
    String pass = appConfig.auth.http_pass.length() ? appConfig.auth.http_pass : String(DEFAULT_HTTP_PASS);
    ElegantOTA.setAuth(user.c_str(), pass.c_str());
#endif
}

// Session-lifetime CSRF token. Rotates on reboot; held in RAM only.
static char csrfToken[33] = {0};
static void csrfGenerate() {
    const char* alpha = "0123456789abcdef";
    for (int i = 0; i < 32; i++) csrfToken[i] = alpha[esp_random() & 0x0F];
    csrfToken[32] = 0;
}

// Returns true when CSRF is disabled OR the request carries the right X-CSRF-Token header.
// When required and missing/wrong: sends 403 and returns false.
static bool requireCsrf(AsyncWebServerRequest* request) {
    if (!appConfig.auth.csrf_required) return true;

    // The legacy endpoints (/settings, /record, /ir-control, /save_frame) predate
    // /api/csrf and are used by scripted integrations that cannot fetch a token.
    // Exempting them wholesale left a real CSRF hole, because a browser that has
    // cached Basic Auth for this device will happily submit a cross-site form POST.
    //
    // Split the difference on origin: browsers always attach Origin (and modern ones
    // Sec-Fetch-Site) to a cross-origin POST; curl, requests and similar clients
    // send neither. So token-less requests are accepted only when they clearly did
    // not come from a page in someone's browser.
    if (!request->url().startsWith("/api/")) {
        bool browserOriginated = request->hasHeader("Origin") ||
                                 request->hasHeader("Sec-Fetch-Site");
        if (!browserOriginated) return true;
    }
    if (!request->hasHeader("X-CSRF-Token")) {
        request->send(403, "application/json", "{\"error\":\"CSRF token missing\"}");
        return false;
    }
    if (request->header("X-CSRF-Token") != String(csrfToken)) {
        request->send(403, "application/json", "{\"error\":\"CSRF token invalid\"}");
        return false;
    }
    return true;
}

#ifdef INCLUDE_SD_CARD
static void setupSdRoutes();
#endif

// Firmware identity — lazily computed once per boot. SHA-256 of the running
// OTA partition lets the operator verify an upload matches their build output.
// Separate from any build-time elf hash (esp_app_desc_t::app_elf_sha256, which
// covers the ELF, not the flashed .bin).
static String fwSha256Hex;
static String fwAppVersion;
static String fwCompileTime;

static String bytesToHex(const uint8_t* buf, size_t len) {
    static const char* hex = "0123456789abcdef";
    String out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        out += hex[(buf[i] >> 4) & 0xF];
        out += hex[buf[i] & 0xF];
    }
    return out;
}

static void computeRunningFirmwareIdentity() {
    if (fwSha256Hex.length() > 0) return;  // already computed

    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running) {
        uint8_t sha[32] = {0};
        if (esp_partition_get_sha256(running, sha) == ESP_OK) {
            fwSha256Hex = bytesToHex(sha, 32);
        }
        esp_app_desc_t desc;
        if (esp_ota_get_partition_description(running, &desc) == ESP_OK) {
            fwAppVersion  = String(desc.version);
            fwCompileTime = String(desc.date) + " " + String(desc.time);
        }
    }
}

// Post-OTA callback: compute SHA-256 of the newly-flashed partition and log it
// so the operator can compare against their build output (fwVerify.py etc.).
// Called on the async task context after Update.end() succeeds — safe to read flash.
static void logNewFirmwareSha() {
    const esp_partition_t* next = esp_ota_get_next_update_partition(NULL);
    if (!next) {
        logCapture("[%s] OTA: cannot locate next update partition\n", TAG);
        return;
    }
    uint8_t sha[32] = {0};
    if (esp_partition_get_sha256(next, sha) != ESP_OK) {
        logCapture("[%s] OTA: SHA-256 computation failed\n", TAG);
        return;
    }
    String hex = bytesToHex(sha, 32);
    logCapture("[%s] OTA complete — new partition SHA-256: %s\n", TAG, hex.c_str());
}

static int clampInt(int value, int lo, int hi) {
    return value < lo ? lo : (value > hi ? hi : value);
}

static float clampFloat(float value, float lo, float hi) {
    return value < lo ? lo : (value > hi ? hi : value);
}

// Uptime calculation
static String formatUptime() {
    unsigned long sec = millis() / 1000;
    unsigned long d = sec / 86400; sec %= 86400;
    unsigned long h = sec / 3600;  sec %= 3600;
    unsigned long m = sec / 60;    sec %= 60;
    char buf[32];
    if (d > 0)
        snprintf(buf, sizeof(buf), "%lud %02lu:%02lu:%02lu", d, h, m, sec);
    else
        snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu", h, m, sec);
    return String(buf);
}

static uint32_t getFrameAgeMs() {
    // Age of the last frame actually published to the ring (what streams and
    // detectors can see), not of the last sensor grab: oversized or dropped frames
    // advance lastCaptureMs but never reach a consumer.
    uint32_t last = getLastPublishedMs();
    if (last == 0) return 0xFFFFFFFF;
    uint32_t now = millis();
    return now >= last ? (now - last) : 0;
}

static String httpBaseUrl() {
    return "http://" + getIPAddress();
}

static String streamBaseUrl() {
    return httpBaseUrl() + ":" + String(STREAM_PORT);
}

// Where people watch. A browser on STREAM_PORT queues behind whatever stream that
// server is already sending (A12 holds it permanently), so viewers get their own.
static String viewerStreamUrl() {
    uint16_t port = viewerStreamServerRunning() ? VIEWER_STREAM_PORT : STREAM_PORT;
    return httpBaseUrl() + ":" + String(port) + "/stream";
}

// Name the fitted sensor from the PID the driver actually read. A hard-coded
// "PY260" was wrong on a unit that reports 0x3660 (OV3660) — the board is documented
// with a PY260, but the chip on a given unit is what the sensor says it is.
static const char* sensorNameFromPid() {
    sensor_t* s = esp_camera_sensor_get();
    if (!s) return "unknown";
    switch (s->id.PID) {
        case CAM_PID_MEGA_CCM: return "MEGA_CCM";  // newer 5MP units (issue #1)
        case 0x3660: return "OV3660";
        case 0x5640: return "OV5640";
        case 0x2640: return "OV2640";
        default:     return "PY260";   // the Unit CamS3's documented sensor
    }
}

// Build status JSON (shared by /api/status and WebSocket)
static String buildStatusJson() {
    JsonDocument doc;

    // System info
    computeRunningFirmwareIdentity();
    doc["version"]     = FIRMWARE_VERSION;
    doc["fw_sha256"]   = fwSha256Hex;
    doc["fw_version"]  = fwAppVersion;
    doc["fw_built"]    = fwCompileTime;
    doc["device"]      = DEVICE_NAME;
    doc["uptime"]      = formatUptime();
    doc["uptime_sec"]  = millis() / 1000;
    doc["free_heap"]   = ESP.getFreeHeap();
    doc["free_psram"]  = ESP.getFreePsram();
    // UI banner hint: true while http_pass is still the compiled-in default.
    doc["default_password"] = (appConfig.auth.http_pass == String(DEFAULT_HTTP_PASS));
    doc["total_psram"] = ESP.getPsramSize();
    doc["cpu_freq"]    = ESP.getCpuFreqMHz();
    doc["flash_size"]  = ESP.getFlashChipSize();
    doc["sdk"]         = ESP.getSdkVersion();
    // Restart history + reset reason: tells you whether this uptime is the first
    // attempt or the thirty-first.
    systemStatsToJson(doc);

    // WiFi
    doc["ip"]   = getIPAddress();
    doc["rssi"] = getRSSI();
    doc["mac"]  = getMACAddress();
    doc["wifi_mode"] = isWiFiConnected() ? "STA" : "AP";
    doc["hostname"]  = appConfig.wifi.hostname;

    // Camera
    int streamClients = getStreamClientCount();
    int detectionClients = getDetectionStreamClientCount();
    doc["capture_fps"]    = getCaptureFps();
    doc["capture_count"]  = getCaptureCount();
    doc["capture_errors"] = getCaptureErrors();
    doc["ring_dropped"]   = getRingDroppedFrames();
    doc["last_capture_ms"] = getLastCaptureMs();
    doc["frame_age_ms"]   = getFrameAgeMs();
    doc["stream_clients"] = streamClients;
    doc["detection_clients"] = detectionClients;
    doc["total_stream_clients"] = streamClients + detectionClients;
    doc["stream_url"] = viewerStreamUrl();
    doc["detection_stream_url"] = streamBaseUrl() + "/detection-stream";
    doc["snapshot_url"] = httpBaseUrl() + "/frame";

    sensor_t* s = esp_camera_sensor_get();
    if (s) {
        doc["sensor_pid"] = s->id.PID;
    }

    // Camera settings (current)
    doc["frame_size"]    = appConfig.camera.frame_size;
    doc["jpeg_quality"]  = appConfig.camera.jpeg_quality;
    doc["brightness"]    = appConfig.camera.brightness;
    doc["contrast"]      = appConfig.camera.contrast;
    doc["saturation"]    = appConfig.camera.saturation;
    doc["sharpness"]     = appConfig.camera.sharpness;
    doc["denoise"]       = appConfig.camera.denoise;
    doc["ae_level"]      = appConfig.camera.ae_level;
    doc["ae_metering"]   = appConfig.camera.ae_metering;
    doc["aec_value"]     = appConfig.camera.aec_value;
    doc["agc_gain"]      = appConfig.camera.agc_gain;
    doc["gainceiling"]   = appConfig.camera.gainceiling;
    doc["wb_mode"]       = appConfig.camera.wb_mode;
    doc["vflip"]         = appConfig.camera.vflip;
    doc["hmirror"]       = appConfig.camera.hmirror;
    doc["aec"]           = appConfig.camera.aec;
    doc["aec2"]          = appConfig.camera.aec2;
    doc["agc"]           = appConfig.camera.agc;
    doc["auto_profile"]  = appConfig.camera.auto_profile;
    doc["awb"]           = appConfig.camera.awb;
    doc["bpc"]           = appConfig.camera.bpc;
    doc["wpc"]           = appConfig.camera.wpc;
    doc["raw_gma"]       = appConfig.camera.raw_gma;
    doc["lenc"]          = appConfig.camera.lenc;

    // Motion
    doc["motion_enabled"]  = appConfig.motion.enabled;
    doc["motion_threshold"] = appConfig.motion.threshold;
    doc["motion_cooldown"]  = appConfig.motion.cooldown_sec;
    doc["motion_max_area"]  = appConfig.motion.max_area_pct;
    doc["motion_min_area"]  = appConfig.motion.min_area_pct;
    doc["motion_ema_alpha_day"]   = appConfig.motion.ema_alpha_day;
    doc["motion_ema_alpha_night"] = appConfig.motion.ema_alpha_night;
    doc["motion_training_frames"] = appConfig.motion.training_frames;
    doc["motion_agc_gain_factor"] = appConfig.motion.agc_gain_factor;
    doc["motion_brightness_min"]  = appConfig.motion.brightness_min;
    doc["motion_temporal_filter"] = appConfig.motion.temporal_filter;
    doc["motion_spatial_filter"]  = appConfig.motion.spatial_filter;
    doc["motion_night_suppress"]  = appConfig.motion.night_suppress;
    doc["motion_save_sd"] = appConfig.motion.save_to_sd;
    #ifdef INCLUDE_MOTION_DETECT
    doc["motion_detected"]    = isMotionDetected();
    doc["motion_event_count"] = getMotionEventCount();
    #endif

    // Face detection
    doc["face_detect_enabled"]   = appConfig.face_detect.enabled;
    doc["face_detect_two_stage"] = appConfig.face_detect.two_stage;
    doc["face_detect_cooldown"]  = appConfig.face_detect.cooldown_sec;
    doc["face_detect_save_sd"]   = appConfig.face_detect.save_to_sd;
    doc["face_score_threshold"]  = appConfig.face_detect.score_threshold;
    doc["face_nms_threshold"]    = appConfig.face_detect.nms_threshold;
    #if defined(INCLUDE_FACE_DETECT) && defined(INCLUDE_MOTION_DETECT)
    doc["face_detected"]    = isFaceDetected();
    doc["face_event_count"] = getFaceEventCount();
    FaceDetectResult faceRes = getFaceDetectResult();
    doc["face_count"]       = faceRes.face_count;
    doc["face_inference_ms"] = faceRes.inference_ms;
    #endif

    // Person detection (FOMO)
    doc["person_detect_enabled"]    = appConfig.person_detect.enabled;
    doc["person_detect_confidence"] = appConfig.person_detect.confidence_threshold;
    doc["person_detect_temporal"]   = appConfig.person_detect.temporal_frames;
    doc["person_detect_cooldown"]   = appConfig.person_detect.cooldown_sec;
    doc["person_detect_save_sd"]    = appConfig.person_detect.save_to_sd;
    doc["person_confident_threshold"] = appConfig.person_detect.confident_threshold;
    doc["tracker_confirm_hits"]     = appConfig.tracker.confirm_hits;
    doc["tracker_max_misses"]       = appConfig.tracker.max_misses;
    doc["tracker_match_dist"]       = appConfig.tracker.match_dist;
    #ifdef INCLUDE_PERSON_DETECT
    doc["person_detected"]    = isPersonDetected();
    doc["person_event_count"] = getPersonEventCount();
    PersonDetectResult pdRes = getPersonDetectResult();
    doc["person_count"]       = pdRes.person_count;
    doc["person_inference_ms"] = pdRes.inference_ms;
    doc["person_decode_ms"]     = pdRes.decode_ms;
    doc["person_preprocess_ms"] = pdRes.preprocess_ms;
    doc["person_dsp_ms"]        = pdRes.dsp_ms;
    doc["person_infer_ms"]      = pdRes.infer_ms;
    doc["person_decoder"]       = pdRes.dc_decoder ? "dc" : "jpg2rgb565";
    doc["person_decode_fallbacks"] = pdRes.decode_fallbacks;
    addDcFallbackStats(doc, "person_", pdRes.fallback);
    doc["person_track_count"]  = pdRes.track_count;
    doc["person_top_score"]    = pdRes.top_score;
    doc["person_decision"]     = personDecisionToString(pdRes.decision);
    #endif

    // Timelapse
    doc["timelapse_enabled"]  = appConfig.timelapse.enabled;
    doc["timelapse_interval"] = appConfig.timelapse.interval_sec;
    doc["timelapse_save_sd"]  = appConfig.timelapse.save_to_sd;

    // MQTT
    doc["mqtt_enabled"] = appConfig.mqtt.enabled;
    doc["mqtt_server"] = appConfig.mqtt.server;
    doc["mqtt_port"] = appConfig.mqtt.port;
    doc["mqtt_topic_prefix"] = appConfig.mqtt.topic_prefix;
    doc["mqtt_tls_enabled"] = appConfig.mqtt.tls_enabled;
    doc["mqtt_user"] = appConfig.mqtt.user;            // username is not a secret
    doc["mqtt_pass_set"] = appConfig.mqtt.password.length() > 0;
    #ifdef INCLUDE_MQTT
    doc["mqtt_connected"] = isMqttConnected();
    {
        MqttLinkStats ml = mqttGetLinkStats();   // same names as the DFR1154 /status
        doc["mqtt_state"]         = ml.state;
        doc["mqtt_connects"]      = ml.connects;
        doc["mqtt_failures"]      = ml.failures;
        doc["mqtt_link_uptime_s"] = ml.link_uptime_s;
    }
    #endif

    // Telegram
    doc["telegram_enabled"]         = appConfig.telegram.enabled;
    #ifdef INCLUDE_TELEGRAM
    doc["telegram_connected"]       = isTelegramConnected();
    #else
    doc["telegram_connected"]       = false;
    #endif
    doc["telegram_notify_on_motion"] = appConfig.telegram.notify_on_motion;
    doc["telegram_notify_on_face"]   = appConfig.telegram.notify_on_face;
    doc["telegram_notify_on_person"] = appConfig.telegram.notify_on_person;
    doc["telegram_photo_on_motion"]  = appConfig.telegram.photo_on_motion;
    doc["telegram_photo_on_face"]    = appConfig.telegram.photo_on_face;
    doc["telegram_photo_on_person"]  = appConfig.telegram.photo_on_person;
    doc["telegram_cooldown"]         = appConfig.telegram.cooldown_sec;
    doc["telegram_active_start"]     = appConfig.telegram.active_start_hour;
    doc["telegram_active_end"]       = appConfig.telegram.active_end_hour;
    doc["telegram_poll_interval"]    = appConfig.telegram.poll_interval_ms;
    doc["telegram_allowed_user_ids"] = appConfig.telegram.allowed_user_ids;
    // Lets the UI show "token stored" without ever shipping the token itself.
    doc["telegram_token_set"]        = appConfig.telegram.bot_token.length() > 0;
    doc["telegram_chat_id_set"]      = appConfig.telegram.chat_id.length() > 0;

    // LED
    doc["led_enabled"] = appConfig.led_enabled;
    doc["stream_auth"] = appConfig.auth.stream_auth;
    doc["active_fps"] = appConfig.active_fps;
    doc["idle_fps"] = appConfig.idle_fps;
    doc["timezone"] = appConfig.tz;
    {
        // Wall-clock state for the UI and scripts: 0 / "" until NTP has synced.
        time_t now = time(nullptr);
        bool synced = now > (time_t)1704067200;
        doc["time_synced"] = synced;
        doc["epoch"] = synced ? (uint32_t)now : 0;
        if (synced) {
            struct tm lt;
            char buf[24];
            localtime_r(&now, &lt);
            strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
            doc["local_time"] = buf;
        } else {
            doc["local_time"] = "";
        }
    }

    // Compatibility aliases for the DFR1154 v3.12.x embedded GUI and A12 tools.
    doc["uptime_seconds"] = millis() / 1000;
    doc["uptime_days"]    = (millis() / 1000) / 86400;
    doc["uptime_hours"]   = ((millis() / 1000) % 86400) / 3600;   // hour part, as on the DFR1154
    doc["sensor"]         = sensorNameFromPid();
    doc["lens_fov_deg"]   = appConfig.lens_fov_deg;
    doc["lens_ref_fov_deg"] = appConfig.lens_ref_fov_deg;
    doc["max_alloc_heap"] = ESP.getMaxAllocHeap();
    doc["flash_used"] = ESP.getSketchSize();
    doc["flash_usage_pct"] = ESP.getFlashChipSize() > 0
        ? ((float)ESP.getSketchSize() / (float)ESP.getFlashChipSize()) * 100.0f : 0.0f;
    doc["wifi_rssi"] = getRSSI();
    doc["wifi_channel"] = WiFi.channel();
    doc["clients"] = streamClients;
    doc["detection_clients"] = detectionClients;
    doc["stream_fps"] = getCaptureFps();
    doc["chip_temp_c"] = temperatureRead();
    doc["psram_usage_pct"] = ESP.getPsramSize() > 0
        ? ((float)(ESP.getPsramSize() - ESP.getFreePsram()) / (float)ESP.getPsramSize()) * 100.0f : 0.0f;

    doc["motion_detection_enabled"] = appConfig.motion.enabled;
    doc["motion_telegram_photo"] = appConfig.telegram.photo_on_motion;
    doc["motion_telegram_video"] = false;
    doc["motion_telegram_cooldown"] = appConfig.motion.cooldown_sec;
    doc["motion_notify_start_hour"] = appConfig.telegram.active_start_hour;
    doc["motion_notify_end_hour"] = appConfig.telegram.active_end_hour;

    doc["person_detection_enabled"] = appConfig.person_detect.enabled;
    doc["person_telegram_photo"] = appConfig.telegram.photo_on_person;
    doc["person_confidence_threshold"] = appConfig.person_detect.confidence_threshold;
    doc["person_detection_cooldown"] = appConfig.person_detect.cooldown_sec;
    doc["person_recheck_interval"] = appConfig.person_detect.temporal_frames;
    #ifdef INCLUDE_PERSON_DETECT
    doc["person_last_detected"] = pdRes.detected;
    doc["person_last_confidence"] = pdRes.top_score;
    doc["person_last_detections"] = pdRes.raw_detections;
    doc["person_last_inference_ms"] = pdRes.inference_ms;
    doc["person_last_decision"] = personDecisionToString(pdRes.decision);
    #else
    doc["person_last_detected"] = false;
    doc["person_last_confidence"] = 0.0f;
    doc["person_last_detections"] = 0;
    doc["person_last_inference_ms"] = 0;
    doc["person_last_decision"] = "NONE";
    #endif

    float ambient = 0.0f;
    #ifdef INCLUDE_MOTION_DETECT
    MotionDebugInfo mdi = getMotionDebugInfo();
    ambient = mdi.avg_brightness;
    #endif
    doc["ambient_light_lux"] = ambient;
    doc["auto_profile"] = appConfig.camera.auto_profile;
    // With auto_profile on, report the profile actually applied to the sensor;
    // otherwise keep the brightness-derived label (informational only).
    if (appConfig.camera.auto_profile)
        doc["camera_profile"] = cameraNightProfileActive() ? "NIGHT" : "DAY";
    else
        doc["camera_profile"] = ambient < 15.0f ? "NIGHT" : (ambient < 40.0f ? "DUSK" : "DAY");
    doc["ir_led"] = false;
    doc["is_recording"] = false;
    doc["telegram_queue_depth"] = 0;
    doc["telegram_queue_ready"] = true;
    doc["telegram_task_ready"] = true;
    doc["telegram_uploading"] = false;
    doc["telegram_sent"] = 0;
    doc["telegram_fail"] = 0;
    doc["telegram_drops"] = 0;
    doc["telegram_last_poll_code"] = telegramLastPollCode();
    doc["telegram_poll_conflicts"] = telegramPollConflicts();
    doc["telegram_stack_min_free"] = telegramStackMinFree();

    // SD card status
    #ifdef INCLUDE_SD_CARD
    doc["sd_mounted"] = SD.cardType() != CARD_NONE;
    if (SD.cardType() != CARD_NONE) {
        doc["sd_total_mb"] = SD.totalBytes() / (1024 * 1024);
        doc["sd_used_mb"]  = SD.usedBytes() / (1024 * 1024);
        doc["sd_usage_pct"] = sdStoreUsagePercent();
    }
    // Surfaced so a card that stopped accepting writes is visible in the UI rather
    // than looking like "detection just stopped saving anything".
    doc["sd_write_disabled"] = sdStoreDisabled();
    doc["sd_write_failures"] = sdStoreFailureCount();
    #else
    doc["sd_mounted"] = false;
    #endif

    String result;
    serializeJson(doc, result);
    return result;
}

// API: GET /api/tasks - per-task CPU %, core, priority and stack high-water mark.
// Auth like the other diagnostics: task names and stack margins are a map for anyone
// probing for a crash. uxTaskGetSystemState() walks every task list with the
// scheduler suspended; the walk is short for ~20 tasks but not measured here, and the
// JSON build costs more than that. Buffers live on the heap, not the async_tcp stack.
//
// Rate-limited: a call within 1 s of the previous one gets the cached answer. A tight
// poll loop would otherwise suspend the scheduler over and over, and every call
// re-baselines the CPU deltas, so a fast poller would also shrink everyone else's
// measurement window to almost nothing.
static void handleApiTasks(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    static String   cachedOut;
    static int      cachedCode = 200;
    static uint32_t cachedAtMs = 0;
    uint32_t now = millis();
    if (cachedOut.length() == 0 || now - cachedAtMs >= 1000) {
        JsonDocument doc;
        taskStatsToJson(doc);
        cachedOut = "";
        serializeJson(doc, cachedOut);
        cachedCode = doc["error"].is<const char*>() ? 503 : 200;
        cachedAtMs = now;
    }
    request->send(cachedCode, "application/json", cachedOut);
}

// API: GET /api/status
static void handleApiStatus(AsyncWebServerRequest* request) {
    request->send(200, "application/json", buildStatusJson());
}

// API: GET /api/focus[?reset=1]  (alias /focus)
// Starts/keeps alive the on-demand focus worker and returns its latest sample;
// the first call of a session answers valid:false, poll again ~500 ms later.
static void handleApiFocus(AsyncWebServerRequest* request) {
    focusScoreTouch(request->hasParam("reset"));
    FocusScore f = focusScoreGet();
    char body[128];
    snprintf(body, sizeof(body),
             "{\"focus_score\":%.2f,\"peak\":%.2f,\"age_ms\":%lu,\"valid\":%s}",
             f.score, f.peak, (unsigned long)f.age_ms, f.valid ? "true" : "false");
    request->send(200, "application/json", body);
}

// API: GET /api/sensor[?reg=0xNNNN]
// Read-only. Registers are sampled by the capture task (never here, SCCB is not
// ours to touch); this handler only copies the cache. ?reg= queues a one-shot read
// that the capture task services on its next frame. The handler cannot wait for it
// without blocking the async server, so it answers at once with the last cached
// one-shot result and "reg_pending":true; poll again to get the fresh value.
static void handleApiSensor(AsyncWebServerRequest* request) {
    bool wantReg = request->hasParam("reg");
    if (wantReg) {
        if (!requireAuth(request)) return;
        String arg = request->getParam("reg")->value();
        char* end = nullptr;
        unsigned long r = strtoul(arg.c_str(), &end, 16);  // accepts "0x" prefix
        if (arg.length() == 0 || arg.length() > 6 || *end != '\0' || r > 0xFFFF) {
            request->send(400, "application/json",
                          "{\"success\":false,\"message\":\"reg must be hex 0x0000-0xFFFF\"}");
            return;
        }
        cameraSensorViewRequestReg((uint16_t)r);
    }

    SensorView v;
    if (!cameraSensorViewGet(&v)) {
        request->send(503, "application/json",
                      "{\"success\":false,\"message\":\"no sensor sample yet\"}");
        return;
    }
    char b[8];
    JsonDocument doc;
    doc["frame"] = v.frame;
    doc["semantics_verified"] = false;
    JsonObject id = doc["id"].to<JsonObject>();
    snprintf(b, sizeof b, "0x%04X", v.pid);  id["pid"]  = String(b);
    snprintf(b, sizeof b, "0x%02X", v.ver);  id["ver"]  = String(b);
    snprintf(b, sizeof b, "0x%02X", v.midh); id["midh"] = String(b);
    snprintf(b, sizeof b, "0x%02X", v.midl); id["midl"] = String(b);
    JsonObject regs = doc["regs"].to<JsonObject>();
    for (int i = 0; i < SENSOR_VIEW_REGS; i++) {
        char k[8];
        snprintf(k, sizeof k, "0x%04X", cameraSensorViewRegAddr(i));
        if (v.regs[i] == 0xFFFF) { regs[k] = nullptr; }
        else { snprintf(b, sizeof b, "0x%02X", v.regs[i]); regs[k] = String(b); }
    }
    if (wantReg || v.custom_set) {
        JsonObject c = doc["reg"].to<JsonObject>();
        snprintf(b, sizeof b, "0x%04X", v.custom_reg);
        c["addr"] = String(b);
        if (v.custom_set && v.custom_val != 0xFFFF) {
            snprintf(b, sizeof b, "0x%02X", v.custom_val); c["value"] = String(b);
        } else { c["value"] = nullptr; }
        c["frame"] = v.custom_frame;
        c["reg_pending"] = cameraSensorViewOneShotPending();
    }
    String out;
    serializeJson(doc, out);
    request->send(200, "application/json", out);
}

// Largest JSON body we accept on a POST. The settings payload is a couple of kB;
// the cap exists because `total` comes straight from a client-supplied
// Content-Length, and malloc'ing that unbounded is a one-request OOM.
#define MAX_JSON_BODY 16384

// Accumulate a chunked request body into request->_tempObject.
// Returns 1 when the body is complete, 0 when more chunks are pending, and -1 on
// error (a response has already been sent in that case).
static int accumulateJsonBody(AsyncWebServerRequest* request, uint8_t* data,
                              size_t len, size_t index, size_t total) {
    // A later chunk of a request already answered at index 0 (auth/CSRF reject, 413,
    // OOM) has no buffer; stay silent instead of sending a second (500) response.
    if (index > 0 && !request->_tempObject) return -1;
    if (index == 0) {
        if (request->_tempObject) { free(request->_tempObject); request->_tempObject = NULL; }
        if (total == 0 || total > MAX_JSON_BODY) {
            request->send(413, "application/json", "{\"success\":false,\"message\":\"Body too large\"}");
            return -1;
        }
        request->_tempObject = malloc(total);
    }
    if (!request->_tempObject) {
        request->send(500, "application/json", "{\"success\":false,\"message\":\"OOM\"}");
        return -1;
    }
    if (index + len > total) {  // client contradicting its own Content-Length
        request->send(400, "application/json", "{\"success\":false,\"message\":\"Bad body length\"}");
        return -1;
    }
    memcpy((uint8_t*)request->_tempObject + index, data, len);
    return (index + len == total) ? 1 : 0;
}

// Auth + CSRF only on the first chunk of a body: the body callback runs once per TCP
// chunk, so checking every time produced several responses for one request.
static bool bodyPreamble(AsyncWebServerRequest* request, size_t index) {
    if (index != 0) return true;
    if (!requireAuth(request)) return false;
    if (!requireCsrf(request)) return false;
    return true;
}

// onRequest handler for body routes: a POST with an empty body never reaches the body
// callback, so nothing used to answer it and the client hung until timeout.
static void emptyBodyReply(AsyncWebServerRequest* request) {
    if (request->getResponse()) return;   // body callback already answered
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    request->send(400, "application/json", "{\"success\":false,\"message\":\"Empty body\"}");
}

// API: POST /api/settings - apply camera and app settings
static void handleApiSettings(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
    if (!bodyPreamble(request, index)) return;

    // AsyncWebServer calls this per TCP chunk; the settings payload exceeds one MTU.
    if (accumulateJsonBody(request, data, len, index, total) != 1) return;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, (const uint8_t*)request->_tempObject, total);
    // _tempObject is auto-freed by AsyncWebServer when the request ends; don't double free.

    if (err) {
        request->send(400, "application/json", "{\"success\":false,\"message\":\"Invalid JSON\"}");
        return;
    }

    bool needCameraApply = false;
    bool needSave = false;

    // Keys present in the body but not applied (unknown name or wrong type) are
    // reported back in `ignored`; `ok` records every key a branch below accepted.
    JsonDocument appliedKeys;
    bool secretsOk = true;   // false if any NVS write failed: must not be reported as success
    bool authChanged = false;
    auto ok = [&appliedKeys](const char* key, bool match) {
        if (match) appliedKeys[key] = true;
        return match;
    };

    // Camera settings. Everything numeric is clamped to the range the sensor driver
    // and the detection buffers actually accept — these values arrive from the
    // network and used to be written through to the driver unchecked.
    int prevFrameSize = appConfig.camera.frame_size;
    // Remember the lens-dependent trio so an unchanged resend of the whole form
    // does not drop the "active lens profile" marker.
    const int  prevLensFov = appConfig.lens_fov_deg;
    const bool prevLenc    = appConfig.camera.lenc;
    const int  prevSharp   = appConfig.camera.sharpness;
    if (ok("frame_size", doc["frame_size"].is<int>()))   { appConfig.camera.frame_size   = clampInt(doc["frame_size"], API_FRAMESIZE_QVGA, API_FRAMESIZE_QXGA); needCameraApply = true; }
    if (ok("jpeg_quality", doc["jpeg_quality"].is<int>())) { appConfig.camera.jpeg_quality = clampInt(doc["jpeg_quality"], 4, 63);  needCameraApply = true; }
    if (ok("vflip", doc["vflip"].is<bool>()))       { appConfig.camera.vflip        = doc["vflip"];         needCameraApply = true; }
    if (ok("hmirror", doc["hmirror"].is<bool>()))     { appConfig.camera.hmirror      = doc["hmirror"];       needCameraApply = true; }
    if (ok("brightness", doc["brightness"].is<int>()))   { appConfig.camera.brightness   = clampInt(doc["brightness"], -2, 2);    needCameraApply = true; }
    if (ok("contrast", doc["contrast"].is<int>()))     { appConfig.camera.contrast     = clampInt(doc["contrast"], -2, 2);      needCameraApply = true; }
    if (ok("saturation", doc["saturation"].is<int>()))   { appConfig.camera.saturation   = clampInt(doc["saturation"], -2, 2);    needCameraApply = true; }
    if (ok("sharpness", doc["sharpness"].is<int>()))    { appConfig.camera.sharpness    = clampInt(doc["sharpness"], -3, 3);     needCameraApply = true; }
    if (ok("denoise", doc["denoise"].is<int>()))      { appConfig.camera.denoise      = clampInt(doc["denoise"], 0, 8);        needCameraApply = true; }
    if (ok("ae_level", doc["ae_level"].is<int>()))     { appConfig.camera.ae_level     = clampInt(doc["ae_level"], -2, 2);      needCameraApply = true; }
    if (ok("ae_metering", doc["ae_metering"].is<int>())) { appConfig.camera.ae_metering = clampInt(doc["ae_metering"], 0, 3);   needCameraApply = true; }
    if (ok("aec_value", doc["aec_value"].is<int>()))    { appConfig.camera.aec_value    = clampInt(doc["aec_value"], 0, 1200);   needCameraApply = true; }
    if (ok("agc_gain", doc["agc_gain"].is<int>()))     { appConfig.camera.agc_gain     = clampInt(doc["agc_gain"], 0, 30);      needCameraApply = true; }
    if (ok("gainceiling", doc["gainceiling"].is<int>()))  { appConfig.camera.gainceiling  = clampInt(doc["gainceiling"], 0, 6);    needCameraApply = true; }
    if (ok("wb_mode", doc["wb_mode"].is<int>()))      { appConfig.camera.wb_mode      = clampInt(doc["wb_mode"], 0, 4);        needCameraApply = true; }
    if (ok("aec2", doc["aec2"].is<bool>()))            { appConfig.camera.aec2         = doc["aec2"];          needCameraApply = true; }
    if (ok("aec", doc["aec"].is<bool>()))         { appConfig.camera.aec          = doc["aec"];           needCameraApply = true; }
    if (ok("auto_profile", doc["auto_profile"].is<bool>())) { appConfig.camera.auto_profile = doc["auto_profile"]; needCameraApply = true; }
    if (ok("agc", doc["agc"].is<bool>()))         { appConfig.camera.agc          = doc["agc"];           needCameraApply = true; }
    if (ok("awb", doc["awb"].is<bool>()))         { appConfig.camera.awb          = doc["awb"];           needCameraApply = true; }
    if (ok("bpc", doc["bpc"].is<bool>()))         { appConfig.camera.bpc          = doc["bpc"];           needCameraApply = true; }
    if (ok("wpc", doc["wpc"].is<bool>()))         { appConfig.camera.wpc          = doc["wpc"];           needCameraApply = true; }
    if (ok("raw_gma", doc["raw_gma"].is<bool>()))     { appConfig.camera.raw_gma     = doc["raw_gma"];       needCameraApply = true; }
    if (ok("lenc", doc["lenc"].is<bool>()))        { appConfig.camera.lenc         = doc["lenc"];          needCameraApply = true; }

    // Motion settings
    if (ok("motion_enabled", doc["motion_enabled"].is<bool>()))          { appConfig.motion.enabled          = doc["motion_enabled"];          needSave = true; }
    if (ok("motion_detection_enabled", doc["motion_detection_enabled"].is<bool>())) { appConfig.motion.enabled         = doc["motion_detection_enabled"]; needSave = true; }
    if (ok("motion_threshold", doc["motion_threshold"].is<int>()))         { appConfig.motion.threshold        = clampInt(doc["motion_threshold"], 5, 80);        needSave = true; }
    if (ok("motion_cooldown", doc["motion_cooldown"].is<int>()))          { appConfig.motion.cooldown_sec     = clampInt(doc["motion_cooldown"], 0, 3600);       needSave = true; }
    if (ok("motion_telegram_cooldown", doc["motion_telegram_cooldown"].is<int>())) { appConfig.motion.cooldown_sec     = clampInt(doc["motion_telegram_cooldown"], 0, 3600); needSave = true; }
    if (ok("motion_min_area", doc["motion_min_area"].is<int>()))          { appConfig.motion.min_area_pct     = clampInt(doc["motion_min_area"], 1, 100);        needSave = true; }
    // Upper reject: above this share of changed blocks the frame is treated as a
    // global lighting change. 100 effectively disables the reject; the old code
    // clamped to the 50 % default, so the value could never be raised at all.
    if (ok("motion_max_area", doc["motion_max_area"].is<int>()))          { appConfig.motion.max_area_pct     = clampInt(doc["motion_max_area"], 10, 100);       needSave = true; }
    if (ok("motion_temporal_filter", doc["motion_temporal_filter"].is<bool>()))  { appConfig.motion.temporal_filter  = doc["motion_temporal_filter"];  needSave = true; }
    if (ok("motion_spatial_filter", doc["motion_spatial_filter"].is<bool>()))   { appConfig.motion.spatial_filter   = doc["motion_spatial_filter"];   needSave = true; }
    if (ok("motion_night_suppress", doc["motion_night_suppress"].is<bool>()))   { appConfig.motion.night_suppress   = doc["motion_night_suppress"];   needSave = true; }
    if (ok("motion_save_sd", doc["motion_save_sd"].is<bool>()))          { appConfig.motion.save_to_sd       = doc["motion_save_sd"];          needSave = true; }
    // Expert knobs: persisted since day one but previously only reachable by hand-
    // editing /config.json.
    if (ok("motion_ema_alpha_day", doc["motion_ema_alpha_day"].is<float>()))   { appConfig.motion.ema_alpha_day    = clampFloat(doc["motion_ema_alpha_day"], 0.50f, 0.999f);   needSave = true; }
    if (ok("motion_ema_alpha_night", doc["motion_ema_alpha_night"].is<float>())) { appConfig.motion.ema_alpha_night  = clampFloat(doc["motion_ema_alpha_night"], 0.50f, 0.999f); needSave = true; }
    if (ok("motion_training_frames", doc["motion_training_frames"].is<int>()))   { appConfig.motion.training_frames  = clampInt(doc["motion_training_frames"], 1, 120);  needSave = true; }
    if (ok("motion_agc_gain_factor", doc["motion_agc_gain_factor"].is<float>())) { appConfig.motion.agc_gain_factor  = clampFloat(doc["motion_agc_gain_factor"], 0.0f, 4.0f); needSave = true; }
    if (ok("motion_brightness_min", doc["motion_brightness_min"].is<int>()))    { appConfig.motion.brightness_min   = clampInt(doc["motion_brightness_min"], 0, 128);   needSave = true; }

    // Face detection settings
    if (ok("face_detect_enabled", doc["face_detect_enabled"].is<bool>()))     { appConfig.face_detect.enabled         = doc["face_detect_enabled"];     needSave = true; }
    if (ok("face_detect_two_stage", doc["face_detect_two_stage"].is<bool>()))   { appConfig.face_detect.two_stage       = doc["face_detect_two_stage"];   needSave = true; }
    if (ok("face_detect_cooldown", doc["face_detect_cooldown"].is<int>()))     { appConfig.face_detect.cooldown_sec    = clampInt(doc["face_detect_cooldown"], 0, 3600); needSave = true; }
    if (ok("face_detect_save_sd", doc["face_detect_save_sd"].is<bool>()))     { appConfig.face_detect.save_to_sd      = doc["face_detect_save_sd"];     needSave = true; }
    if (ok("face_score_threshold", doc["face_score_threshold"].is<float>()))   { appConfig.face_detect.score_threshold = clampFloat(doc["face_score_threshold"], 0.05f, 0.99f); needSave = true; }
    if (ok("face_nms_threshold", doc["face_nms_threshold"].is<float>()))     { appConfig.face_detect.nms_threshold   = clampFloat(doc["face_nms_threshold"], 0.05f, 0.99f);   needSave = true; }

    // Person detection
    if (ok("person_detect_enabled", doc["person_detect_enabled"].is<bool>()))       { appConfig.person_detect.enabled              = doc["person_detect_enabled"];       needSave = true; }
    if (ok("person_detection_enabled", doc["person_detection_enabled"].is<bool>()))    { appConfig.person_detect.enabled              = doc["person_detection_enabled"];    needSave = true; }
    if (ok("person_detect_confidence", doc["person_detect_confidence"].is<float>()))   { appConfig.person_detect.confidence_threshold  = clampFloat(doc["person_detect_confidence"], 0.05f, 0.99f);   needSave = true; }
    if (ok("person_confidence_threshold", doc["person_confidence_threshold"].is<float>())) { appConfig.person_detect.confidence_threshold = clampFloat(doc["person_confidence_threshold"], 0.05f, 0.99f); needSave = true; }
    if (ok("person_confident_threshold", doc["person_confident_threshold"].is<float>())) { appConfig.person_detect.confident_threshold   = clampFloat(doc["person_confident_threshold"], 0.05f, 1.0f);  needSave = true; }
    if (ok("person_detect_temporal", doc["person_detect_temporal"].is<int>()))       { appConfig.person_detect.temporal_frames       = clampInt(doc["person_detect_temporal"], 1, 10);   needSave = true; }
    if (ok("person_recheck_interval", doc["person_recheck_interval"].is<int>()))      { appConfig.person_detect.temporal_frames       = clampInt(doc["person_recheck_interval"], 1, 10);  needSave = true; }
    if (ok("person_detect_cooldown", doc["person_detect_cooldown"].is<int>()))       { appConfig.person_detect.cooldown_sec          = clampInt(doc["person_detect_cooldown"], 0, 3600); needSave = true; }
    if (ok("person_detection_cooldown", doc["person_detection_cooldown"].is<int>()))    { appConfig.person_detect.cooldown_sec          = clampInt(doc["person_detection_cooldown"], 0, 3600); needSave = true; }
    if (ok("person_detect_save_sd", doc["person_detect_save_sd"].is<bool>()))       { appConfig.person_detect.save_to_sd            = doc["person_detect_save_sd"];       needSave = true; }

    // Tracker (person detection track lifecycle)
    if (ok("tracker_confirm_hits", doc["tracker_confirm_hits"].is<int>())) { appConfig.tracker.confirm_hits = clampInt(doc["tracker_confirm_hits"], 1, 10);  needSave = true; }
    if (ok("tracker_max_misses", doc["tracker_max_misses"].is<int>()))   { appConfig.tracker.max_misses   = clampInt(doc["tracker_max_misses"], 1, 30);    needSave = true; }
    if (ok("tracker_match_dist", doc["tracker_match_dist"].is<int>()))   { appConfig.tracker.match_dist   = clampInt(doc["tracker_match_dist"], 5, 200);   needSave = true; }

    // Timelapse
    if (ok("timelapse_enabled", doc["timelapse_enabled"].is<bool>())) { appConfig.timelapse.enabled      = doc["timelapse_enabled"];  needSave = true; }
    if (ok("timelapse_interval", doc["timelapse_interval"].is<int>())) { appConfig.timelapse.interval_sec = clampInt(doc["timelapse_interval"], 1, 86400); needSave = true; }
    if (ok("timelapse_save_sd", doc["timelapse_save_sd"].is<bool>())) { appConfig.timelapse.save_to_sd   = doc["timelapse_save_sd"];  needSave = true; }

    // MQTT
    if (ok("mqtt_enabled", doc["mqtt_enabled"].is<bool>()))        { appConfig.mqtt.enabled      = doc["mqtt_enabled"];      needSave = true; }
    // Same "empty = unchanged" rule: a blank field on the settings page must not
    // silently disconnect the broker.
    if (ok("mqtt_server", doc["mqtt_server"].is<const char*>())) {
        String srv = doc["mqtt_server"].as<String>();
        if (srv.length() > 0) { appConfig.mqtt.server = srv; needSave = true; }
    }
    if (ok("mqtt_port", doc["mqtt_port"].is<int>()))             { appConfig.mqtt.port         = clampInt(doc["mqtt_port"], 1, 65535); needSave = true; }
    if (ok("mqtt_topic_prefix", doc["mqtt_topic_prefix"].is<const char*>())) {
        String tp = doc["mqtt_topic_prefix"].as<String>();
        // 1..32 chars of [A-Za-z0-9_/-]: no wildcards, spaces or control characters in topics.
        bool valid = tp.length() >= 1 && tp.length() <= 32;
        for (size_t i = 0; valid && i < tp.length(); i++) {
            char c = tp[i];
            valid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '/';
        }
        if (valid) { appConfig.mqtt.topic_prefix = tp; needSave = true; }
        else appliedKeys.remove("mqtt_topic_prefix");   // rejected -> shows up in `ignored`
    }
    if (ok("mqtt_tls_enabled", doc["mqtt_tls_enabled"].is<bool>()))     { appConfig.mqtt.tls_enabled  = doc["mqtt_tls_enabled"];  needSave = true; }
    // Broker credentials live in encrypted NVS like the other secrets; without
    // these keys an authenticated broker was simply unusable from the UI.
    if (ok("mqtt_user", doc["mqtt_user"].is<const char*>())) {
        String u = doc["mqtt_user"].as<String>();
        if (u.length() > 0) { appConfig.mqtt.user = u; if (!saveSecretsToNVSChecked()) secretsOk = false; }
    }
    if (ok("mqtt_pass", doc["mqtt_pass"].is<const char*>())) {
        String p = doc["mqtt_pass"].as<String>();
        if (p.length() > 0) { appConfig.mqtt.password = p; if (!saveSecretsToNVSChecked()) secretsOk = false; }
    }

    // Network identity
    if (ok("hostname", doc["hostname"].is<const char*>())) {
        String h = doc["hostname"].as<String>();
        h.toLowerCase();
        // DNS label subset [a-z0-9-], 1..32: the value ends up in mDNS and MQTT topics.
        bool valid = h.length() >= 1 && h.length() <= 32;
        for (size_t i = 0; valid && i < h.length(); i++) {
            char c = h[i];
            valid = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
        }
        if (valid) { appConfig.wifi.hostname = h; needSave = true; }
        else appliedKeys.remove("hostname");   // rejected -> shows up in `ignored`
    }

    // Timezone (POSIX TZ string). Empty = unchanged, like the other text fields the
    // settings page always posts.
    bool tzChanged = false;
    if (ok("timezone", doc["timezone"].is<const char*>())) {
        String tz = doc["timezone"].as<String>();
        tz.trim();
        if (tz.length() == 0) {
            // keep current
        } else if (timezoneValid(tz)) {
            if (tz != appConfig.tz) { appConfig.tz = tz; tzChanged = true; needSave = true; }
        } else {
            appliedKeys.remove("timezone");   // rejected -> shows up in `ignored`
        }
    }

    // Telegram command allow-list. Unlike the secret fields an empty string is applied
    // (clears the restriction); an invalid list is rejected and shows up in `ignored`.
    if (ok("telegram_allowed_user_ids", doc["telegram_allowed_user_ids"].is<const char*>())) {
        String ids = doc["telegram_allowed_user_ids"].as<String>();
        ids.trim();
        if (telegramUserIdsValid(ids)) {
            if (ids != appConfig.telegram.allowed_user_ids) { appConfig.telegram.allowed_user_ids = ids; needSave = true; }
        } else {
            appliedKeys.remove("telegram_allowed_user_ids");
        }
    }

    // Telegram
    if (ok("telegram_enabled", doc["telegram_enabled"].is<bool>()))           { appConfig.telegram.enabled           = doc["telegram_enabled"];           needSave = true; }
    if (ok("telegram_notify_on_motion", doc["telegram_notify_on_motion"].is<bool>()))  { appConfig.telegram.notify_on_motion  = doc["telegram_notify_on_motion"];  needSave = true; }
    if (ok("telegram_notify_on_face", doc["telegram_notify_on_face"].is<bool>()))    { appConfig.telegram.notify_on_face    = doc["telegram_notify_on_face"];    needSave = true; }
    if (ok("telegram_photo_on_motion", doc["telegram_photo_on_motion"].is<bool>()))   { appConfig.telegram.photo_on_motion   = doc["telegram_photo_on_motion"];   needSave = true; }
    if (ok("motion_telegram_photo", doc["motion_telegram_photo"].is<bool>()))      { appConfig.telegram.photo_on_motion   = doc["motion_telegram_photo"];      needSave = true; }
    if (ok("telegram_photo_on_face", doc["telegram_photo_on_face"].is<bool>()))     { appConfig.telegram.photo_on_face     = doc["telegram_photo_on_face"];     needSave = true; }
    if (ok("telegram_notify_on_person", doc["telegram_notify_on_person"].is<bool>()))  { appConfig.telegram.notify_on_person  = doc["telegram_notify_on_person"];  needSave = true; }
    if (ok("telegram_photo_on_person", doc["telegram_photo_on_person"].is<bool>()))   { appConfig.telegram.photo_on_person   = doc["telegram_photo_on_person"];   needSave = true; }
    if (ok("person_telegram_photo", doc["person_telegram_photo"].is<bool>()))      { appConfig.telegram.photo_on_person   = doc["person_telegram_photo"];      needSave = true; }
    if (ok("telegram_cooldown", doc["telegram_cooldown"].is<int>()))           { appConfig.telegram.cooldown_sec      = doc["telegram_cooldown"];          needSave = true; }
    if (ok("telegram_active_start", doc["telegram_active_start"].is<int>()))       { appConfig.telegram.active_start_hour = doc["telegram_active_start"];      needSave = true; }
    if (ok("telegram_active_end", doc["telegram_active_end"].is<int>()))         { appConfig.telegram.active_end_hour   = doc["telegram_active_end"];        needSave = true; }
    if (ok("motion_notify_start_hour", doc["motion_notify_start_hour"].is<int>()))    { appConfig.telegram.active_start_hour = doc["motion_notify_start_hour"];   needSave = true; }
    if (ok("motion_notify_end_hour", doc["motion_notify_end_hour"].is<int>()))      { appConfig.telegram.active_end_hour   = doc["motion_notify_end_hour"];     needSave = true; }
    if (ok("telegram_poll_interval", doc["telegram_poll_interval"].is<int>()))      { appConfig.telegram.poll_interval_ms  = doc["telegram_poll_interval"];     needSave = true; }
    // Secrets follow the same "empty means leave unchanged" rule as http_pass.
    // The settings page posts every field on every save, so treating "" as a value
    // wiped the bot token and chat id whenever anyone touched an unrelated slider.
    // Clearing is done through POST /api/secrets/clear?target=telegram.
    if (ok("telegram_bot_token", doc["telegram_bot_token"].is<const char*>()))  {
        String t = doc["telegram_bot_token"].as<String>();
        if (t.length() > 0) {
            appConfig.telegram.bot_token = t;
            if (!saveSecretsToNVSChecked()) secretsOk = false;
        }
    }
    if (ok("telegram_chat_id", doc["telegram_chat_id"].is<const char*>()))    {
        String c = doc["telegram_chat_id"].as<String>();
        if (c.length() > 0) {
            appConfig.telegram.chat_id = c;
            if (!saveSecretsToNVSChecked()) secretsOk = false;
        }
    }

    // Auth (HTTP user/password). Password change persists to NVS immediately.
    if (ok("http_user", doc["http_user"].is<const char*>())) {
        String u = doc["http_user"].as<String>();
        if (u.length() > 0 && httpUserValid(u)) {
            appConfig.auth.http_user = u;
            needSave = true;
            authChanged = true;
        } else if (u.length() > 0) {
            appliedKeys.remove("http_user");   // too long, ':' or control char: reported in `ignored`
        }
    }
    if (ok("http_pass", doc["http_pass"].is<const char*>())) {
        String p = doc["http_pass"].as<String>();
        // Empty field = leave unchanged. Minimum 4 chars to prevent trivial passwords.
        if (p.length() >= 4 && p.length() <= 64) {
            appConfig.auth.http_pass = p;
            if (!saveSecretsToNVSChecked()) secretsOk = false;
            authChanged = true;
        } else if (p.length() > 0) {
            appliedKeys.remove("http_pass");   // too short/long: reported in `ignored`
        }
    }

    if (ok("lens_fov_deg", doc["lens_fov_deg"].is<int>())) { appConfig.lens_fov_deg = clampInt(doc["lens_fov_deg"], 0, 220); needSave = true; }
    if (ok("lens_ref_fov_deg", doc["lens_ref_fov_deg"].is<int>())) { appConfig.lens_ref_fov_deg = clampInt(doc["lens_ref_fov_deg"], 0, 220); needSave = true; }

    // LED
    if (ok("stream_auth", doc["stream_auth"].is<bool>())) { appConfig.auth.stream_auth = doc["stream_auth"]; needSave = true; }
    if (ok("led_enabled", doc["led_enabled"].is<bool>())) { appConfig.led_enabled = doc["led_enabled"]; needSave = true; }

    // Frame rates
    if (ok("idle_fps", doc["idle_fps"].is<int>()))   { appConfig.idle_fps   = doc["idle_fps"];   needSave = true; }
    if (ok("active_fps", doc["active_fps"].is<int>())) { appConfig.active_fps = doc["active_fps"]; needSave = true; }

    // One shared clamp (same function the config.json loader uses) covers the
    // telegram cooldown/hours/poll interval and the fps values assigned above.
    sanitizeConfig();
    if (authChanged) applyOtaAuth();
    if (tzChanged) applyTimezone();

    if (appConfig.lens_fov_deg != prevLensFov || appConfig.camera.lenc != prevLenc ||
        appConfig.camera.sharpness != prevSharp) {
        lensProfileClearActive();
    }

    // Sensor writes are handed to the capture task instead of being done here — the
    // async server task must not touch SCCB while a frame grab is in flight.
    bool frameSizeChanged = (appConfig.camera.frame_size != prevFrameSize);
    if (needCameraApply) {
        if (frameSizeChanged) {
            // New resolution needs the driver's DMA buffers rebuilt; the main loop
            // performs the reinit, where stopping the capture task is safe.
            cameraRequestReinit();
        } else {
            cameraRequestSettingsApply();
        }
        needSave = true;
    }

    bool saved = true;
    if (needSave) {
        saved = saveConfig();
    }

    if (!secretsOk || !saved) {
        // Previously the UI got success even when flash/NVS refused the write.
        request->send(500, "application/json",
                      secretsOk ? "{\"success\":false,\"message\":\"Settings applied but could not be saved\"}"
                                : "{\"success\":false,\"message\":\"Failed to store credentials\"}");
        ws.textAll(buildStatusJson());
        return;
    }

    JsonDocument resp;
    resp["success"] = true;
    resp["message"] = frameSizeChanged ? "Settings applied, camera restarting" : "Settings applied";
    if (frameSizeChanged) resp["camera_restart"] = true;
    JsonArray ignored = resp["ignored"].to<JsonArray>();
    for (JsonPair kv : doc.as<JsonObject>()) {
        if (!appliedKeys[kv.key()].is<bool>()) ignored.add(kv.key().c_str());
    }
    String respOut;
    serializeJson(resp, respOut);
    request->send(200, "application/json", respOut);

    // Notify WebSocket clients
    ws.textAll(buildStatusJson());
}

// API: GET /api/config/backup - the persisted configuration as a config.json download.
// Built from appConfig with the same writer saveConfig() uses, so it matches the file
// even when the file does not exist yet (defaults). It never contains secrets: the
// admin password, Telegram token/chat id, MQTT and Wi-Fi credentials are stored
// encrypted in NVS and are not part of config.json. Zones, ROI mask and lens profiles
// have their own files and are not included either.
// Why it exists: a LittleFS (web UI) OTA overwrites config.json with defaults, and
// re-entering every setting by hand afterwards was the error-prone part.
static void handleApiConfigBackup(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    JsonDocument doc;
    configToJson(doc);
    String out;
    serializeJsonPretty(doc, out);
    AsyncWebServerResponse* resp = request->beginResponse(200, "application/json", out);
    String fname = "attachment; filename=\"" + appConfig.wifi.hostname + "-config.json\"";
    resp->addHeader("Content-Disposition", fname);
    request->send(resp);
}

// API: POST /api/config/restore - apply a config.json (backup) and save it.
// Parsed by the same code that loads config.json at boot, clamped by the same
// sanitizeConfig() /api/settings uses, then the /api/settings side effects follow
// (camera apply or reinit, OTA credentials, timezone, save, WebSocket push).
// Auth + CSRF like every other POST. Secrets are not touched, and neither are
// auth.user, wifi.hostname and mqtt.topic_prefix (lockout / A12 pairing, see
// applyConfigDoc); the response lists them in `skipped` so nobody expects otherwise.
static void handleApiConfigRestore(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
    if (!bodyPreamble(request, index)) return;
    if (accumulateJsonBody(request, data, len, index, total) != 1) return;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, (const uint8_t*)request->_tempObject, total);
    if (err) {
        request->send(400, "application/json", "{\"success\":false,\"message\":\"Invalid JSON\"}");
        return;
    }

    const int  prevFrameSize = appConfig.camera.frame_size;
    const int  prevLensFov   = appConfig.lens_fov_deg;
    const bool prevLenc      = appConfig.camera.lenc;
    const int  prevSharp     = appConfig.camera.sharpness;

    if (!configFromJson(doc)) {
        request->send(400, "application/json",
                      "{\"success\":false,\"message\":\"Not a CamS3 config backup\"}");
        return;
    }

    applyOtaAuth();
    applyTimezone();
    if (appConfig.lens_fov_deg != prevLensFov || appConfig.camera.lenc != prevLenc ||
        appConfig.camera.sharpness != prevSharp) {
        lensProfileClearActive();
    }
    // Sensor writes go through the capture task, exactly as in /api/settings.
    bool frameSizeChanged = (appConfig.camera.frame_size != prevFrameSize);
    if (frameSizeChanged) cameraRequestReinit();
    else cameraRequestSettingsApply();

    if (!saveConfig()) {
        request->send(500, "application/json",
                      "{\"success\":false,\"message\":\"Configuration applied but could not be saved\"}");
        ws.textAll(buildStatusJson());
        return;
    }
    JsonDocument resp;
    resp["success"] = true;
    resp["message"] = frameSizeChanged ? "Configuration restored, camera restarting"
                                       : "Configuration restored";
    if (frameSizeChanged) resp["camera_restart"] = true;
    JsonArray skipped = resp["skipped"].to<JsonArray>();
    skipped.add("auth.user");
    skipped.add("wifi.hostname");
    skipped.add("mqtt.topic_prefix");
    String respOut;
    serializeJson(resp, respOut);
    request->send(200, "application/json", respOut);
    ws.textAll(buildStatusJson());
}

// API: GET /api/snapshot - returns JPEG
static void handleApiSnapshot(AsyncWebServerRequest* request) {
    const uint8_t* buf = NULL;
    size_t len = 0;

    int rh = ringBufferGetLatest(&buf, &len);
    if (rh >= 0) {
        // Copy data because ring buffer must be released before async send completes.
        // PSRAM, not the internal heap: a UXGA JPEG is ~100-250 kB and taking that
        // out of DRAM starved the async server / TLS handshakes (and simply failed
        // once the heap was fragmented).
        uint8_t* copy = (uint8_t*)ps_malloc(len);
        if (copy) {
            memcpy(copy, buf, len);
            ringBufferRelease(rh);

            // Track whether the lambda's free ran. If the client disconnects mid-transfer
            // the lambda is never called to completion; onDisconnect guarantees cleanup.
            struct SnapCtx { uint8_t* buf; size_t len; bool freed; };
            SnapCtx* ctx = new SnapCtx{copy, len, false};

            AsyncWebServerResponse* response = request->beginResponse(
                "image/jpeg", len,
                [ctx](uint8_t* buffer, size_t maxLen, size_t index) -> size_t {
                    size_t remaining = ctx->len - index;
                    size_t toSend = min(remaining, maxLen);
                    memcpy(buffer, ctx->buf + index, toSend);
                    if (index + toSend >= ctx->len && !ctx->freed) {
                        free(ctx->buf);
                        ctx->freed = true;
                    }
                    return toSend;
                }
            );
            response->addHeader("Content-Disposition", "inline; filename=snapshot.jpg");
            response->addHeader("Cache-Control", "no-cache");
            request->onDisconnect([ctx]() {
                if (!ctx->freed && ctx->buf) free(ctx->buf);
                delete ctx;
            });
            request->send(response);
        } else {
            ringBufferRelease(rh);
            request->send(503, "application/json", "{\"error\":\"Memory allocation failed\"}");
        }
    } else {
        request->send(503, "application/json", "{\"error\":\"No frame available\"}");
    }
}

// API: POST /api/wifi - connect to network
static void handleApiWifi(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
    if (!bodyPreamble(request, index)) return;

    if (accumulateJsonBody(request, data, len, index, total) != 1) return;

    JsonDocument doc;
    if (deserializeJson(doc, (const uint8_t*)request->_tempObject, total)) {
        request->send(400, "application/json", "{\"success\":false,\"message\":\"Invalid JSON\"}");
        return;
    }

    String ssid = doc["ssid"] | "";
    String pass = doc["password"] | "";

    if (ssid.length() == 0) {
        request->send(400, "application/json", "{\"success\":false,\"message\":\"SSID required\"}");
        return;
    }

    request->send(200, "application/json", "{\"success\":true,\"message\":\"Connecting...\"}");

    // Defer the blocking WiFi connect to main loop — never block async handler.
    wifiRequestConnect(ssid, pass);
}

// Helper: schedule a reboot from a throwaway FreeRTOS task (keeps async handler responsive).
// The delay travels in the task parameter: the reply has to leave before the restart.
static void scheduleRebootTask(void* arg) {
    vTaskDelay(pdMS_TO_TICKS((uint32_t)(uintptr_t)arg));
    ESP.restart();
}
static void scheduleReboot(uint32_t delayMs = 500) {
    xTaskCreate(scheduleRebootTask, "reboot", 2048, (void*)(uintptr_t)delayMs, 1, NULL);
}

// API: GET /api/wifi/scan
static void handleApiWifiScan(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    // Never scans here: the main loop does, and the client polls until it is done.
    String json;
    int code = wifiScanPoll(json);
    if (code == 200)      request->send(200, "application/json", json);
    else if (code == 202) request->send(202, "application/json", "{\"scanning\":true}");
    else                  request->send(500, "application/json", "{\"error\":\"scan failed\"}");
}

// API: POST /api/reboot
static void handleApiReboot(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    request->send(200, "application/json", "{\"success\":true,\"message\":\"Rebooting...\"}");
    scheduleReboot();
}

// API: POST /api/reset
static void handleApiReset(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    resetConfig();
    request->send(200, "application/json", "{\"success\":true,\"message\":\"Factory reset, rebooting...\"}");
    scheduleReboot();
}

// --- Core dump over HTTP -------------------------------------------------
//
// The panic handler writes an ELF core dump to the `coredump` partition, but until
// now the only way to read it was esptool over USB — which means taking the camera
// off the wall. A camera that panics every hour or so in place is exactly the case
// where that is not practical, so expose it here.
//
// GET  /api/coredump/summary  task, PC, backtrace — enough for addr2line
// GET  /api/coredump          raw dump, for `esp-coredump info_corefile`
// POST /api/coredump/erase    clear it, so the next crash is not confused with this one

static void handleApiCoredumpSummary(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || size == 0) {
        request->send(404, "application/json", "{\"present\":false}");
        return;
    }
    // ~200 bytes; keep it off the async task's small stack.
    esp_core_dump_summary_t* s = (esp_core_dump_summary_t*)calloc(1, sizeof(esp_core_dump_summary_t));
    if (!s) { request->send(500, "application/json", "{\"error\":\"no memory\"}"); return; }

    JsonDocument doc;
    doc["present"] = true;
    doc["size"]    = (uint32_t)size;
    if (esp_core_dump_get_summary(s) == ESP_OK) {
        char hex[11];
        doc["task"] = s->exc_task;
        snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long)s->exc_pc);
        doc["pc"] = hex;
        doc["exc_cause"] = s->ex_info.exc_cause;
        snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long)s->ex_info.exc_vaddr);
        doc["exc_vaddr"] = hex;
        doc["bt_corrupted"] = s->exc_bt_info.corrupted;
        JsonArray bt = doc["backtrace"].to<JsonArray>();
        uint32_t depth = s->exc_bt_info.depth;
        if (depth > 16) depth = 16;
        for (uint32_t i = 0; i < depth; i++) {
            snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long)s->exc_bt_info.bt[i]);
            bt.add(hex);
        }
        // Lets the reader pick the matching ELF; a dump decoded against the wrong
        // build gives confident nonsense.
        char sha[APP_ELF_SHA256_SZ + 1];
        memcpy(sha, s->app_elf_sha256, APP_ELF_SHA256_SZ);
        sha[APP_ELF_SHA256_SZ] = 0;
        doc["app_elf_sha256"] = sha;
    } else {
        doc["summary_error"] = "dump present but unreadable (corrupt or checksum mismatch)";
    }
    free(s);
    String out;
    serializeJson(doc, out);
    request->send(200, "application/json", out);
}

static void handleApiCoredumpDownload(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || size == 0) {
        request->send(404, "application/json", "{\"present\":false}");
        return;
    }
    // Streamed straight from flash in whatever chunk the TCP stack asks for: the
    // dump is up to 64 kB and must not be buffered in RAM.
    AsyncWebServerResponse* resp = request->beginResponse(
        "application/octet-stream", size,
        [addr, size](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
            if (index >= size) return 0;
            size_t n = size - index;
            if (n > maxLen) n = maxLen;
            if (esp_flash_read(NULL, buf, addr + index, n) != ESP_OK) return 0;
            return n;
        });
    resp->addHeader("Content-Disposition", "attachment; filename=\"coredump.elf\"");
    request->send(resp);
}

static void handleApiCoredumpErase(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    esp_err_t err = esp_core_dump_image_erase();
    request->send(err == ESP_OK ? 200 : 500, "application/json",
                  err == ESP_OK ? "{\"success\":true}" : "{\"success\":false}");
}

// API: POST /api/secrets/clear?target=telegram|mqtt
// Explicit way to erase stored credentials, now that an empty field in the
// settings form means "leave unchanged" rather than "delete".
static void handleApiSecretsClear(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;

    String target = request->hasParam("target") ? request->getParam("target")->value() : "";
    if (target == "telegram") {
        appConfig.telegram.bot_token = "";
        appConfig.telegram.chat_id = "";
    } else if (target == "mqtt") {
        appConfig.mqtt.user = "";
        appConfig.mqtt.password = "";
    } else {
        request->send(400, "application/json",
                      "{\"success\":false,\"message\":\"target must be telegram or mqtt\"}");
        return;
    }
    if (!saveSecretsToNVSChecked()) {
        request->send(500, "application/json", "{\"success\":false,\"message\":\"NVS write failed\"}");
        return;
    }
    request->send(200, "application/json", "{\"success\":true}");
}

// API: POST /api/camera/reinit
static void handleApiCameraReinit(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    // Don't reinit inline: stopping the capture task now waits up to 3s for it to
    // leave the driver, and blocking the async server task for that long stalls
    // every other connection. The main loop performs it on the next pass.
    cameraRequestReinit();
    request->send(202, "application/json",
                  "{\"success\":true,\"message\":\"Camera reinit scheduled\"}");
}

// WebSocket events
static void onWsEvent(AsyncWebSocket* server, AsyncWebSocketClient* client,
                       AwsEventType type, void* arg, uint8_t* data, size_t len) {
    if (type == WS_EVT_CONNECT) {
        logCapture("[%s] WS client connected: %u\n", TAG, client->id());
        client->text(buildStatusJson());
    } else if (type == WS_EVT_DISCONNECT) {
        logCapture("[%s] WS client disconnected: %u\n", TAG, client->id());
    } else if (type == WS_EVT_DATA) {
        AwsFrameInfo* info = (AwsFrameInfo*)arg;
        if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
            // /ws is unauthenticated: rate-limit (1/s), truncate and strip control
            // characters so a client can neither flood the 100-line log ring nor
            // forge extra log lines with embedded newlines.
            static unsigned long lastWsLogMs = 0;
            unsigned long now = millis();
            if (now - lastWsLogMs >= 1000) {
                lastWsLogMs = now;
                char msg[97];
                size_t n = len < sizeof(msg) - 1 ? len : sizeof(msg) - 1;
                for (size_t i = 0; i < n; i++) {
                    unsigned char c = data[i];
                    msg[i] = (c < 0x20 || c == 0x7f) ? '?' : (char)c;
                }
                msg[n] = '\0';
                logCapture("[%s] WS message (%u bytes): %s\n", TAG, (unsigned)len, msg);
            }
        }
    }
}

#ifdef INCLUDE_SD_CARD
// Card paths accepted from HTTP are restricted to the directories the firmware
// itself creates, and must not contain ".." — otherwise "file=/config.json" style
// requests could read or delete anything the SD driver can reach.
static const char* SD_ALLOWED_PREFIXES[] = {
    "/captures", "/timelapse", "/recordings", "/telegram_pending", "/logs"
};

static bool sdPathAllowed(const String& path) {
    if (path.length() == 0 || path[0] != '/') return false;
    if (path.indexOf("..") >= 0) return false;
    for (const char* prefix : SD_ALLOWED_PREFIXES) {
        if (path == prefix) return true;
        if (path.startsWith(String(prefix) + "/")) return true;
    }
    return false;
}

// Directory listing additionally allows "/" so the UI can discover the roots.
static bool sdListPathAllowed(const String& path) {
    return path == "/" || sdPathAllowed(path);
}

// API: GET /api/sd/list?path=/
static void handleSdList(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    String path = request->hasParam("path") ? request->getParam("path")->value() : "/";
    if (!sdListPathAllowed(path)) {
        request->send(403, "application/json", "{\"error\":\"Path not allowed\"}");
        return;
    }
    File root = SD.open(path);
    if (!root || !root.isDirectory()) {
        request->send(404, "application/json", "{\"error\":\"Directory not found\"}");
        return;
    }

    // Paging: thousands of files built into one JsonDocument were an OOM. The
    // response is still a plain array; ?offset=&limit= select a window (limit <= 100).
    int offset = request->hasParam("offset") ? request->getParam("offset")->value().toInt() : 0;
    int limit  = request->hasParam("limit")  ? request->getParam("limit")->value().toInt()  : 100;
    if (offset < 0) offset = 0;
    if (limit < 1 || limit > 100) limit = 100;

    JsonDocument doc;
    JsonArray files = doc.to<JsonArray>();

    int idx = 0;
    File entry;
    while ((entry = root.openNextFile())) {
        if (idx >= offset) {
            JsonObject f = files.add<JsonObject>();
            f["name"] = String(entry.name());
            f["size"] = entry.size();
            f["dir"]  = entry.isDirectory();
        }
        entry.close();
        idx++;
        if (idx >= offset + limit) break;
    }
    root.close();

    String result;
    serializeJson(doc, result);
    request->send(200, "application/json", result);
}

// API: GET /api/sd/download?file=/path
static void handleSdDownload(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!request->hasParam("file")) {
        request->send(400, "application/json", "{\"error\":\"file param required\"}");
        return;
    }
    String path = request->getParam("file")->value();
    if (!sdPathAllowed(path)) {
        request->send(403, "application/json", "{\"error\":\"Path not allowed\"}");
        return;
    }
    if (!SD.exists(path)) {
        request->send(404, "application/json", "{\"error\":\"File not found\"}");
        return;
    }
    request->send(SD, path, "application/octet-stream");
}

// API: DELETE /api/sd/delete?file=/path
static void handleSdDelete(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    if (!request->hasParam("file")) {
        request->send(400, "application/json", "{\"error\":\"file param required\"}");
        return;
    }
    String path = request->getParam("file")->value();
    if (!sdPathAllowed(path)) {
        request->send(403, "application/json", "{\"error\":\"Path not allowed\"}");
        return;
    }
    if (SD.remove(path)) {
        request->send(200, "application/json", "{\"success\":true}");
    } else {
        request->send(500, "application/json", "{\"success\":false,\"message\":\"Delete failed\"}");
    }
}

static void setupSdRoutes() {
    server.on("/api/sd/list", HTTP_GET, handleSdList);
    server.on("/api/sd/download", HTTP_GET, handleSdDownload);
    server.on("/api/sd/delete", HTTP_DELETE, handleSdDelete);
}
#endif

// API: GET /api/motion/debug - motion detection debug info
#ifdef INCLUDE_MOTION_DETECT
static void handleApiMotionDebug(AsyncWebServerRequest* request) {
    MotionDebugInfo info = getMotionDebugInfo();
    JsonDocument doc;
    doc["changed_pct"]         = info.changed_pct;
    doc["avg_brightness"]      = info.avg_brightness;
    doc["sensor_gain"]         = info.sensor_gain;
    doc["adaptive_threshold"]  = info.adaptive_threshold;
    doc["active_blocks"]       = info.active_blocks;
    doc["clustered_blocks"]    = info.clustered_blocks;
    doc["consecutive_frames"]  = info.consecutive_frames;
    doc["night_mode"]          = info.night_mode;
    doc["training"]            = info.training;
    doc["decode_ms"]           = info.decode_ms;
    doc["decode_wait_ms"]      = info.decode_wait_ms;
    doc["analysis_ms"]         = info.analysis_ms;
    doc["ghost_absorbed"]      = info.ghost_absorbed;
    doc["decoder"]             = info.dc_decoder ? "dc" : "jpg2rgb565";
    doc["decode_fallbacks"]    = info.decode_fallbacks;
    addDcFallbackStats(doc, "", info.fallback);
    doc["motion_detected"]     = isMotionDetected();
    doc["event_count"]         = getMotionEventCount();
    String result;
    serializeJson(doc, result);
    request->send(200, "application/json", result);
}

static void handleApiMotionReset(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    motionDetectResetBackground();
    request->send(200, "application/json", "{\"success\":true,\"message\":\"Background model reset\"}");
}
#endif

// API: GET /log - plaintext log output
static void handleLog(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    char* logs = logGetAll();   // PSRAM; NULL on alloc failure or mutex timeout
    if (!logs) {
        request->send(503, "text/plain", "Log buffer busy or unavailable");
        return;
    }
    size_t len = strlen(logs);
    if (len == 0) {
        free(logs);
        request->send(200, "text/plain", "");
        return;
    }
    // Stream straight from the PSRAM buffer. send(code, type, const char*) would copy
    // the whole ~25 kB into an Arduino String in internal DRAM, the scarce resource.
    struct LogCtx { char* buf; size_t len; };
    LogCtx* ctx = new LogCtx{logs, len};
    AsyncWebServerResponse* response = request->beginResponse(
        "text/plain", len,
        [ctx](uint8_t* buffer, size_t maxLen, size_t index) -> size_t {
            if (index >= ctx->len) return 0;
            size_t n = min(ctx->len - index, maxLen);
            memcpy(buffer, ctx->buf + index, n);
            return n;
        });
    response->addHeader("Cache-Control", "no-cache");
    // Freed on disconnect, which fires whether or not the transfer completed.
    request->onDisconnect([ctx]() {
        free(ctx->buf);
        delete ctx;
    });
    request->send(response);
}

// API: GET /log-viewer - HTML page with auto-refresh
static void handleLogViewer(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    static const char LOG_VIEWER_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>CamS3 Log</title>
<style>
body{background:#1a1a2e;color:#0f0;font:13px/1.4 monospace;margin:0;padding:10px}
pre{white-space:pre-wrap;word-wrap:break-word}
h2{color:#e94560;margin:0 0 10px}
.info{color:#888;font-size:11px}
</style></head><body>
<h2>CamS3 Live Log</h2>
<p class="info">Auto-refresh: 5s | Lines: <span id="cnt">-</span></p>
<pre id="log">Loading...</pre>
<script>
function r(){fetch('/log').then(r=>r.text()).then(t=>{
document.getElementById('log').textContent=t;
var l=t.split('\n').filter(x=>x).length;
document.getElementById('cnt').textContent=l;
window.scrollTo(0,document.body.scrollHeight);
}).catch(e=>{document.getElementById('log').textContent='Error: '+e})}
r();setInterval(r,5000);
</script></body></html>
)rawliteral";
    request->send(200, "text/html", LOG_VIEWER_HTML);
}

// ── Lens profiles API ────────────────────────────────────────────────────────
static void handleApiLensProfilesGet(AsyncWebServerRequest* request) {
    JsonDocument doc;
    JsonArray arr = doc["profiles"].to<JsonArray>();
    LensProfile p;
    for (int i = 0; lensProfileGet(i, p); i++) {
        JsonObject o = arr.add<JsonObject>();
        o["name"] = p.name;
        o["fov"] = p.fov;
        o["lenc"] = p.lenc;
        o["sharpness"] = p.sharpness;
    }
    doc["active"] = lensProfileActive();
    String out;
    serializeJson(doc, out);
    request->send(200, "application/json", out);
}

static void handleApiLensProfilesPost(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
    if (!bodyPreamble(request, index)) return;
    if (accumulateJsonBody(request, data, len, index, total) != 1) return;
    JsonDocument doc;
    if (deserializeJson(doc, (const uint8_t*)request->_tempObject, total) != DeserializationError::Ok) {
        request->send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
        return;
    }
    if (doc["save"].is<const char*>()) {
        LensProfile p;
        strlcpy(p.name, doc["save"].as<const char*>(), sizeof(p.name));   // sanitized in the module
        p.fov = appConfig.lens_fov_deg;
        p.lenc = appConfig.camera.lenc;
        p.sharpness = appConfig.camera.sharpness;
        switch (lensProfileSave(p)) {
            case LENS_PROFILE_OK: {
                // The live values now equal this snapshot, so it is the active profile.
                char clean[LENS_PROFILE_NAME_LEN];
                lensProfileSanitizeName(p.name, clean);
                lensProfileSetActive(clean);
                request->send(200, "application/json", "{\"success\":true}");
                break;
            }
            case LENS_PROFILE_BAD_NAME:
                request->send(400, "application/json", "{\"error\":\"Invalid name\"}"); break;
            case LENS_PROFILE_FULL:
                request->send(409, "application/json", "{\"error\":\"Profile list full (max 4)\"}"); break;
            default:
                request->send(500, "application/json", "{\"error\":\"Save failed\"}"); break;
        }
        return;
    }
    if (doc["apply"].is<const char*>()) {
        LensProfile p;
        if (!lensProfileFind(doc["apply"].as<const char*>(), p)) {
            request->send(404, "application/json", "{\"error\":\"Profile not found\"}");
            return;
        }
        appConfig.lens_fov_deg = p.fov;
        appConfig.camera.lenc = p.lenc;
        appConfig.camera.sharpness = p.sharpness;
        saveConfig();
        // Sensor registers are written by the capture task, never from this handler.
        cameraRequestSettingsApply();
        lensProfileSetActive(p.name);
        request->send(200, "application/json", "{\"success\":true}");
        return;
    }
    if (doc["delete"].is<const char*>()) {
        bool removed = lensProfileDelete(doc["delete"].as<const char*>());
        request->send(removed ? 200 : 404, "application/json",
                      removed ? "{\"success\":true}" : "{\"error\":\"Profile not found\"}");
        return;
    }
    request->send(400, "application/json", "{\"error\":\"Expected save, apply or delete\"}");
}

// ── Zone manager API ─────────────────────────────────────────────────────────
#ifdef INCLUDE_ZONES
static void handleApiZonesGet(AsyncWebServerRequest* request) {
    request->send(200, "application/json", getZonesJSON());
}

static void handleApiZonesPost(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
    if (!bodyPreamble(request, index)) return;
    // The handler runs once per TCP chunk; parsing a single chunk rejected (or
    // truncated) any zone payload that did not fit one packet.
    if (accumulateJsonBody(request, data, len, index, total) != 1) return;
    JsonDocument doc;
    if (deserializeJson(doc, (const uint8_t*)request->_tempObject, total) != DeserializationError::Ok) {
        request->send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
        return;
    }
    // DFR1154 form: {"delete":"<name>"} removes a zone through POST.
    if (doc["delete"].is<const char*>()) {
        bool removed = deleteZone(doc["delete"].as<const char*>());
        request->send(removed ? 200 : 404, "application/json",
                      removed ? "{\"success\":true,\"ok\":true}" : "{\"error\":\"Zone not found\"}");
        return;
    }
    Zone z;
    strlcpy(z.name,  doc["name"]  | "", ZONE_NAME_LEN);
    strlcpy(z.color, doc["color"] | "#ffffff", 8);
    z.alert = doc["alert"] | false;
    z.rect_count = 0;
    JsonArray rects = doc["rects"];
    if (rects) {
        for (JsonObject r : rects) {
            if (z.rect_count >= ZONE_MAX_RECTS) break;
            ZoneRect& zr = z.rects[z.rect_count++];
            zr.x = r["x"] | 0; zr.y = r["y"] | 0;
            zr.w = r["w"] | 1; zr.h = r["h"] | 1;
            clampZoneRect(zr);   // w/h come straight from the network; see zone_manager
        }
    }
    if (z.name[0] == '\0') {
        request->send(400, "application/json", "{\"error\":\"Zone name required\"}");
        return;
    }
    bool ok = addOrUpdateZone(z);
    request->send(ok ? 200 : 500, "application/json",
                  ok ? "{\"success\":true}" : "{\"error\":\"Save failed\"}");
}

static void handleApiZonesDelete(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    if (!request->hasParam("name")) {
        request->send(400, "application/json", "{\"error\":\"name param required\"}");
        return;
    }
    String name = request->getParam("name")->value();
    bool ok = deleteZone(name.c_str());
    request->send(ok ? 200 : 404, "application/json",
                  ok ? "{\"success\":true}" : "{\"error\":\"Zone not found\"}");
}

static void handleApiRoiGet(AsyncWebServerRequest* request) {
    char buf[MOTION_GRID_SIZE + 1] = {0};
    JsonDocument doc;
    doc["mask"] = loadROIMask(buf, sizeof(buf)) ? buf : "";
    // Tell the client the grid it must produce a mask for, and how much of the
    // frame is currently active, so a ROI editor does not have to guess.
    doc["grid_w"] = MOTION_GRID_W;
    doc["grid_h"] = MOTION_GRID_H;
    doc["w"] = MOTION_GRID_W;      // DFR1154 names for the same two numbers
    doc["h"] = MOTION_GRID_H;
    #ifdef INCLUDE_MOTION_DETECT
    doc["active_blocks"] = motionDetectRoiActiveBlocks();
    #endif
    doc["total_blocks"] = MOTION_GRID_SIZE;
    String out;
    serializeJson(doc, out);
    request->send(200, "application/json", out);
}

static void handleApiRoiPost(AsyncWebServerRequest* request, uint8_t* data, size_t len, size_t index, size_t total) {
    if (!bodyPreamble(request, index)) return;
    if (accumulateJsonBody(request, data, len, index, total) != 1) return;
    JsonDocument doc;
    if (deserializeJson(doc, (const uint8_t*)request->_tempObject, total) != DeserializationError::Ok) {
        request->send(400, "application/json", "{\"error\":\"Invalid JSON\"}"); return;
    }
    const char* mask = doc["mask"] | "";
    size_t maskLen = strlen(mask);
    // Empty mask = clear (whole frame active). Anything else must match the grid
    // exactly, otherwise the detector would silently ignore it.
    if (maskLen != 0 && maskLen != (size_t)MOTION_GRID_SIZE) {
        char err[96];
        snprintf(err, sizeof(err),
                 "{\"error\":\"mask must be %d chars (%dx%d grid) or empty\"}",
                 MOTION_GRID_SIZE, MOTION_GRID_W, MOTION_GRID_H);
        request->send(400, "application/json", err);
        return;
    }

    saveROIMask(mask, maskLen);
    #ifdef INCLUDE_MOTION_DETECT
    // Apply immediately — no reboot needed.
    if (maskLen == 0) motionDetectClearRoiMask();
    else              motionDetectSetRoiMask(mask, (int)maskLen);
    #endif
    request->send(200, "application/json", "{\"success\":true}");
}
#endif // INCLUDE_ZONES

// ── Event log API ─────────────────────────────────────────────────────────────
#ifdef INCLUDE_EVENT_LOG
static void handleApiEvents(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    request->send(200, "application/json", getEventsJSON());
}
#endif


static void handleCompatJson(AsyncWebServerRequest* request) {
    request->send(200, "application/json", buildStatusJson());
}

// GET /health — the liveness endpoint external monitors poll.
//
// The field names here are a contract, not a free choice: the A12 companion reads
// overall_health, power_health, uptime_seconds, last_restart_reason_name and
// power_restarts_* and raises alerts from them. This endpoint used to emit none of
// those (and an always-empty `issues`), so A12's entire health and power alerting
// path was silently dead against this firmware — it polled, parsed, found nothing
// actionable and stayed quiet. Renaming or dropping a field below breaks a monitor
// that has no way to tell you it went blind.
static void handleHealth(AsyncWebServerRequest* request) {
    JsonDocument doc;

    // "Dropping frames" = a drop within the last 65 minutes, so a long-ago burst does
    // not mark the device degraded forever, and A12's hourly poll still sees every
    // drop. It used to be "the counter grew since the previous /health poll", but
    // that delta was shared by every caller: a browser or Home Assistant poll in
    // between consumed it and A12 missed the drop.
    //
    // Only ring-full drops count. An oversize frame (a single JPEG larger than a ring
    // slot) is a property of the scene and the resolution/quality setting, not a
    // starving consumer: a QXGA camera dropped ~1 such frame a day on bright midday
    // scenes and A12 raised a "degraded" alert for each one. Oversize drops get their
    // own issue, and only when they are frequent enough to thin out the stream.
    const uint32_t kDropWindowMs = 65UL * 60UL * 1000UL;

    uint32_t uptimeSec = millis() / 1000;
    uint32_t freeHeap  = ESP.getFreeHeap();
    uint32_t frameAge  = getFrameAgeMs();

    // Collect concrete complaints; `issues` is what a monitor shows the operator, so
    // it has to say what is wrong rather than just that something is.
    String issues;
    auto addIssue = [&issues](const char* what) {
        if (issues.length()) issues += "; ";
        issues += what;
    };

    if (!isWiFiConnected())              addIssue("wifi down");
    if (getCaptureCount() == 0)          addIssue("no frame captured since boot");
    else if (frameAge > 10000)           addIssue("stale frame (>10s)");
    // getCaptureFps() is 0 until the first FPS window completes, so skip the check
    // for the first seconds after boot/reinit (a fresh frame proves capture is alive).
    if (getCaptureFps() < 0.1f && millis() > 5000 && frameAge > 3000) addIssue("capture stalled");
    if (ringFullDropWithin(kDropWindowMs)) addIssue("frames being dropped");
    // >10 within the window is well above the observed ~1/day and means the
    // quality/resolution setting is wrong for this scene.
    if (oversizeBurstWithin(kDropWindowMs)) addIssue("oversize frames (raise jpeg quality number or lower resolution)");
    if (freeHeap < 40 * 1024)            addIssue("low heap");
    // Free heap alone hides fragmentation: a camera at QXGA showed ~95 kB free while
    // the largest block was 41-57 kB. TLS (Telegram, MQTT over TLS) and AsyncTCP need
    // contiguous blocks well above 16 kB, so below 24 kB the next handshake or large
    // response can fail even though "free heap" still looks healthy.
    //
    // Raised only when two consecutive /health evaluations both see it: a TLS
    // handshake (Telegram, MQTT) briefly holds tens of kB and makes a single sample
    // dip, which would flap the device to "degraded" and back. Static is fine:
    // handlers all run on the one async_tcp task.
    uint32_t maxAlloc = ESP.getMaxAllocHeap();
    static bool prevFragmented = false;
    const bool fragmentedNow = maxAlloc < 24 * 1024;
    if (fragmentedNow && prevFragmented) addIssue("heap fragmented");
    prevFragmented = fragmentedNow;
    #ifdef INCLUDE_SD_CARD
    if (sdStoreDisabled())               addIssue("sd writes disabled");
    #endif

    bool degraded = issues.length() > 0;

    doc["ok"] = !degraded;
    doc["overall_health"] = degraded ? "degraded" : "ok";
    doc["issues"] = issues;

    doc["uptime_sec"] = uptimeSec;
    doc["uptime_seconds"] = uptimeSec;   // name A12 reads
    doc["free_heap"] = freeHeap;
    doc["free_psram"] = ESP.getFreePsram();
    doc["wifi_connected"] = isWiFiConnected();
    doc["wifi_rssi"] = getRSSI();
    doc["capture_fps"] = getCaptureFps();
    doc["capture_errors"] = getCaptureErrors();
    doc["ring_dropped"] = getRingDroppedFrames();
    doc["ring_oversize"] = getOversizeDroppedFrames();
    doc["heap_health"] = freeHeap > 50000 ? "healthy" : (freeHeap > 30000 ? "warning" : "critical");
    doc["lens_fov_deg"] = appConfig.lens_fov_deg;
    doc["sensor"] = sensorNameFromPid();
    {
        int rssi = getRSSI();
        doc["wifi_quality"] = !isWiFiConnected() ? "disconnected"
            : rssi >= -50 ? "excellent" : rssi >= -60 ? "good"
            : rssi >= -70 ? "fair" : rssi >= -80 ? "poor" : "critical";
    }
    doc["device_name"] = appConfig.wifi.hostname;   // A12 derives esp32cam/<device>/... from it
    doc["frame_age_ms"] = frameAge;
    // Added fields (never rename: A12 keys off their presence). ambient_light_lux is
    // the same frame-brightness value /api/status reports (0-255, not lux); with it
    // here A12 can drop its separate 10 s /status poll and read everything from
    // /health, which is far cheaper to build than the full status document.
    {
        float ambient = 0.0f;
        #ifdef INCLUDE_MOTION_DETECT
        ambient = getMotionDebugInfo().avg_brightness;
        #endif
        doc["ambient_light_lux"] = ambient;
    }
    doc["max_alloc_heap"] = maxAlloc;
    doc["min_free_heap"] = ESP.getMinFreeHeap();
    doc["chip_temp_c"] = temperatureRead();
    doc["stream_clients"] = getStreamClientCount();
    doc["detection_clients"] = getDetectionStreamClientCount();

    // Restart history. "suspect" means the restart pattern points at the power
    // supply rather than at software: a brownout was recorded, or the board came up
    // from a bare power-on without anyone asking for a reboot. A monitor combines
    // this with uptime to decide whether the problem is current or historical.
    const char* reasonName = resetReasonName(sysStats.last_reset_reason);
    // The brownout counter never resets, so counting it alone left A12 alerting
    // forever after a single old event. Suspect = THIS boot followed a brownout/bare
    // power-on, or a brownout was recorded and the device has not yet run 24 h clean.
    const bool recentBoot = uptimeSec < 24UL * 3600UL;
    bool powerSuspect = sysStats.last_reset_reason == ESP_RST_BROWNOUT ||
                        (sysStats.brownout_restarts > 0 && recentBoot) ||
                        (sysStats.last_reset_reason == ESP_RST_POWERON &&
                         sysStats.total_restarts > 1 && recentBoot);

    doc["reset_reason"] = reasonName;
    doc["last_restart_reason_name"] = reasonName;   // name A12 reads
    doc["total_restarts"] = sysStats.total_restarts;
    doc["power_health"] = powerSuspect ? "suspect" : "ok";
    doc["power_restarts_poweron"]  = sysStats.poweron_restarts;
    doc["power_restarts_brownout"] = sysStats.brownout_restarts;
    doc["wdt_restarts"] = sysStats.wdt_restarts;
    doc["panic_restarts"] = sysStats.panic_restarts;

    String result;
    serializeJson(doc, result);
    request->send(200, "application/json", result);
}

// GET /motion-status — DFR1154 shape: {enabled, motion_detected, score}.
// score is the changed-area percentage, rounded: the closest thing this detector has.
static void handleMotionStatus(AsyncWebServerRequest* request) {
    JsonDocument doc;
    doc["enabled"] = appConfig.motion.enabled;
    #ifdef INCLUDE_MOTION_DETECT
    doc["motion_detected"] = isMotionDetected();
    doc["score"] = (int)(getMotionDebugInfo().changed_pct + 0.5f);
    #else
    doc["motion_detected"] = false;
    doc["score"] = 0;
    #endif
    String out;
    serializeJson(doc, out);
    request->send(200, "application/json", out);
}

static void handleStreamStats(AsyncWebServerRequest* request) {
    JsonDocument doc;
    int streamClients = getStreamClientCount();
    int detectionClients = getDetectionStreamClientCount();
    doc["stream_clients"] = streamClients;
    doc["detection_clients"] = detectionClients;
    doc["total_stream_clients"] = streamClients + detectionClients;
    doc["capture_fps"] = getCaptureFps();
    doc["capture_count"] = getCaptureCount();
    doc["capture_errors"] = getCaptureErrors();
    doc["last_capture_ms"] = getLastCaptureMs();
    doc["frame_age_ms"] = getFrameAgeMs();
    doc["active_fps"] = appConfig.active_fps;
    doc["idle_fps"] = appConfig.idle_fps;
    doc["stream_url"] = viewerStreamUrl();
    doc["detection_stream_url"] = streamBaseUrl() + "/detection-stream";
    String result;
    serializeJson(doc, result);
    request->send(200, "application/json", result);
}

static void handleA12Status(AsyncWebServerRequest* request) {
    JsonDocument doc;
    uint32_t frameAge = getFrameAgeMs();

    doc["ok"] = isWiFiConnected() && getCaptureCount() > 0 && frameAge < 10000;
    doc["device"] = DEVICE_NAME;
    doc["version"] = FIRMWARE_VERSION;
    doc["ip"] = getIPAddress();
    doc["mac"] = getMACAddress();
    doc["wifi_mode"] = isWiFiConnected() ? "STA" : "AP";
    doc["wifi_rssi"] = getRSSI();
    doc["uptime_sec"] = millis() / 1000;

    doc["stream_url"] = viewerStreamUrl();
    doc["detection_stream_url"] = streamBaseUrl() + "/detection-stream";
    doc["snapshot_url"] = httpBaseUrl() + "/frame";
    int streamClients = getStreamClientCount();
    int detectionClients = getDetectionStreamClientCount();
    doc["stream_port"] = STREAM_PORT;
    doc["viewer_stream_port"] = viewerStreamServerRunning() ? VIEWER_STREAM_PORT : STREAM_PORT;
    doc["stream_clients"] = streamClients;
    doc["detection_clients"] = detectionClients;
    doc["total_stream_clients"] = streamClients + detectionClients;

    doc["capture_fps"] = getCaptureFps();
    doc["capture_count"] = getCaptureCount();
    doc["capture_errors"] = getCaptureErrors();
    doc["last_capture_ms"] = getLastCaptureMs();
    doc["frame_age_ms"] = frameAge;
    doc["active_fps"] = appConfig.active_fps;
    doc["idle_fps"] = appConfig.idle_fps;

    doc["frame_size"] = appConfig.camera.frame_size;
    doc["jpeg_quality"] = appConfig.camera.jpeg_quality;
    doc["camera_vflip"] = appConfig.camera.vflip;
    doc["camera_hmirror"] = appConfig.camera.hmirror;
    doc["free_heap"] = ESP.getFreeHeap();
    doc["free_psram"] = ESP.getFreePsram();
    doc["total_psram"] = ESP.getPsramSize();

    doc["motion_enabled"] = appConfig.motion.enabled;
    #ifdef INCLUDE_MOTION_DETECT
    MotionDebugInfo mdi = getMotionDebugInfo();
    doc["motion_detected"] = isMotionDetected();
    doc["motion_changed_pct"] = mdi.changed_pct;
    doc["motion_avg_brightness"] = mdi.avg_brightness;
    doc["motion_night_mode"] = mdi.night_mode;
    doc["motion_training"] = mdi.training;
    #else
    doc["motion_detected"] = false;
    #endif

    doc["person_enabled"] = appConfig.person_detect.enabled;
    #ifdef INCLUDE_PERSON_DETECT
    PersonDetectResult pdRes = getPersonDetectResult();
    doc["person_detected"] = pdRes.detected;
    doc["person_decision"] = personDecisionToString(pdRes.decision);
    doc["person_count"] = pdRes.person_count;
    doc["person_track_count"] = pdRes.track_count;
    doc["person_top_score"] = pdRes.top_score;
    doc["person_inference_ms"] = pdRes.inference_ms;
    #else
    doc["person_detected"] = false;
    doc["person_decision"] = "NONE";
    doc["person_count"] = 0;
    doc["person_track_count"] = 0;
    doc["person_top_score"] = 0.0f;
    doc["person_inference_ms"] = 0;
    #endif

    doc["mqtt_enabled"] = appConfig.mqtt.enabled;
    #ifdef INCLUDE_MQTT
    doc["mqtt_connected"] = isMqttConnected();
    #else
    doc["mqtt_connected"] = false;
    #endif
    doc["telegram_enabled"] = appConfig.telegram.enabled;
    doc["sd_mounted"] = false;
    #ifdef INCLUDE_SD_CARD
    doc["sd_mounted"] = SD.cardType() != CARD_NONE;
    #endif

    String result;
    serializeJson(doc, result);
    request->send(200, "application/json", result);
}

static void handlePsramStats(AsyncWebServerRequest* request) {
    JsonDocument doc;
    size_t total = ESP.getPsramSize();
    size_t freep = ESP.getFreePsram();
    doc["total"] = total;
    doc["free"] = freep;
    doc["used"] = total > freep ? total - freep : 0;
    doc["usage_pct"] = total > 0 ? ((float)(total - freep) / (float)total) * 100.0f : 0.0f;
    String result;
    serializeJson(doc, result);
    request->send(200, "application/json", result);
}

static void handleAudioStatus(AsyncWebServerRequest* request) {
    request->send(200, "application/json", "{\"enabled\":false,\"available\":false,\"reason\":\"audio_not_enabled\"}");
}

static void handleIrStatus(AsyncWebServerRequest* request) {
    request->send(200, "application/json", "{\"ir_led_state\":false,\"auto_mode\":false,\"available\":false}");
}

// Body-less handlers (the body is ignored): registered via onRequest so an empty POST
// is answered too.
static void handleIrControl(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    request->send(200, "application/json", "{\"success\":true,\"ir_led_state\":false,\"available\":false}");
}

static void handleRecordControl(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    request->send(501, "application/json", "{\"success\":false,\"message\":\"AVI recording is not enabled on CamS3 yet\"}");
}

static void handleCredentialsGet(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    JsonDocument doc;
    doc["wifi_ssid"] = appConfig.wifi.ssid;
    doc["wifi_pass_set"] = appConfig.wifi.password.length() > 0;
    doc["telegram_token_set"] = appConfig.telegram.bot_token.length() > 0;
    doc["telegram_chat_id"] = appConfig.telegram.chat_id;
    doc["http_user"] = appConfig.auth.http_user;
    doc["default_password"] = (appConfig.auth.http_pass == String(DEFAULT_HTTP_PASS));
    String result;
    serializeJson(doc, result);
    request->send(200, "application/json", result);
}

#ifdef INCLUDE_SD_CARD
static void handleSaveFrame(AsyncWebServerRequest* request) {
    if (!requireAuth(request)) return;
    if (!requireCsrf(request)) return;
    if (!sdStoreAvailable()) {
        request->send(503, "application/json",
                      sdStoreDisabled()
                          ? "{\"status\":\"error\",\"message\":\"sd_write_disabled\"}"
                          : "{\"status\":\"error\",\"message\":\"sd_not_mounted\"}");
        return;
    }
    const uint8_t* buf = NULL;
    size_t len = 0;
    int rh = ringBufferGetLatest(&buf, &len);
    if (rh < 0 || !buf || len == 0) {
        if (rh >= 0) ringBufferRelease(rh);
        request->send(503, "application/json", "{\"status\":\"error\",\"message\":\"no_frame\"}");
        return;
    }
    // Copy the frame to PSRAM and give the slot back at once: holding a ring slot
    // across slow SD I/O starved the capture task (ring has only a few slots).
    uint8_t* copy = (uint8_t*)ps_malloc(len);
    if (!copy) {
        ringBufferRelease(rh);
        request->send(503, "application/json", "{\"status\":\"error\",\"message\":\"no_memory\"}");
        return;
    }
    memcpy(copy, buf, len);
    ringBufferRelease(rh);
    char filename[128];
    bool ok = sdStoreWriteJpeg("/captures", "manual_", copy, len, filename, sizeof(filename));
    free(copy);
    if (!ok) {
        request->send(500, "application/json", "{\"status\":\"error\",\"message\":\"write_failed\"}");
        return;
    }
    String body = "{\"status\":\"ok\",\"file\":\"" + String(filename) + "\"}";
    request->send(200, "application/json", body);
}
#endif

static void setupApiRoutes() {
    // No CORS headers on purpose: "Allow-Origin: *" let any web page open in a
    // browser on the LAN read /frame, logs and events cross-origin. The UI is served
    // same-origin; A12 and scripts are not browsers and do not need CORS.
    server.on("/api/status", HTTP_GET, handleApiStatus);
    server.on("/api/sensor", HTTP_GET, handleApiSensor);
    server.on("/api/tasks", HTTP_GET, handleApiTasks);
    server.on("/api/focus", HTTP_GET, handleApiFocus);
    server.on("/focus", HTTP_GET, handleApiFocus);
    server.on("/api/snapshot", HTTP_GET, handleApiSnapshot);
    server.on("/api/wifi/scan", HTTP_GET, handleApiWifiScan);
    server.on("/api/csrf", HTTP_GET, [](AsyncWebServerRequest* request) {
        if (!requireAuth(request)) return;
        String body = "{\"token\":\"" + String(csrfToken) + "\"}";
        request->send(200, "application/json", body);
    });
    server.on("/api/reboot", HTTP_POST, handleApiReboot);
    // Legacy alias used by the A12 companion; same exemption as /settings and
    // /ir-control (non-/api/ path: no token needed unless the request is browser-originated).
    server.on("/reboot", HTTP_POST, handleApiReboot);
    server.on("/api/reset", HTTP_POST, handleApiReset);
    server.on("/api/camera/reinit", HTTP_POST, handleApiCameraReinit);
    server.on("/api/secrets/clear", HTTP_POST, handleApiSecretsClear);
    // Registered before /api/coredump: the async server matches by prefix.
    server.on("/api/coredump/summary", HTTP_GET, handleApiCoredumpSummary);
    server.on("/api/coredump/erase", HTTP_POST, handleApiCoredumpErase);
    server.on("/api/coredump", HTTP_GET, handleApiCoredumpDownload);

    // Settings (POST with JSON body)
    server.on("/api/settings", HTTP_POST,
        emptyBodyReply,
        NULL,
        handleApiSettings
    );
    server.on("/api/config/backup", HTTP_GET, handleApiConfigBackup);
    server.on("/api/config/restore", HTTP_POST,
        emptyBodyReply,
        NULL,
        handleApiConfigRestore
    );

    // WiFi connect (POST with JSON body)
    server.on("/api/wifi", HTTP_POST,
        emptyBodyReply,
        NULL,
        handleApiWifi
    );

    // Simple endpoints compatible with the DFR1154 reference project.
    server.on("/status", HTTP_GET, handleApiStatus);
    server.on("/settings", HTTP_GET, handleApiStatus);
    server.on("/settings", HTTP_POST,
        emptyBodyReply,
        NULL,
        handleApiSettings
    );
    server.on("/settings-page", HTTP_GET, [](AsyncWebServerRequest* request) {
        request->redirect("/settings.html");
    });
    server.on("/frame", HTTP_GET, handleApiSnapshot);
    server.on("/snapshot", HTTP_GET, handleApiSnapshot);
    server.on("/health", HTTP_GET, handleHealth);
    server.on("/telemetry", HTTP_GET, handleCompatJson);
    server.on("/stream-stats", HTTP_GET, handleStreamStats);
    server.on("/motion-status", HTTP_GET, handleMotionStatus);
    server.on("/reg-debug", HTTP_GET, handleApiSensor);          // DFR1154 name for /api/sensor
    server.on("/wifi-scan", HTTP_GET, handleApiWifiScan);        // DFR1154 name for /api/wifi/scan
    server.on("/a12/status", HTTP_GET, handleA12Status);
    server.on("/api/a12/status", HTTP_GET, handleA12Status);
    server.on("/psram-stats", HTTP_GET, handlePsramStats);
    server.on("/audio-status", HTTP_GET, handleAudioStatus);
    server.on("/ir-status", HTTP_GET, handleIrStatus);
    server.on("/ir-control", HTTP_POST, handleIrControl);
    server.on("/record", HTTP_POST, handleRecordControl);
    server.on("/credentials", HTTP_GET, handleCredentialsGet);

    // Motion detection API
    #ifdef INCLUDE_MOTION_DETECT
    server.on("/api/motion/debug", HTTP_GET, handleApiMotionDebug);
    server.on("/motion-debug", HTTP_GET, handleApiMotionDebug);
    server.on("/api/motion/reset", HTTP_POST, handleApiMotionReset);
    #endif

    // Log viewer
    server.on("/log", HTTP_GET, handleLog);
    server.on("/log-viewer", HTTP_GET, handleLogViewer);

    server.on("/api/lens-profiles", HTTP_GET, handleApiLensProfilesGet);
    server.on("/api/lens-profiles", HTTP_POST,
        emptyBodyReply, NULL, handleApiLensProfilesPost);
    #ifdef INCLUDE_ZONES
    server.on("/zones", HTTP_GET, handleApiZonesGet);            // DFR1154 names; delete = POST {"delete":name}
    server.on("/zones", HTTP_POST,
        emptyBodyReply, NULL, handleApiZonesPost);
    server.on("/roi-mask", HTTP_GET, handleApiRoiGet);
    server.on("/roi-mask", HTTP_POST,
        emptyBodyReply, NULL, handleApiRoiPost);
    server.on("/api/zones", HTTP_GET, handleApiZonesGet);
    server.on("/api/zones", HTTP_POST,
        emptyBodyReply, NULL, handleApiZonesPost);
    server.on("/api/zones", HTTP_DELETE, handleApiZonesDelete);
    server.on("/api/roi", HTTP_GET, handleApiRoiGet);
    server.on("/api/roi", HTTP_POST,
        emptyBodyReply, NULL, handleApiRoiPost);
    #endif

    #ifdef INCLUDE_EVENT_LOG
    server.on("/api/events", HTTP_GET, handleApiEvents);
    server.on("/events", HTTP_GET, handleApiEvents);
    #endif

    #ifdef INCLUDE_SD_CARD
    setupSdRoutes();
    server.on("/sd-list", HTTP_GET, handleSdList);
    server.on("/sd-download", HTTP_GET, handleSdDownload);
    server.on("/save_frame", HTTP_POST, handleSaveFrame);
    #endif
}

static void setupWebSocket() {
    ws.onEvent(onWsEvent);
    // WS broadcast carries only non-secret status (uptime, heap, detection flags).
    // Browsers inconsistently forward cached Basic Auth to the WS upgrade handshake
    // (Safari omits it, Chrome/Firefox depend on version); enforcing auth here
    // leaves the page stuck at "Connecting..." even after a successful HTTP login.
    // Real admin mutations still go through auth-protected POST endpoints.
    server.addHandler(&ws);
}

static void setupStaticFiles() {
    // Serve web UI from LittleFS. Without Cache-Control the browser revalidates
    // every asset on every navigation — five requests to the ESP32 per menu click.
    // A day of caching is fine: the assets only change with a firmware/FS flash,
    // and the handler still answers conditional requests with ETag/304.
    server.serveStatic("/", LittleFS, "/www/")
          .setDefaultFile("index.html")
          .setCacheControl("public, max-age=86400");

    // Handle captive portal redirects
    server.on("/generate_204", HTTP_GET, [](AsyncWebServerRequest* r) {
        r->redirect("http://" + getIPAddress() + "/");
    });
    server.on("/hotspot-detect.html", HTTP_GET, [](AsyncWebServerRequest* r) {
        r->redirect("http://" + getIPAddress() + "/");
    });
    server.on("/fwlink", HTTP_GET, [](AsyncWebServerRequest* r) {
        r->redirect("http://" + getIPAddress() + "/");
    });

    // 404 handler - redirect to index in AP mode
    server.onNotFound([](AsyncWebServerRequest* request) {
        if (isCaptivePortalActive()) {
            request->redirect("http://" + getIPAddress() + "/");
        } else {
            request->send(404, "text/plain", "Not Found");
        }
    });
}

void webServerInit() {
    csrfGenerate();
    setupApiRoutes();
    setupWebSocket();
    setupStaticFiles();

    #ifdef INCLUDE_OTA
    ElegantOTA.begin(&server);
    applyOtaAuth();
    ElegantOTA.onEnd([](bool success) {
        if (success) logNewFirmwareSha();
        else logCapture("[%s] OTA failed\n", TAG);
    });
    logCapture("[%s] OTA enabled at /update (post-flash SHA-256 logged)\n", TAG);
    #endif

    server.begin();
    logCapture("[%s] Web server started on port %d\n", TAG, HTTP_PORT);
}

void webServerStop() {
    server.end();
    logCapture("[%s] Web server stopped\n", TAG);
}

// Call periodically from main loop to broadcast status via WebSocket
void webSocketBroadcastStatus() {
    static unsigned long lastBroadcast = 0;
    if (millis() - lastBroadcast > 2000 && ws.count() > 0) {
        lastBroadcast = millis();
        ws.textAll(buildStatusJson());
        ws.cleanupClients();
    }
}
