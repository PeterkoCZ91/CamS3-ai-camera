#include "system_stats.h"
#include "ws_log.h"
#include <LittleFS.h>
#include <esp_system.h>
#include <esp_core_dump.h>

static const char* TAG = "SysStats";
static const char* STATS_FILE = "/sysstats.bin";

// Magic + version guard the on-flash layout: adding a counter later must not make
// an old file deserialize into garbage.
static const uint32_t STATS_MAGIC   = 0x43533353;  // "CS3S"
static const uint16_t STATS_VERSION = 1;

// Rewriting the file on every health check would wear the flash for no reason;
// the uptime record only needs coarse resolution.
static const unsigned long SAVE_INTERVAL_MS = 10UL * 60UL * 1000UL;

struct StatsFile {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    SystemStats stats;
};

SystemStats sysStats = {};
static unsigned long lastSaveMs = 0;

const char* resetReasonName(uint32_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT_PIN";
        case ESP_RST_SW:        return "SOFTWARE";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "OTHER_WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        case ESP_RST_UNKNOWN:
        default:                return "UNKNOWN";
    }
}

static bool statsLoad() {
    if (!LittleFS.exists(STATS_FILE)) return false;
    File f = LittleFS.open(STATS_FILE, "r");
    if (!f) return false;

    StatsFile sf = {};
    size_t got = f.read((uint8_t*)&sf, sizeof(sf));
    f.close();

    if (got != sizeof(sf) || sf.magic != STATS_MAGIC || sf.version != STATS_VERSION) {
        logCapture("[%s] Stats file unusable (magic/version/size) — starting fresh\n", TAG);
        return false;
    }
    sysStats = sf.stats;
    return true;
}

static bool statsSave() {
    StatsFile sf = { STATS_MAGIC, STATS_VERSION, 0, sysStats };
    // Temp file + rename: a power cut during a direct overwrite left a short file,
    // which statsLoad() rejects, wiping all accumulated restart counters.
    String tmp = String(STATS_FILE) + ".tmp";
    File f = LittleFS.open(tmp, "w");
    if (!f) {
        logCapture("[%s] Cannot open %s for write\n", TAG, tmp.c_str());
        return false;
    }
    size_t written = f.write((const uint8_t*)&sf, sizeof(sf));
    f.close();
    lastSaveMs = millis();
    if (written != sizeof(sf)) { LittleFS.remove(tmp); return false; }
    if (!LittleFS.rename(tmp, STATS_FILE)) { LittleFS.remove(tmp); return false; }
    return true;
}

void systemStatsBegin() {
    statsLoad();  // absent/corrupt file just means we start from zeroes

    uint32_t reason = (uint32_t)esp_reset_reason();
    sysStats.last_reset_reason = reason;
    sysStats.total_restarts++;

    switch (reason) {
        case ESP_RST_POWERON:  sysStats.poweron_restarts++;  break;
        case ESP_RST_BROWNOUT: sysStats.brownout_restarts++; break;
        case ESP_RST_PANIC:    sysStats.panic_restarts++;    break;
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:      sysStats.wdt_restarts++;      break;
        case ESP_RST_SW:       sysStats.sw_restarts++;       break;
        default:               sysStats.other_restarts++;    break;
    }

    statsSave();

    logCapture("[%s] Boot #%lu, reset reason: %s (poweron=%lu brownout=%lu wdt=%lu panic=%lu sw=%lu)\n",
               TAG, (unsigned long)sysStats.total_restarts, resetReasonName(reason),
               (unsigned long)sysStats.poweron_restarts, (unsigned long)sysStats.brownout_restarts,
               (unsigned long)sysStats.wdt_restarts, (unsigned long)sysStats.panic_restarts,
               (unsigned long)sysStats.sw_restarts);

    // A stored core dump means the last panic was captured and can be pulled off
    // the device — say so, otherwise nobody would think to look.
    size_t cdAddr = 0, cdSize = 0;
    if (esp_core_dump_image_get(&cdAddr, &cdSize) == ESP_OK && cdSize > 0) {
        logCapture("[%s] Core dump present in flash: %u bytes at 0x%x\n",
                   TAG, (unsigned)cdSize, (unsigned)cdAddr);
    }
}

void systemStatsTick() {
    uint32_t uptime = millis() / 1000;
    if (uptime <= sysStats.longest_uptime_s) return;

    sysStats.longest_uptime_s = uptime;
    if (lastSaveMs == 0 || millis() - lastSaveMs >= SAVE_INTERVAL_MS) {
        statsSave();
    }
}

void systemStatsToJson(JsonDocument& doc) {
    doc["total_restarts"]     = sysStats.total_restarts;
    doc["reset_reason"]       = resetReasonName(sysStats.last_reset_reason);
    doc["reset_reason_code"]  = sysStats.last_reset_reason;
    doc["poweron_restarts"]   = sysStats.poweron_restarts;
    doc["brownout_restarts"]  = sysStats.brownout_restarts;
    doc["wdt_restarts"]       = sysStats.wdt_restarts;
    doc["panic_restarts"]     = sysStats.panic_restarts;
    doc["sw_restarts"]        = sysStats.sw_restarts;
    doc["other_restarts"]     = sysStats.other_restarts;
    doc["longest_uptime_s"]   = sysStats.longest_uptime_s;

    size_t cdAddr = 0, cdSize = 0;
    bool haveDump = (esp_core_dump_image_get(&cdAddr, &cdSize) == ESP_OK && cdSize > 0);
    doc["coredump_present"]   = haveDump;
    doc["coredump_size"]      = haveDump ? (uint32_t)cdSize : 0;
}

// ---- Per-task CPU / stack report (GET /api/tasks) --------------------------------
//
// Why delta-based: the run-time counters are 32-bit microseconds (esp_timer based,
// CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U32) and wrap every ~71.6 minutes, so a
// "since boot" percentage is meaningless on a device with days of uptime. Instead
// each call is compared with the previous one; unsigned subtraction survives a
// single wrap, and gaps long enough for a second wrap are refused (cpu_pct null).
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#include <math.h>

// Upper bound on tasks we account for. The firmware runs ~20 (IDF + Arduino + ours);
// if there are ever more, uxTaskGetSystemState returns 0 and we report it instead
// of silently showing a partial list.
#define TASK_STATS_MAX 48
// Below the 2^32 us counter wrap (~4295 s) with margin.
#define TASK_STATS_MAX_WINDOW_MS 4000000UL

struct TaskPrevSample {
    UBaseType_t num;       // xTaskNumber: unique per task, unlike names or handles
    uint32_t    runtime;
};

// Previous snapshot. Heap (PSRAM preferred), allocated once on first use, never on
// the async_tcp stack: TASK_STATS_MAX * sizeof(TaskStatus_t) is ~2.5 kB.
static TaskPrevSample* tsPrev = nullptr;
static int      tsPrevCount = 0;
static uint32_t tsPrevTotal = 0;
static uint32_t tsPrevMs = 0;
static bool     tsHavePrev = false;

static const char* taskStateName(eTaskState st) {
    switch (st) {
        case eRunning:   return "running";
        case eReady:     return "ready";
        case eBlocked:   return "blocked";
        case eSuspended: return "suspended";
        case eDeleted:   return "deleted";
        default:         return "invalid";
    }
}

static void* tsAlloc(size_t bytes) {
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(bytes);
}

void taskStatsToJson(JsonDocument& doc) {
    if (!tsPrev) tsPrev = (TaskPrevSample*)tsAlloc(sizeof(TaskPrevSample) * TASK_STATS_MAX);
    UBaseType_t cap = uxTaskGetNumberOfTasks() + 4;   // headroom for tasks created meanwhile
    if (cap > TASK_STATS_MAX) cap = TASK_STATS_MAX;
    TaskStatus_t* st = (TaskStatus_t*)tsAlloc(sizeof(TaskStatus_t) * cap);
    if (!st || !tsPrev) {
        free(st);
        doc["error"] = "out of memory";
        return;
    }

    // Short scheduler-suspended walk over the task lists; no blocking.
    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t n = uxTaskGetSystemState(st, cap, &total);
    uint32_t nowMs = millis();
    if (n == 0) {
        free(st);
        doc["error"] = "too many tasks";
        return;
    }

    const bool usePrev = tsHavePrev && (nowMs - tsPrevMs) < TASK_STATS_MAX_WINDOW_MS &&
                         (uint32_t)(total - tsPrevTotal) > 0;
    const uint32_t dTotal = usePrev ? (uint32_t)(total - tsPrevTotal) : 0;

    doc["window_ms"] = usePrev ? (nowMs - tsPrevMs) : 0;
    doc["task_count"] = (uint32_t)n;
    // Per-task cpu_pct is relative to ONE core: a task pinned to a core tops out at
    // 100, and the sum over all tasks (idle included) is ~100 * number of cores.
    doc["cpu_pct_basis"] = "one core";

    TaskHandle_t idle[portNUM_PROCESSORS];
    for (int c = 0; c < portNUM_PROCESSORS; c++) idle[c] = xTaskGetIdleTaskHandleForCore(c);
    JsonArray idleArr = doc["idle_pct"].to<JsonArray>();
    float idlePct[portNUM_PROCESSORS];
    bool idleKnown[portNUM_PROCESSORS];
    for (int c = 0; c < portNUM_PROCESSORS; c++) { idlePct[c] = 0; idleKnown[c] = false; }

    JsonArray arr = doc["tasks"].to<JsonArray>();
    for (UBaseType_t i = 0; i < n; i++) {
        const TaskStatus_t& t = st[i];
        JsonObject o = arr.add<JsonObject>();
        o["name"] = t.pcTaskName;
        o["core"] = (t.xCoreID == tskNO_AFFINITY) ? -1 : (int)t.xCoreID;
        o["priority"] = (uint32_t)t.uxCurrentPriority;
        o["base_priority"] = (uint32_t)t.uxBasePriority;
        o["state"] = taskStateName(t.eCurrentState);
        // ESP-IDF stacks are counted in bytes (StackType_t is uint8_t).
        o["stack_free_min"] = (uint32_t)t.usStackHighWaterMark;
        // PSRAM stacks matter for the "no flash access from this task" rule.
        o["stack_in_psram"] = esp_ptr_external_ram(t.pxStackBase);

        bool found = false;
        uint32_t dRun = 0;
        if (usePrev) {
            for (int k = 0; k < tsPrevCount; k++) {
                if (tsPrev[k].num == t.xTaskNumber) {
                    dRun = (uint32_t)t.ulRunTimeCounter - tsPrev[k].runtime;
                    found = true;
                    break;
                }
            }
        }
        if (found && dTotal > 0) {
            float pct = (float)dRun * 100.0f / (float)dTotal;
            o["cpu_pct"] = roundf(pct * 10.0f) / 10.0f;
            for (int c = 0; c < portNUM_PROCESSORS; c++) {
                if (t.xHandle == idle[c]) { idlePct[c] = pct; idleKnown[c] = true; }
            }
        } else {
            o["cpu_pct"] = nullptr;   // new task, or no previous snapshot to diff against
        }
    }
    for (int c = 0; c < portNUM_PROCESSORS; c++) {
        if (idleKnown[c]) idleArr.add(roundf(idlePct[c] * 10.0f) / 10.0f);
        else idleArr.add(nullptr);
    }

    // Keep this snapshot for the next call.
    int keep = (int)n < TASK_STATS_MAX ? (int)n : TASK_STATS_MAX;
    for (int k = 0; k < keep; k++) {
        tsPrev[k].num = st[k].xTaskNumber;
        tsPrev[k].runtime = (uint32_t)st[k].ulRunTimeCounter;
    }
    tsPrevCount = keep;
    tsPrevTotal = (uint32_t)total;
    tsPrevMs = nowMs;
    tsHavePrev = true;
    free(st);
}
