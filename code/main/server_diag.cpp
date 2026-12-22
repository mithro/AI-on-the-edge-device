// Bench diagnostics for the WiFi packet loss hunt: see server_diag.h and docs-fork/wifi-in-flash.md
// ("Bench diagnostics").
//
// No %lld / %llu / PRI*64 here: the ROM printf (CONFIG_NEWLIB_NANO_FORMAT) has no 64-bit conversions
// (fmt_int64.h). No esp_err_to_name(): CONFIG_ESP_ERR_TO_NAME_LOOKUP=n makes it "UNKNOWN ERROR" for every
// code (diag_err_name.h).
#include "server_diag.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "sdkconfig.h"

#include "ClassControllCamera.h"
#include "ClassLogFile.h"
#include "basic_auth.h"
#include "connect_wlan.h"
#include "diag_err_name.h"
#include "fmt_int64.h"
#include "sd_partitions.h"
#include "server_GPIO.h"
#include "server_camera.h"
#include "time_sntp.h"

#include "../include/defines.h"

static const char *TAG = "DIAG";

static void json_escape_append(std::string &out, const char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out += '\\';
            out += (char)c;
        } else if (c < 0x20 || c >= 0x7f) {
            char esc[8];
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            out += esc;
        } else {
            out += (char)c;
        }
    }
}

// Appends printf output (only %d %u %x %s %ld %lu: see the top of this file)
static void appendf(std::string &out, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void appendf(std::string &out, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n < sizeof(buf)) {
        out.append(buf, (size_t)n);
        return;
    }
    std::string big((size_t)n + 1, '\0');   // longer than buf: format again into a big enough buffer
    va_start(ap, fmt);
    vsnprintf(&big[0], big.size(), fmt, ap);
    va_end(ap);
    out.append(big.c_str(), (size_t)n);
}

static void append_err(std::string &out, const char *key, esp_err_t err)
{
    char name[DIAG_ERR_NAME_LEN];
    appendf(out, "\"%s\":\"%s\",\"%s_code\":%d", key, diag_err_name(err, name), key, (int)err);
}

static esp_err_t send_json(httpd_req_t *req, const std::string &out)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out.c_str(), out.length());
}

// Query string of the request ("" if none); false: the query could not be read
static bool get_query(httpd_req_t *req, std::string &query)
{
    query.clear();
    size_t len = httpd_req_get_url_query_len(req);
    if (len == 0) {
        return true;
    }
    query.assign(len + 1, '\0');
    if (httpd_req_get_url_query_str(req, &query[0], query.size()) != ESP_OK) {
        return false;
    }
    query.resize(strlen(query.c_str()));
    return true;
}

// Value of key in the query: 1 found (in val), 0 absent, -1 present but unreadable (too long)
static int query_value(const std::string &query, const char *key, char *val, size_t val_len)
{
    if (query.empty()) {
        return 0;
    }
    esp_err_t err = httpd_query_key_value(query.c_str(), key, val, val_len);
    if (err == ESP_ERR_NOT_FOUND) {
        return 0;
    }
    return err == ESP_OK ? 1 : -1;
}


/* ------------------------------------------------------------------------------------------------------------------
 * GET /api/v1/tasks[?window_ms=N]
 *
 * Per task: CPU time in the window (two uxTaskGetSystemState() snapshots N ms apart, default 1000, 0..10000; 0 = since
 * boot, which wraps every 71.6 min with the 32-bit microsecond counter), core affinity, current and base priority,
 * state and the stack high-water mark (minimum free stack since the task started, bytes). Per core: idle share.
 * cpu_permille is per mille of one core (all tasks add up to about 2000 on the two cores). The counters advance at
 * context switches, so a task that has not left the CPU since the window started is under-counted. The request
 * holds this httpd task (core 1) for the window. Needs CONFIG_FREERTOS_USE_TRACE_FACILITY and
 * CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS (sdkconfig.defaults), else 501. */

#if defined(CONFIG_FREERTOS_USE_TRACE_FACILITY) && defined(CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS)

struct TaskSnapshot {
    TaskStatus_t *tasks = nullptr;
    UBaseType_t count = 0;
    configRUN_TIME_COUNTER_TYPE total = 0;   // portGET_RUN_TIME_COUNTER_VALUE(): esp_timer microseconds
    // Task names copied right after the snapshot: tasks[i].pcTaskName points into the task's TCB, which is freed
    // if the task is deleted before the reply is built
    std::vector<std::string> names;
    TaskSnapshot() = default;
    TaskSnapshot(const TaskSnapshot &) = delete;
    TaskSnapshot &operator=(const TaskSnapshot &) = delete;
    ~TaskSnapshot() { free(tasks); }
};

static bool take_snapshot(TaskSnapshot &s)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        UBaseType_t cap = uxTaskGetNumberOfTasks() + 4;   // room for tasks created meanwhile
        free(s.tasks);
        s.tasks = static_cast<TaskStatus_t *>(malloc(cap * sizeof(TaskStatus_t)));
        if (!s.tasks) {
            s.count = 0;
            return false;
        }
        s.count = uxTaskGetSystemState(s.tasks, cap, &s.total);   // 0: array too small
        if (s.count > 0) {
            s.names.assign(s.count, std::string());
            for (UBaseType_t i = 0; i < s.count; i++) {
                const char *n = s.tasks[i].pcTaskName;
                if (n) {
                    s.names[i].assign(n, strnlen(n, configMAX_TASK_NAME_LEN));
                }
                s.tasks[i].pcTaskName = nullptr;   // use names[i]
            }
            return true;
        }
    }
    return false;
}

static const char *task_state_name(eTaskState st)
{
    switch (st) {
        case eRunning:   return "running";
        case eReady:     return "ready";
        case eBlocked:   return "blocked";
        case eSuspended: return "suspended";
        case eDeleted:   return "deleted";
        default:         return "invalid";
    }
}

static unsigned permille(uint32_t part, uint32_t whole)
{
    return whole ? (unsigned)(((uint64_t)part * 1000u + whole / 2) / whole) : 0u;
}

static esp_err_t tasks_api_handler(httpd_req_t *req)
{
    std::string query;
    if (!get_query(req, query)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid query string");
    }
    int window_ms = 1000;
    char val[12];
    int q = query_value(query, "window_ms", val, sizeof(val));
    if (q != 0) {
        char *end = nullptr;
        long v = (q > 0) ? strtol(val, &end, 10) : -1;
        if (q < 0 || end == val || *end != '\0' || v < 0 || v > 10000) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "window_ms: 0 (since boot) to 10000");
        }
        window_ms = (int)v;
    }

    TaskSnapshot first;
    TaskSnapshot second;
    if (window_ms > 0) {
        if (!take_snapshot(first)) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        }
        vTaskDelay(pdMS_TO_TICKS(window_ms));
    }
    if (!take_snapshot(second)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    }

    // Time and per-task counters in the window (unsigned differences: right across one 32-bit wrap)
    const uint32_t span = (uint32_t)(second.total - (window_ms > 0 ? first.total : 0));
    std::vector<uint32_t> run(second.count, 0);
    std::vector<bool> fresh(second.count, false);
    for (UBaseType_t i = 0; i < second.count; i++) {
        const TaskStatus_t &t = second.tasks[i];
        uint32_t before = 0;
        bool found = (window_ms == 0);
        for (UBaseType_t j = 0; !found && j < first.count; j++) {
            if (first.tasks[j].xHandle == t.xHandle && first.tasks[j].xTaskNumber == t.xTaskNumber) {
                before = (uint32_t)first.tasks[j].ulRunTimeCounter;
                found = true;
            }
        }
        run[i] = (uint32_t)t.ulRunTimeCounter - before;
        fresh[i] = !found;   // created in the window: its whole counter counts
    }
    std::vector<UBaseType_t> order(second.count);
    for (UBaseType_t i = 0; i < second.count; i++) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&run](UBaseType_t a, UBaseType_t b) { return run[a] > run[b]; });

    std::string out;
    out.reserve(256 + (size_t)second.count * 200);
    char up[FMT_INT64_LEN];
    appendf(out, "{\"window_ms\":%d,\"measured_us\":%lu,\"counter\":\"esp_timer us, %u bit\",\"uptime_s\":%s,"
            "\"task_count\":%u,\"cores\":[",
            window_ms, (unsigned long)span, (unsigned)(sizeof(configRUN_TIME_COUNTER_TYPE) * 8),
            fmt_i64(up, esp_timer_get_time() / 1000000), (unsigned)second.count);
    for (int core = 0; core < configNUMBER_OF_CORES; core++) {
        TaskHandle_t idle = xTaskGetIdleTaskHandleForCore(core);
        uint32_t idle_run = 0;
        for (UBaseType_t i = 0; i < second.count; i++) {
            if (second.tasks[i].xHandle == idle) {
                idle_run = run[i];
            }
        }
        unsigned idle_pm = std::min(permille(idle_run, span), 1000u);
        appendf(out, "%s{\"core\":%d,\"idle_permille\":%u,\"busy_permille\":%u}", core ? "," : "", core, idle_pm,
                1000u - idle_pm);
    }
    out += "],\"tasks\":[";
    for (UBaseType_t k = 0; k < second.count; k++) {
        const UBaseType_t i = order[k];
        const TaskStatus_t &t = second.tasks[i];
        out += k ? ",{\"name\":\"" : "{\"name\":\"";
        json_escape_append(out, second.names[i].c_str());
        out += "\",\"core\":";
#if configTASKLIST_INCLUDE_COREID
        if (t.xCoreID == tskNO_AFFINITY) {
            out += "\"any\"";
        } else {
            appendf(out, "%d", (int)t.xCoreID);
        }
#else
        out += "\"unknown\"";   // needs CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID
#endif
        appendf(out, ",\"prio\":%u,\"base_prio\":%u,\"state\":\"%s\",\"run_us\":%lu,\"cpu_permille\":%u,"
                "\"stack_min_free_bytes\":%lu,\"num\":%u%s}",
                (unsigned)t.uxCurrentPriority, (unsigned)t.uxBasePriority, task_state_name(t.eCurrentState),
                (unsigned long)run[i], permille(run[i], span), (unsigned long)t.usStackHighWaterMark,
                (unsigned)t.xTaskNumber, fresh[i] ? ",\"new_in_window\":true" : "");
    }
    out += "]}";
    return send_json(req, out);
}

#else

static esp_err_t tasks_api_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "501 Not Implemented");
    return send_json(req, "{\"error\":\"built without CONFIG_FREERTOS_USE_TRACE_FACILITY and "
                          "CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS\"}");
}

#endif


/* ------------------------------------------------------------------------------------------------------------------
 * GET /api/v1/diag[?camera=deinit|init&xclk_mhz=8|10|20&camera_idle=off|light|full&wake_settle_ms=auto|N&burst=N
 *                  &sd=unmount&led=off&mdns=off&sntp=off]
 *
 * Without parameters: reads only. The state of the parts that could disturb WiFi: camera (XCLK frequency, LEDC
 * timer / channel, initialised), SDMMC host (frequency, bus width, flags, pull-ups), flash LED (LEDC on FLASH_GPIO),
 * mDNS, SNTP, httpd.
 * Each parameter changes state until reboot (camera=init undoes camera=deinit) and is guarded like /api/v1/wifi?ps=
 * and /reboot: basic auth if set, else the Host header must name this device (basic_auth_host_ok()). Several may be
 * given; they run in the order camera, xclk_mhz, camera_idle, wake_settle_ms, burst, sd, led, mdns, sntp, and
 * "actions" says what each did and its error codes.
 * Unknown values: 400, nothing changed. The web server itself cannot be switched off (it serves this request).
 *   camera=deinit  waits for a running capture (camera lock, up to 20 s, else ESP_ERR_TIMEOUT and nothing changed),
 *                  then esp_camera_deinit() (I2S DMA, frame buffers, XCLK LEDC channel stopped) + XCLK LEDC timer
 *                  paused. Until camera=init: every capture (flow round, /capture, /stream, ...) returns an error
 *                  with one log line and no reboot; the flow rounds go on with an empty image
 *   camera=init    under the camera lock: PowerResetCamera() + Camera.InitCam() (the boot path, XCLK timer resumed,
 *                  the configured sensor settings applied again) + one frame grab; the camera then runs until
 *                  the next capture powers it down (idle power-down on). Power reset and init run under the
 *                  camera wake-in-progress marker (a crash there counts as a failed camera wake at the next boot)
 *   xclk_mhz=N     camera clock 8, 10 or 20 MHz until reboot (wins over config.ini CamXclkFreq and the camera
 *                  wake reboot-loop guard): a running camera is re-initialised now at N MHz ("applied":"now"), a
 *                  powered-down one uses it at the next wake ("next_wake")
 *   camera_idle=   idle power-down mode between captures until reboot (wins over config.ini CameraPowerDownIdle and
 *                  the reboot-loop guard); a sleeping camera is woken first, then:
 *                  full (config.ini default): PWDN high, driver deinitialised (XCLK stopped, GPIO0 low, LEDC timer
 *                  paused; esp_camera_init() at each wake); powered down now unless a stream runs.
 *                  light: capture stopped, PWDN high, XCLK stopped; driver, buffers, task and SCCB kept. On the
 *                  OV2640 tested every light wake found the registers lost and fell back to a full re-init (slower).
 *                  off: the camera stays running (as stock v16.1.0). on: light (older bench scripts; config.ini
 *                  reads true / on as full)
 *   wake_settle_ms= wait from a wake to the first frame of a capture: 0..10000 ms, or auto (cameraWakeSettleMs():
 *                  1000 ms at 20 MHz scaled by 20 / XCLK MHz: 2000 ms at 10 MHz), until reboot
 *   burst=N        N (1..30) frames back to back under the camera lock (wakes the camera first, no settle wait,
 *                  flash LED not switched on, powered down after if idle power-down is on): wake_ms, total_ms and
 *                  per frame the esp_camera_fb_get() time and JPEG size (the first frame may be one queued
 *                  before, also before a light power-down: about 0 ms). Stops at the first frame that does not
 *                  come (4 s)
 *   sd=unmount     card marked failed (every partition reads as unmounted, FatFS calls fail: STA_NOINIT; no
 *                  flush, no card writes; volumes and VFS paths stay registered so no task uses freed memory),
 *                  then SDMMC host deinit (card + module clock stopped) and the slot pins reset to GPIO inputs:
 *                  no SDMMC signals on the pins; until reboot. result ESP_ERR_TIMEOUT: a card access held the
 *                  card for 30 s; the card is disabled but the host still runs (sd=unmount again finishes it).
 *                  See sd_partitions_diag_shutdown()
 *   led=off        flash LED off until reboot: its LEDC channel stopped (output low) and its LEDC timer paused;
 *                  Camera.LightOnOff() (flow, captures, /lighton) does nothing from then on
 *   mdns=off       mdns_free(), no mDNS until reboot
 *   sntp=off       esp_netif_sntp_deinit(), no SNTP until reboot */

struct DiagRequest {
    const char *key;
    char value[12];
    int present;   // query_value(): 1, 0, -1
};

static void diag_camera(std::string &out, bool init)
{
    if (!init) {
        esp_err_t pause_err = ESP_ERR_INVALID_STATE;
        const bool was = Camera.getCameraInitSuccessful();
        esp_err_t err = Camera.DeinitCam(&pause_err);
        appendf(out, "{\"param\":\"camera\",\"value\":\"deinit\",\"was_initialised\":%s,", was ? "true" : "false");
        append_err(out, "deinit_result", err);
        out += ",";
        append_err(out, "xclk_timer_pause_result", pause_err);
        out += "}";
        return;
    }
    // Camera lock (recursive) over the power reset too: a running capture ends first, none starts meanwhile
    esp_err_t err = ESP_ERR_TIMEOUT;
    bool fb_ok = false;
    {
        CameraLockGuard lock;
        if (lock.locked()) {
            {
                // A runtime re-init: a crash in the power reset or the init counts as a failed camera wake
                WakeInProgress marker;
                PowerResetCamera();   // as at boot (main.cpp): power down line low-high-low, 2 s
                err = Camera.InitCam();
            }
            if (err == ESP_OK) {
                fb_ok = Camera.testCamera();
            }
        }
    }
    LogFile.WriteToFile(err == ESP_OK ? ESP_LOG_INFO : ESP_LOG_ERROR, TAG,
                        std::string("Camera init via /api/v1/diag: ") + (err == ESP_OK ? "OK" : "failed") +
                        (err == ESP_OK ? (fb_ok ? ", frame grab OK" : ", frame grab failed") : ""));
    out += "{\"param\":\"camera\",\"value\":\"init\",";
    append_err(out, "init_result", err);
    appendf(out, ",\"frame_grab_ok\":%s}", fb_ok ? "true" : "false");
}

static bool parse_int(const char *val, long lo, long hi, long *out)
{
    char *end = nullptr;
    long v = strtol(val, &end, 10);
    if (end == val || *end != '\0' || v < lo || v > hi) {
        return false;
    }
    *out = v;
    return true;
}

static void diag_xclk(std::string &out, int mhz)
{
    bool now = false;
    esp_err_t err = Camera.SetXclkMHz(mhz, true, &now);
    LogFile.WriteToFile(err == ESP_OK ? ESP_LOG_INFO : ESP_LOG_ERROR, TAG,
                        "Camera XCLK " + std::to_string(mhz) + " MHz via /api/v1/diag" +
                            (err == ESP_OK ? (now ? ", camera re-initialised" : ", used at the next wake") : ", failed"));
    appendf(out, "{\"param\":\"xclk_mhz\",\"value\":%d,", mhz);
    append_err(out, "result", err);
    appendf(out, ",\"applied\":\"%s\"}", now ? "now" : "next_wake");
}

static void diag_camera_idle(std::string &out, int mode)
{
    esp_err_t err = Camera.SetIdlePowerDownOverride(mode);
    LogFile.WriteToFile(err == ESP_OK ? ESP_LOG_INFO : ESP_LOG_ERROR, TAG,
                        std::string("Camera idle power-down ") + cameraIdleModeName(mode) + " via /api/v1/diag" +
                            (err == ESP_OK ? "" : " (camera wake failed)"));
    appendf(out, "{\"param\":\"camera_idle\",\"value\":\"%s\",", cameraIdleModeName(mode));
    append_err(out, "result", err);
    out += "}";
}

static void diag_burst(std::string &out, int n)
{
    camera_burst_frame_t frames[CAMERA_BURST_MAX];
    int wake_ms = 0;
    int total_ms = 0;
    esp_err_t err = Camera.DiagBurst(n, frames, &wake_ms, &total_ms);
    appendf(out, "{\"param\":\"burst\",\"value\":%d,", n);
    append_err(out, "result", err);
    appendf(out, ",\"wake_ms\":%d,\"total_ms\":%d,\"frames\":[", wake_ms, total_ms);
    for (int i = 0; i < n; i++) {
        appendf(out, "%s{\"ms\":%lu,\"bytes\":%lu}", i ? "," : "", (unsigned long)frames[i].ms,
                (unsigned long)frames[i].bytes);
    }
    out += "]}";
}

static void diag_sd_unmount(std::string &out)
{
    int disabled = 0;
    int pins = 0;
    esp_err_t host_err = ESP_ERR_INVALID_STATE;
    esp_err_t err = sd_partitions_diag_shutdown(&disabled, &host_err, &pins);
    LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                        err == ESP_OK ? "SD card disabled, SDMMC host shut down via /api/v1/diag (" +
                                            std::to_string(disabled) + " partitions), until reboot"
                                      : std::string("SD card disabled via /api/v1/diag, but the card was busy: "
                                                    "SDMMC host still running (try sd=unmount again)"));
    out += "{\"param\":\"sd\",\"value\":\"unmount\",";
    append_err(out, "result", err);
    appendf(out, ",\"partitions_disabled\":%d,", disabled);
    append_err(out, "host_deinit_result", host_err);
    appendf(out, ",\"pins_reset\":%d}", pins);
}

static void diag_led_off(std::string &out)
{
    out += "{\"param\":\"led\",\"value\":\"off\",";
    Camera.SetFlashLightDiagOff();   // first: LightOnOff() (flow, captures, /lighton) no longer touches the LED
    GpioHandler *gpioHandler = gpio_handler_get();
    const bool via_gpio_handler = (gpioHandler != NULL) && gpioHandler->isEnabled();
    if (via_gpio_handler) {
        gpioHandler->flashLightEnable(false);   // a flash LED configured in [GPIO]
    }
    appendf(out, "\"gpio_handler_flash_off\":%s,", via_gpio_handler ? "true" : "false");
#ifdef USE_PWM_LEDFLASH
    esp_err_t stop_err = ledc_stop(LEDC_MODE, LEDC_CHANNEL, 0);   // output held low
    esp_err_t pause_err = ledc_timer_pause(LEDC_MODE, LEDC_TIMER);
    append_err(out, "ledc_stop_result", stop_err);
    out += ",";
    append_err(out, "ledc_timer_pause_result", pause_err);
#else
    esp_err_t err = gpio_set_level(FLASH_GPIO, 0);
    append_err(out, "gpio_set_level_result", err);
#endif
    out += "}";
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Flash LED PWM stopped via /api/v1/diag, until reboot");
}

static void diag_status(std::string &out)
{
    char up[FMT_INT64_LEN];

    // Camera
    const camera_config_t *cfg = Camera.GetCameraConfig();
    int sensor_pid = -1;
    bool driver_running = false;
    bool lock_ok = false;
    {
        CameraLockGuard lock(pdMS_TO_TICKS(2000));   // the sensor is freed by esp_camera_deinit()
        lock_ok = lock.locked();
        if (lock_ok) {
            sensor_t *sensor = esp_camera_sensor_get();
            driver_running = (sensor != NULL);
            sensor_pid = sensor ? (int)sensor->id.PID : -1;
        }
    }
    appendf(out, "\"camera\":{\"initialised\":%s,\"deinit_on_purpose\":%s,\"driver_running\":%s,\"sensor_pid\":%d,",
            Camera.getCameraInitSuccessful() ? "true" : "false", Camera.isDeinitialisedOnPurpose() ? "true" : "false",
            lock_ok ? (driver_running ? "true" : "false") : "\"busy\"", sensor_pid);
    appendf(out, "\"xclk_hz_configured\":%d,\"xclk_ledc_timer_hz\":%lu,\"xclk_gpio\":%d,\"xclk_ledc_timer\":%d,"
            "\"xclk_ledc_channel\":%d,\"xclk_ledc_duty\":%ld,",
            cfg->xclk_freq_hz, (unsigned long)ledc_get_freq(LEDC_LOW_SPEED_MODE, cfg->ledc_timer), (int)cfg->pin_xclk,
            (int)cfg->ledc_timer, (int)cfg->ledc_channel,
            (long)(int32_t)ledc_get_duty(LEDC_LOW_SPEED_MODE, cfg->ledc_channel));
    appendf(out, "\"fb_count\":%u,\"fb_in_psram\":%s,\"grab_mode\":%d,\"pixel_format\":%d,\"frame_size\":%d,"
            "\"jpeg_quality\":%d,\"pwdn_gpio\":%d,\"pwdn_level\":%d,",
            (unsigned)cfg->fb_count, cfg->fb_location == CAMERA_FB_IN_PSRAM ? "true" : "false", (int)cfg->grab_mode,
            (int)cfg->pixel_format, (int)cfg->frame_size, cfg->jpeg_quality, (int)cfg->pin_pwdn,
            cfg->pin_pwdn >= 0 ? gpio_get_level((gpio_num_t)cfg->pin_pwdn) : -1);
    camera_idle_status_t idle;
    Camera.GetIdleStatus(&idle);
    appendf(out, "\"xclk_mhz\":%d,\"xclk_mhz_config\":%d,\"xclk_mhz_override\":%d,\"xclk_mhz_running\":%d,",
            idle.xclkMhz, idle.xclkMhzConfig, idle.xclkMhzOverride, idle.xclkMhzRunning);
    appendf(out, "\"idle_power_down\":{\"mode\":\"%s\",\"configured\":\"%s\",\"override\":\"%s\",\"driver_up\":%s,"
            "\"asleep\":\"%s\",\"streams\":%d,\"settle_ms\":%d,\"settle_override_ms\":%d,\"wakes\":%lu,"
            "\"light_wakes\":%lu,\"light_wake_fallbacks\":%lu,\"light_wake_regs_lost\":%lu,"
            "\"wake_failures\":%lu,\"sleeps\":%lu,\"last_wake_ms\":%d,\"max_wake_ms\":%d,",
            cameraIdleModeName(idle.idleMode), cameraIdleModeName(idle.idleConfigured),
            idle.idleOverride < 0 ? "none" : cameraIdleModeName(idle.idleOverride), idle.driverUp ? "true" : "false",
            idle.asleep == CAMERA_IDLE_OFF ? "no" : cameraIdleModeName(idle.asleep), idle.streams, idle.settleMs,
            idle.settleOverrideMs, (unsigned long)idle.wakes, (unsigned long)idle.lightWakes,
            (unsigned long)idle.lightWakeFallbacks, (unsigned long)idle.lightWakeRegsLost,
            (unsigned long)idle.wakeFailures, (unsigned long)idle.sleeps, idle.lastWakeMs, idle.maxWakeMs);
    appendf(out, "\"preview_pending\":%s,\"reboot_guard\":{\"fallback_camera_on\":%s,\"fallback_xclk_mhz\":%d,\"probation\":%s,"
            "\"wake_reboots_at_boot\":%lu,\"guard_reboot_at_boot\":%s,\"crash_reset_at_boot\":%s,"
            "\"wake_crash_at_boot\":%s,\"reset_reason_at_boot\":%d,\"flow_wake_fails_in_row\":%d}}},",
            idle.previewPending ? "true" : "false", idle.fallback ? "true" : "false", CAMERA_XCLK_MHZ_FALLBACK,
            idle.probation ? "true" : "false", (unsigned long)idle.guardRebootsAtBoot,
            idle.guardRebootAtBoot ? "true" : "false", idle.crashResetAtBoot ? "true" : "false",
            idle.wakeCrashAtBoot ? "true" : "false", idle.resetReasonAtBoot, idle.flowWakeFailsInRow);

    // SDMMC host
    sd_partitions_host_diag_t sd;
    sd_partitions_host_diag(&sd);
    appendf(out, "\"sdmmc\":{\"config_known\":%s,\"host_running\":%s,\"shut_down_by_diag\":%s,\"card_present\":%s,"
            "\"card_failed\":%s,",
            sd.config_known ? "true" : "false", sd.host_up ? "true" : "false", sd.diag_shutdown ? "true" : "false",
            sd.card_present ? "true" : "false", sd.card_failed ? "true" : "false");
    append_err(out, "init_result", sd.init_err);
    appendf(out, ",\"slot\":%d,\"max_freq_khz\":%d,\"real_freq_khz\":%d,\"card_max_freq_khz\":%d,"
            "\"bus_width_configured\":%d,\"bus_width_in_use\":%d,\"card_bus_width\":%d,\"card_ddr\":%s,",
            sd.slot, sd.host_max_freq_khz, sd.real_freq_khz, sd.card_max_freq_khz, sd.slot_width,
            sd.slot_width_in_use, sd.card_bus_width, sd.card_is_ddr ? "true" : "false");
    appendf(out, "\"host_flags\":\"0x%lx\",\"slot_flags\":\"0x%lx\",\"internal_pullups\":%s,\"d3_extra_pullup\":%s,"
            "\"gpio\":{\"clk\":%d,\"cmd\":%d,\"d0\":%d,\"d1\":%d,\"d2\":%d,\"d3\":%d}},",
            (unsigned long)sd.host_flags, (unsigned long)sd.slot_flags, sd.internal_pullup ? "true" : "false",
            sd.config_known ? "true" : "false",   // init_card(): gpio_set_pull_mode(D3) for AI-Thinker clones
            sd.gpio_clk, sd.gpio_cmd, sd.gpio_d0, sd.gpio_d1, sd.gpio_d2, sd.gpio_d3);

    // Flash LED
#ifdef USE_PWM_LEDFLASH
    GpioHandler *gpioHandler = gpio_handler_get();
    appendf(out, "\"flash_led\":{\"gpio\":%d,\"pwm\":true,\"ledc_timer\":%d,\"ledc_channel\":%d,\"ledc_timer_hz\":%lu,"
            "\"ledc_duty\":%ld,\"intensity\":%d,\"gpio_handler_enabled\":%s,\"shares_sd_d1\":%s,",
            (int)FLASH_GPIO, (int)LEDC_TIMER, (int)LEDC_CHANNEL, (unsigned long)ledc_get_freq(LEDC_MODE, LEDC_TIMER),
            (long)(int32_t)ledc_get_duty(LEDC_MODE, LEDC_CHANNEL), Camera.LedIntensity,
            (gpioHandler != NULL && gpioHandler->isEnabled()) ? "true" : "false",
            ((int)FLASH_GPIO == (int)GPIO_SDCARD_D1) ? "true" : "false");
#else
    appendf(out, "\"flash_led\":{\"gpio\":%d,\"pwm\":false,\"level\":%d,", (int)FLASH_GPIO,
            gpio_get_level(FLASH_GPIO));
#endif
    appendf(out, "\"held_off_by_diag\":%s},", Camera.isFlashLightDiagOff() ? "true" : "false");

    appendf(out, "\"mdns\":{\"running\":%s},\"sntp\":{\"enabled\":%s},"
            "\"httpd\":{\"running\":true,\"switchable\":false},",
            WlanMdnsRunning() ? "true" : "false", esp_sntp_enabled() ? "true" : "false");
    appendf(out, "\"heap_internal_free\":%u,\"heap_internal_largest\":%u,\"heap_dma_largest\":%u,\"psram_free\":%u,"
            "\"uptime_s\":%s",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),   // the camera wake needs 32 KB DMA
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), fmt_i64(up, esp_timer_get_time() / 1000000));
}

static esp_err_t diag_api_handler(httpd_req_t *req)
{
    std::string query;
    if (!get_query(req, query)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid query string");
    }
    DiagRequest camera = {"camera", {}, 0};
    DiagRequest xclk = {"xclk_mhz", {}, 0};
    DiagRequest idle = {"camera_idle", {}, 0};
    DiagRequest settle = {"wake_settle_ms", {}, 0};
    DiagRequest burst = {"burst", {}, 0};
    DiagRequest sd = {"sd", {}, 0};
    DiagRequest led = {"led", {}, 0};
    DiagRequest mdns = {"mdns", {}, 0};
    DiagRequest sntp = {"sntp", {}, 0};
    DiagRequest *all[] = {&camera, &xclk, &idle, &settle, &burst, &sd, &led, &mdns, &sntp};
    bool any = false;
    for (DiagRequest *r : all) {
        r->present = query_value(query, r->key, r->value, sizeof(r->value));
        any = any || (r->present != 0);
    }
    if (any && !basic_auth_host_ok(req)) {
        return basic_auth_send_host_rejected(req);
    }
    // Check every value before changing anything
    long xclk_mhz = 0;
    long settle_ms = -1;
    long burst_n = 0;
    int idle_mode = -1;
    if (idle.present > 0) {
        // off|light|full; on = light (older bench scripts). Not true/false: those are only for config.ini
        idle_mode = (strcmp(idle.value, "on") == 0) ? CAMERA_IDLE_LIGHT
                    : (strcmp(idle.value, "off") == 0) ? CAMERA_IDLE_OFF
                    : (strcmp(idle.value, "light") == 0) ? CAMERA_IDLE_LIGHT
                    : (strcmp(idle.value, "full") == 0) ? CAMERA_IDLE_FULL : -1;
    }
    const bool bad_cam = (xclk.present < 0) ||
                         (xclk.present > 0 && !(parse_int(xclk.value, 8, 20, &xclk_mhz) && cameraXclkMhzValid(xclk_mhz))) ||
                         (idle.present < 0) || (idle.present > 0 && idle_mode < 0) ||
                         (settle.present < 0) ||
                         (settle.present > 0 && strcmp(settle.value, "auto") != 0 &&
                          !parse_int(settle.value, 0, 10000, &settle_ms)) ||
                         (burst.present < 0) ||
                         (burst.present > 0 && !parse_int(burst.value, 1, CAMERA_BURST_MAX, &burst_n));
    const bool bad = bad_cam || (camera.present < 0) || (camera.present > 0 && strcmp(camera.value, "deinit") != 0 &&
                                                strcmp(camera.value, "init") != 0) ||
                     (sd.present < 0) || (sd.present > 0 && strcmp(sd.value, "unmount") != 0) ||
                     (led.present < 0) || (led.present > 0 && strcmp(led.value, "off") != 0) ||
                     (mdns.present < 0) || (mdns.present > 0 && strcmp(mdns.value, "off") != 0) ||
                     (sntp.present < 0) || (sntp.present > 0 && strcmp(sntp.value, "off") != 0);
    if (bad) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "values: camera=deinit|init, xclk_mhz=8|10|20, camera_idle=off|light|full, "
                                   "wake_settle_ms=auto|0..10000, burst=1..30, sd=unmount, led=off, mdns=off, sntp=off");
    }

    std::string out = "{\"actions\":[";
    bool first = true;
    auto sep = [&out, &first]() {
        if (!first) {
            out += ",";
        }
        first = false;
    };
    if (camera.present > 0) {
        sep();
        diag_camera(out, strcmp(camera.value, "init") == 0);
    }
    if (xclk.present > 0) {
        sep();
        diag_xclk(out, (int)xclk_mhz);
    }
    if (idle.present > 0) {
        sep();
        diag_camera_idle(out, idle_mode);
    }
    if (settle.present > 0) {
        sep();
        Camera.SetWakeSettleOverride(strcmp(settle.value, "auto") == 0 ? -1 : (int)settle_ms);
        if (strcmp(settle.value, "auto") == 0) {
            out += "{\"param\":\"wake_settle_ms\",\"value\":\"auto\"}";
        } else {
            appendf(out, "{\"param\":\"wake_settle_ms\",\"value\":%d}", (int)settle_ms);
        }
    }
    if (burst.present > 0) {
        sep();
        diag_burst(out, (int)burst_n);
    }
    if (sd.present > 0) {
        sep();
        diag_sd_unmount(out);
    }
    if (led.present > 0) {
        sep();
        diag_led_off(out);
    }
    if (mdns.present > 0) {
        sep();
        appendf(out, "{\"param\":\"mdns\",\"value\":\"off\",\"was_running\":%s}", WlanDiagMdnsOff() ? "true" : "false");
    }
    if (sntp.present > 0) {
        sep();
        appendf(out, "{\"param\":\"sntp\",\"value\":\"off\",\"was_running\":%s}",
                time_sntp_diag_stop() ? "true" : "false");
    }
    out += "],";
    diag_status(out);
    out += "}";
    return send_json(req, out);
}


void register_server_diag_uri(httpd_handle_t server)
{
    httpd_uri_t tasks_uri = {};
    tasks_uri.uri = "/api/v1/tasks";
    tasks_uri.method = HTTP_GET;
    tasks_uri.handler = APPLY_BASIC_AUTH_FILTER(tasks_api_handler);
    if (httpd_register_uri_handler(server, &tasks_uri) != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Cannot register /api/v1/tasks (raise max_uri_handlers?)");
    }

    // Read-only without parameters; with parameters the handler checks basic_auth_host_ok() (as /api/v1/wifi?ps=)
    httpd_uri_t diag_uri = {};
    diag_uri.uri = "/api/v1/diag";
    diag_uri.method = HTTP_GET;
    diag_uri.handler = APPLY_BASIC_AUTH_FILTER(diag_api_handler);
    if (httpd_register_uri_handler(server, &diag_uri) != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Cannot register /api/v1/diag (raise max_uri_handlers?)");
    }
}
