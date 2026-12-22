#include "ClassControllCamera.h"
#include "ClassLogFile.h"

#include <stdio.h>
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "Helper.h"
#include "statusled.h"
#include "CImageBasis.h"

#include "server_ota.h"
#include "server_GPIO.h"

#include "../../include/defines.h"
#include "storage_paths.h" // demo images are on card partition 1 (STORAGE_RO_MOUNT "/demo")

#define DEMO_DIR STORAGE_RO_MOUNT "/demo"

#include <esp_event.h>
#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include <sys/param.h>
#include <string.h>
#include <sys/stat.h>
#include <algorithm>
#include <atomic>
#include <assert.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_camera.h"

#include "driver/ledc.h"
#include "MainFlowControl.h"

#include "ov2640_sharpness.h"
#include "ov2640_specialEffect.h"
#include "ov2640_contrast_brightness.h"
#include "camera_wake_check.h"

#if (ESP_IDF_VERSION_MAJOR >= 5)
#include "soc/periph_defs.h"
#include "esp_private/periph_ctrl.h"
#include "soc/gpio_sig_map.h"
#include "soc/gpio_periph.h"
#include "soc/io_mux_reg.h"
#include "esp_rom_gpio.h"
#define gpio_pad_select_gpio esp_rom_gpio_pad_select_gpio
#define gpio_matrix_in(a, b, c) esp_rom_gpio_connect_in_signal(a, b, c)
#define gpio_matrix_out(a, b, c, d) esp_rom_gpio_connect_out_signal(a, b, c, d)
#define ets_delay_us(a) esp_rom_delay_us(a)
#endif

CCamera Camera;
camera_controll_config_temp_t CCstatus;

static const char *TAG = "CAM";

/* Camera live stream */
#define PART_BOUNDARY "123456789000000000000987654321"
static const char *_STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *_STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char *_STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

uint8_t *demoImage = NULL;    // Buffer holding the demo image in bytes
// Demo mode wanted (set with CCstatus.DemoMode under the camera lock; cleared by useDemoMode(false) also when the lock
// times out). Captures use a demo picture only when both are set, so turning demo mode off always takes effect at the
// next capture, while demoFiles / demoImage stay as they are for one that is running.
static std::atomic<bool> demoWanted{false};

// Demo mode is active only when this is true. Call it with the camera lock held (CCstatus.DemoMode is written only
// under it); without the lock the result is only a snapshot that may change at once.
bool CCamera::isDemoActive(void) const
{
    return CCstatus.DemoMode && demoWanted.load();
}

#define DEMO_IMAGE_SIZE 30000 // Max size of demo image in bytes

// Camera module bus communications frequency (until config.ini CamXclkFreq is read).
// Stock: 20 MHz; this fork: CAMERA_XCLK_MHZ_DEFAULT (10 MHz: no WiFi loss with the camera running on the bench, where
// 20 MHz lost 66.5 % of the pings; also fewer artefacts, see
// https://github.com/espressif/esp32-camera/issues/150#issuecomment-726473652 et al.)
#if !defined(XCLK_FREQ_MHZ)
int xclk = CAMERA_XCLK_MHZ_DEFAULT;
#else
int xclk = XCLK_FREQ_MHZ;
#endif

static bool xclkTimerPaused = false;   // DeinitCam() or the idle power-down paused the XCLK LEDC timer

// Camera lock (see CCamera::Lock()); created in the constructor of the global Camera, before any task uses it
static StaticSemaphore_t camLockBuffer;
static SemaphoreHandle_t camLock = NULL;
// DeinitCam() switched the camera off (diag); cleared when InitCam() succeeds. Written with camLock held.
static volatile bool camDeinitOnPurpose = false;
// /api/v1/diag?led=off: LightOnOff() does nothing until reboot
static volatile bool flashLightDiagOff = false;

// Idle power-down and camera clock (see CAMERA_IDLE_* in ClassControllCamera.h). Written with camLock held;
// GetIdleStatus() reads them without the lock (bench only).
static int xclkMhzSetting = xclk;                 // XCLK in force: camera_config.xclk_freq_hz at the next init
static int xclkMhzConfig = xclk;                  // config.ini CamXclkFreq
static int xclkMhzOverride = -1;                  // /api/v1/diag?xclk_mhz=, -1 none
static volatile bool camDriverUp = false;          // esp_camera_init() succeeded, no esp_camera_deinit() since
static volatile int idleSleepMode = CAMERA_IDLE_OFF; // powered down by the idle power-down in this mode; OFF: awake
static volatile int idleConfigured = CAMERA_IDLE_DEFAULT; // config.ini [TakeImage] CameraPowerDownIdle
static volatile int idleOverride = -1;             // /api/v1/diag?camera_idle=: -1 none, else CAMERA_IDLE_*
static std::atomic<int> streamCount{0};            // running /stream requests: no power-down meanwhile
static bool sensorSettingsKnown = false;           // CCstatus holds the full sensor settings (set by config.ini)
static bool previewPending = false;                // a wake applies the setup page preview (CFstatus), not CCstatus
static bool freshLightWake = false;                // light wake done, no frame taken since (frame check)
static bool firstGrabPending = false;              // woken or (re)initialised (wakeLocked(), InitCam(), SetXclkMHz()),
                                                   // no frame grab since (any path): the next grab is the first one
                                                   // (wake-in-progress marker; flow: a failed grab is a failed wake)
static int64_t wakeDoneUs = 0;                     // settle timer: esp_timer at the end of the last (re)init; 0: settled
static volatile int settleOverrideMs = -1;         // /api/v1/diag?wake_settle_ms=, -1 automatic
static volatile uint32_t wakeCount = 0;
static volatile uint32_t lightWakeCount = 0;
static volatile uint32_t lightWakeFallbackCount = 0;
static volatile uint32_t lightWakeRegsLostCount = 0;
static volatile uint32_t wakeFailCount = 0;
static volatile uint32_t sleepCount = 0;
static volatile int lastWakeMs = 0;
static volatile int maxWakeMs = 0;

// Reboot-loop guard (CheckWakeRebootGuard()): flow captures whose wake failed reboot only on the second one in a row
// (the first skips the round); such a reboot (a guard reboot) raises the count and sets the guard-reboot flag just
// before it. After CAMERA_WAKE_GUARD_REBOOTS guard reboots in a row the next boot runs the camera always on at
// CAMERA_XCLK_MHZ_FALLBACK (10 MHz: no WiFi loss with the camera running on the bench; fallback). Count and flag
// survive esp_restart() and panic / watchdog resets (RTC_NOINIT); a power-on clears both. The flag is read and cleared
// once at every boot (ReadWakeGuardBootState(), first thing in app_main), so only the boot right after a guard reboot
// sees it.
// In fallback the count is kept. After CAMERA_WAKE_GUARD_RECOVER_ROUNDS flow rounds with an image or
// CAMERA_WAKE_GUARD_RECOVER_US (camera_wake_check.h), whichever comes first, FlowRoundDone() turns the configured
// idle mode and XCLK back on at runtime (probation). The count is still kept, so a wake failure that reboots again
// (count + 1) brings the next boot straight back to fallback. After the same period in probation it is cleared.
// The period only advances in flow rounds with an image: FlowRoundDone() checks it (rounds and elapsed time) only
// after a round whose capture gave a picture, so while rounds are skipped (no image) fallback / probation does not
// end, even after more than 24 h.
// A wake can fail by crashing the board (ESP32-CAMs brown out when the camera powers up), which sets no flag. So a
// wake-in-progress marker (RTC_NOINIT) is set while a wake runs (WakeInProgress in wakeLocked(), in the runtime
// re-inits SetXclkMHz() (driver init and sensor settings only) and /api/v1/diag camera=init, and around the first
// frame grab after a wake or (re)init (firstGrabPending, any capture path: grabFrameLocked(), DiagBurst(),
// testCamera()), not its settle wait); a crash reset (panic, interrupt / task / other watchdog, brownout)
// that was not a planned reboot with the marker set raises the count by one at the next boot
// (cameraWakeGuardCrashInWake()) and counts as a guard reboot for that boot, so wake crashes reach the fallback after
// CAMERA_WAKE_GUARD_REBOOTS in a row like guard reboots. The count saturates at CAMERA_WAKE_GUARD_COUNT_MAX. The boot
// decision is cameraWakeGuardBoot() (camera_wake_check.cpp, host-tested). A crash outside a wake does not raise the
// count; with the count at CAMERA_WAKE_GUARD_REBOOTS or more it boots into fallback instead of probation
// (cameraWakeGuardCountsAsGuardReboot(): backstop for a wake crash the marker missed, also for an unrelated crash).
// An ordinary reboot (config save, OTA, /reboot: planned, no flag) in fallback or probation boots into probation
// (cameraWakeGuardBootMode()): the fallback's 24 h do not start again. Outside fallback and probation a flow round with
// an image clears the count.
// Count record: CAMERA_WAKE_GUARD_MAGIC, cameraWakeGuardCheckValue(), validity cameraWakeGuardStoredCount()
// (camera_wake_check.h, host-tested)
typedef struct
{
    uint32_t magic;
    uint32_t reboots;   // reboots in a row caused by failed camera wakes
    uint32_t check;
} camera_wake_guard_t;
static RTC_NOINIT_ATTR volatile camera_wake_guard_t camWakeGuard;
typedef struct
{
    uint32_t magic;     // CAMERA_WAKE_GUARD_REBOOT_MAGIC: the coming reboot is a guard reboot
    uint32_t check;     // CAMERA_WAKE_GUARD_REBOOT_CHECK
} camera_wake_guard_reboot_t;
static RTC_NOINIT_ATTR volatile camera_wake_guard_reboot_t camWakeGuardReboot;
typedef struct
{
    uint32_t magic;     // CAMERA_WAKE_IN_PROGRESS_MAGIC: a camera wake is running
    uint32_t check;     // CAMERA_WAKE_IN_PROGRESS_CHECK
} camera_wake_in_progress_t;
static RTC_NOINIT_ATTR volatile camera_wake_in_progress_t camWakeInProgress;
static int wakeInProgressDepth = 0;         // nested WakeInProgress scopes (camera lock held: one task at a time)
static bool guardBootStateRead = false;     // ReadWakeGuardBootState() done (this boot)
static bool guardRebootAtBoot = false;      // this boot follows a guard reboot (flag was set)
static camera_wake_guard_boot_t guardBootMode = CAMERA_WAKE_GUARD_BOOT_NORMAL; // cameraWakeGuardBoot() at boot
static bool crashResetAtBoot = false;       // this boot follows an unplanned crash reset (with the count at
                                            // CAMERA_WAKE_GUARD_REBOOTS or more: fallback, not probation)
static bool wakeCrashAtBoot = false;        // this boot follows an unplanned crash during a camera wake (count + 1)
static int resetReasonAtBoot = 0;           // esp_reset_reason() of this boot (log line, diag)

// cameraWakeGuardResetIsCrash() and cameraWakeGuardBoot() (camera_wake_check.h, no ESP-IDF) mirror these reset reasons
static_assert((int)ESP_RST_POWERON == CAMERA_WAKE_RST_POWERON, "esp_reset_reason_t changed");
static_assert((int)ESP_RST_PANIC == CAMERA_WAKE_RST_PANIC, "esp_reset_reason_t changed");
static_assert((int)ESP_RST_INT_WDT == CAMERA_WAKE_RST_INT_WDT, "esp_reset_reason_t changed");
static_assert((int)ESP_RST_TASK_WDT == CAMERA_WAKE_RST_TASK_WDT, "esp_reset_reason_t changed");
static_assert((int)ESP_RST_WDT == CAMERA_WAKE_RST_WDT, "esp_reset_reason_t changed");
static_assert((int)ESP_RST_BROWNOUT == CAMERA_WAKE_RST_BROWNOUT, "esp_reset_reason_t changed");
static bool wakeFallback = false;           // this boot: camera always on at CAMERA_XCLK_MHZ_FALLBACK (guard tripped)
static uint32_t guardRebootsAtBoot = 0;
static int flowWakeFailsInRow = 0;          // flow captures in a row whose wake failed (this boot)
static bool flowCaptureOk = false;          // the last flow capture got a frame
static bool guardProbation = false;         // this boot: fallback ended at runtime, or an ordinary reboot with the
                                            // count kept; count kept until the period ends
static int64_t guardPeriodStartUs = 0;      // esp_timer at the start of the fallback / probation period
static uint32_t guardPeriodGoodRounds = 0;  // flow rounds with an image in that period

static uint32_t wakeGuardRead(void)
{
    // One read of each field (volatile RTC memory); 0 if the record is not valid
    const uint32_t magic = camWakeGuard.magic;
    const uint32_t reboots = camWakeGuard.reboots;
    const uint32_t check = camWakeGuard.check;
    return cameraWakeGuardStoredCount(magic, reboots, check);
}

static void wakeGuardWrite(uint32_t reboots)
{
    camWakeGuard.magic = CAMERA_WAKE_GUARD_MAGIC;
    camWakeGuard.reboots = reboots;
    camWakeGuard.check = cameraWakeGuardCheckValue(reboots);
}

static void wakeGuardRebootFlagSet(bool set)
{
    camWakeGuardReboot.magic = set ? CAMERA_WAKE_GUARD_REBOOT_MAGIC : 0;
    camWakeGuardReboot.check = set ? CAMERA_WAKE_GUARD_REBOOT_CHECK : 0;
}

static void wakeInProgressMarkerSet(bool set)
{
    camWakeInProgress.magic = set ? CAMERA_WAKE_IN_PROGRESS_MAGIC : 0;
    camWakeInProgress.check = set ? CAMERA_WAKE_IN_PROGRESS_CHECK : 0;
}

// WakeInProgress (ClassControllCamera.h): wake-in-progress marker set for the life of the object, nested scopes counted
WakeInProgress::WakeInProgress(bool active) : active_(active)
{
#ifndef NDEBUG
    // Debug builds (assertions on): wakeInProgressDepth is guarded by the camera lock, so the caller must hold it.
    // camLock is a recursive mutex; xSemaphoreGetMutexHolder() works for those (FreeRTOS: same holder field).
    assert((camLock != NULL) && (xSemaphoreGetMutexHolder(camLock) == xTaskGetCurrentTaskHandle()));
#endif
    if (active_ && (wakeInProgressDepth++ == 0))
    {
        wakeInProgressMarkerSet(true);
    }
}

WakeInProgress::~WakeInProgress()
{
    if (active_ && (--wakeInProgressDepth == 0))
    {
        wakeInProgressMarkerSet(false);
    }
}

void CCamera::AbandonWakeMarker(void)
{
    // RTC writes only: no camera lock (its holder may be suspended for good), wakeInProgressDepth left as it is (the
    // board restarts before any WakeInProgress scope could end)
    wakeInProgressMarkerSet(false);
}

// esp32-camera internals used by the light idle power-down (driver/private_include/cam_hal.h and xclk.h; not in the
// component's public headers). cam_stop(): VSYNC interrupt off, I2S receive and DMA stopped. cam_start(): VSYNC
// interrupt on (the driver's task starts a frame at the next VSYNC). camera_enable_out_clock(): XCLK LEDC timer and
// channel configured and started. camera_disable_out_clock(): XCLK LEDC channel stopped, output held low.
extern "C"
{
    void cam_stop(void);
    void cam_start(void);
    esp_err_t camera_enable_out_clock(const camera_config_t *config);
    void camera_disable_out_clock(void);
    // driver/private_include/sccb.h: raw SCCB register access (7-bit slave address). SCCB_Read() gives 0xFF or 0x00
    // when the sensor does not answer (errors logged). SCCB_Write(): 0 or -1.
    uint8_t SCCB_Read(uint8_t slv_addr, uint8_t reg);
    int SCCB_Write(uint8_t slv_addr, uint8_t reg, uint8_t data);

    // Link-time wrappers (-Wl,--wrap in this component's CMakeLists.txt) around esp32-camera's
    // target/esp32/ll_cam.c, which is a git submodule here:
    // - ll_cam_deinit() (called by cam_deinit(), i.e. esp_camera_deinit() and a failed esp_camera_init()) removes the
    //   camera's VSYNC handler and then calls gpio_uninstall_isr_service(): that would also remove the GpioHandler's
    //   ISR handlers (server_GPIO.cpp, gpio_isr_handler_add()) at every full power-down. The uninstall is skipped while
    //   ll_cam_deinit() runs: the shared GPIO ISR service, once installed, stays until reboot. The next
    //   ll_cam_set_pin() (esp_camera_init()) ignores ESP_ERR_INVALID_STATE from gpio_install_isr_service() ("already
    //   installed", one console log line) and adds its VSYNC handler to the installed service.
    // - ll_cam_config() (cam_init()) calls periph_module_enable(PERIPH_I2S0_MODULE) on every init and nothing ever
    //   disables it: the reference count would grow by one per full wake (it is 8 bits wide). ll_cam_deinit() runs
    //   exactly once for each cam_init() that got that far, so the matching periph_module_disable() is done there.
    esp_err_t __real_ll_cam_deinit(void *cam);   // cam_obj_t *
    esp_err_t __wrap_ll_cam_deinit(void *cam);
    void __real_gpio_uninstall_isr_service(void);
    void __wrap_gpio_uninstall_isr_service(void);
}

static volatile bool inCamDeinit = false;

esp_err_t __wrap_ll_cam_deinit(void *cam)
{
    inCamDeinit = true;
    esp_err_t err = __real_ll_cam_deinit(cam);
    inCamDeinit = false;
    periph_module_disable(PERIPH_I2S0_MODULE);
    return err;
}

void __wrap_gpio_uninstall_isr_service(void)
{
    if (inCamDeinit)
    {
        return; // the camera's own VSYNC handler is already removed; the service is shared (GpioHandler)
    }
    __real_gpio_uninstall_isr_service();
}

int cameraIdleModeParse(const std::string &value)
{
    return cameraIdleModeFromString(value.c_str());
}

// With the camera lock held: true (and one log line) if the camera is switched off on purpose (DeinitCam()) or not
// initialised, so the caller must not touch the driver. Never reboots: a deliberately stopped camera is no fault.
static bool cameraOff(const char *who)
{
    if (!camDeinitOnPurpose && CCstatus.CameraInitSuccessful)
    {
        return false;
    }
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string(who) + ": camera " +
                                               (camDeinitOnPurpose ? "deinitialised via /api/v1/diag" : "not initialised") +
                                               ", no capture");
    return true;
}

// Camera lock not taken in CAMERA_LOCK_WAIT_MS: one log line, the caller gives up (no reboot)
static void lockTimeout(const char *who, esp_log_level_t level = ESP_LOG_ERROR)
{
    LogFile.WriteToFile(level, TAG, std::string(who) + ": camera lock not free after " +
                                        std::to_string(CAMERA_LOCK_WAIT_MS) + " ms, skipped");
}

// Free memory for a wake failure log line: the full wake needs DMA memory (internal RAM) for the I2S DMA buffer and
// PSRAM for the frame buffer
static std::string memInfo(void)
{
    return "largest free DMA block " + std::to_string(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)) +
           " bytes, PSRAM free " + std::to_string(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)) + " / largest " +
           std::to_string(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)) + " bytes";
}

static camera_config_t camera_config = {
    .pin_pwdn = CAM_PIN_PWDN,
    .pin_reset = CAM_PIN_RESET,
    .pin_xclk = CAM_PIN_XCLK,
    .pin_sscb_sda = CAM_PIN_SIOD,
    .pin_sscb_scl = CAM_PIN_SIOC,

    .pin_d7 = CAM_PIN_D7,
    .pin_d6 = CAM_PIN_D6,
    .pin_d5 = CAM_PIN_D5,
    .pin_d4 = CAM_PIN_D4,
    .pin_d3 = CAM_PIN_D3,
    .pin_d2 = CAM_PIN_D2,
    .pin_d1 = CAM_PIN_D1,
    .pin_d0 = CAM_PIN_D0,
    .pin_vsync = CAM_PIN_VSYNC,
    .pin_href = CAM_PIN_HREF,
    .pin_pclk = CAM_PIN_PCLK,

    .xclk_freq_hz = (xclk * 1000000),
    .ledc_timer = LEDC_TIMER_0,     // LEDC timer to be used for generating XCLK
    .ledc_channel = LEDC_CHANNEL_0, // LEDC channel to be used for generating XCLK

    .pixel_format = PIXFORMAT_JPEG, // YUV422,GRAYSCALE,RGB565,JPEG
    .frame_size = FRAMESIZE_VGA,    // QQVGA-UXGA Do not use sizes above QVGA when not JPEG
    // .frame_size = FRAMESIZE_UXGA,    //QQVGA-UXGA Do not use sizes above QVGA when not JPEG
    .jpeg_quality = 12,                 // 0-63 lower number means higher quality
    .fb_count = 1,                     // if more than one, i2s runs in continuous mode. Use only with JPEG
    .fb_location = CAMERA_FB_IN_PSRAM, /*!< The location where the frame buffer will be allocated */
    .grab_mode = CAMERA_GRAB_LATEST,   // only from new esp32cam version
};

typedef struct
{
    httpd_req_t *req;
    size_t len;
} jpg_chunking_t;

CCamera::CCamera(void)
{
    camLock = xSemaphoreCreateRecursiveMutexStatic(&camLockBuffer);
#ifdef DEBUG_DETAIL_ON
    ESP_LOGD(TAG, "CreateClassCamera");
#endif
    CCstatus.WaitBeforePicture = 2;

    ledc_init();
}

static int64_t msSince(int64_t startUs)
{
    return (esp_timer_get_time() - startUs) / 1000;
}

// The idle power-down mode in force: diag override, else the reboot-loop guard (off), else config.ini
static int idleMode(void)
{
    return cameraIdleModeInForce(idleOverride, wakeFallback, idleConfigured);
}

// The XCLK in force: diag override, else the reboot-loop guard (CAMERA_XCLK_MHZ_FALLBACK), else config.ini
static void updateXclkSetting(void)
{
    xclkMhzSetting = cameraXclkMhzInForce(xclkMhzOverride, wakeFallback, xclkMhzConfig);
}

// With the camera lock held: (re)starts the driver (esp_camera_init(), the boot path) at the XCLK setting.
// ESP_OK: driver running with a known sensor. ESP_ERR_NOT_SUPPORTED: driver running, unknown sensor module.
// Other errors: esp_camera_init() failed, driver not running.
static esp_err_t driverInitLocked(void)
{
    const TickType_t cam_xDelay = 100 / portTICK_PERIOD_MS;

    if (camDriverUp)
    {
        // De-init the running driver (a stopped one: esp_camera_deinit() does nothing)
        camDriverUp = false;
        esp_camera_deinit();
        vTaskDelay(cam_xDelay);
    }
    else
    {
        esp_camera_deinit(); // nothing left from a failed init (no-op if nothing is allocated)
    }

    // DeinitCam() or the idle power-down paused the XCLK timer. ledc_timer_config() (esp_camera_init() ->
    // camera_enable_out_clock()) resumes and resets the timer itself in IDF 5.3; resumed here as well so that
    // xclkTimerPaused stays true to the timer state even if esp_camera_init() fails before it sets up the clock
    if (xclkTimerPaused)
    {
        ledc_timer_resume(LEDC_LOW_SPEED_MODE, camera_config.ledc_timer);
        xclkTimerPaused = false;
    }

    camera_config.xclk_freq_hz = xclkMhzSetting * 1000000;

    // initialize the camera (also pulses PWDN high-low before the SCCB probe)
    esp_err_t err = esp_camera_init(&camera_config);
    vTaskDelay(cam_xDelay);

    if (err != ESP_OK)
    {
        return err;
    }

    camDriverUp = true;

    // Get a reference to the sensor
    sensor_t *s = esp_camera_sensor_get();

    if (s == NULL)
    {
        return ESP_FAIL;
    }

    CCstatus.CamSensor_id = s->id.PID;

    // Dump camera module, warn for unsupported modules.
    switch (CCstatus.CamSensor_id)
    {
    case OV2640_PID:
        ESP_LOGI(TAG, "OV2640 camera module detected");
        return ESP_OK;
    case OV3660_PID:
        ESP_LOGI(TAG, "OV3660 camera module detected");
        return ESP_OK;
    case OV5640_PID:
        ESP_LOGI(TAG, "OV5640 camera module detected");
        return ESP_OK;
    default:
        ESP_LOGE(TAG, "Camera module is unknown and not properly supported!");
        return ESP_ERR_NOT_SUPPORTED;
    }
}

// With the camera lock held: the sensor settings to the (just initialised or woken) sensor through the setters:
// the setup page preview settings (CFstatus, see SetPreviewPending()) while a preview is pending, else the saved
// settings (CCstatus)
static void applySettingsLocked(void)
{
    if (previewPending)
    {
        setCFstatusToCam(); // CFstatus >>> Kamera
        Camera.SetQualityZoomSize(CFstatus.ImageQuality, CFstatus.ImageFrameSize, CFstatus.ImageZoomEnabled,
                                  CFstatus.ImageZoomOffsetX, CFstatus.ImageZoomOffsetY, CFstatus.ImageZoomSize,
                                  CFstatus.ImageVflip);
        return;
    }
    Camera.setSensorDatenFromCCstatus(); // CCstatus >>> Kamera
    Camera.SetQualityZoomSize(CCstatus.ImageQuality, CCstatus.ImageFrameSize, CCstatus.ImageZoomEnabled,
                              CCstatus.ImageZoomOffsetX, CCstatus.ImageZoomOffsetY, CCstatus.ImageZoomSize,
                              CCstatus.ImageVflip);
}

// With the camera lock held, the driver stopped or never started: sensor in hardware power-down (PWDN high) and the
// XCLK LEDC timer paused, so a camera whose wake failed stays as quiet as a sleeping one
static void parkLocked(void)
{
    if (camera_config.pin_pwdn >= 0)
    {
        gpio_set_level((gpio_num_t)camera_config.pin_pwdn, 1);
    }
    if (!xclkTimerPaused)
    {
        xclkTimerPaused = (ledc_timer_pause(LEDC_LOW_SPEED_MODE, camera_config.ledc_timer) == ESP_OK);
    }
}

// With the camera lock held: idle power-down in the mode in force, unless it is off, a stream runs or the camera is
// switched off via /api/v1/diag (DeinitCam()) / not initialised. See CAMERA_IDLE_* in ClassControllCamera.h.
static void sleepLocked(void)
{
    const int mode = idleMode();
    if ((mode == CAMERA_IDLE_OFF) || (streamCount.load() > 0) || camDeinitOnPurpose || !CCstatus.CameraInitSuccessful)
    {
        return;
    }
    if (idleSleepMode != CAMERA_IDLE_OFF)
    {
        // Already asleep: a light sleep becomes a full one if full is in force now (diag), the other way round
        // waits for the next wake
        if ((idleSleepMode == CAMERA_IDLE_LIGHT) && (mode == CAMERA_IDLE_FULL) && camDriverUp)
        {
            esp_camera_deinit();
            camDriverUp = false;
            idleSleepMode = CAMERA_IDLE_FULL;
        }
        return;
    }
    if (!camDriverUp)
    {
        return;
    }

    // Sensor first (no more PCLK / data), then the clock. PWDN is an output since the SCCB probe (esp_camera_init()).
    if (mode == CAMERA_IDLE_LIGHT)
    {
        // Capture stopped: cam_stop() twice, 20 ms apart, on purpose. cam_stop() disables the VSYNC interrupt and stops
        // I2S receive / DMA (ll_cam_stop()), but the driver's cam_task (pinned to the other core, high priority) may
        // at that moment hold a VSYNC event queued just before: in CAM_STATE_IDLE it then calls cam_start_frame() ->
        // ll_cam_start(), which starts I2S receive / DMA again after our first cam_stop(). The 20 ms let cam_task
        // drain that event (a frame start or an EOF in progress); the second cam_stop() then stops what it started.
        // No VSYNC interrupt can queue a new event after the first call, so two calls are enough.
        cam_stop();
        vTaskDelay(pdMS_TO_TICKS(20));
        cam_stop();
        if (camera_config.pin_pwdn >= 0)
        {
            gpio_set_level((gpio_num_t)camera_config.pin_pwdn, 1);
        }
        camera_disable_out_clock(); // ledc_stop(): channel output stopped, GPIO0 held low
    }
    else
    {
        if (camera_config.pin_pwdn >= 0)
        {
            gpio_set_level((gpio_num_t)camera_config.pin_pwdn, 1);
        }
        esp_camera_deinit(); // also stops the XCLK channel (GPIO0 held low)
        camDriverUp = false;
    }
    xclkTimerPaused = (ledc_timer_pause(LEDC_LOW_SPEED_MODE, camera_config.ledc_timer) == ESP_OK);
    idleSleepMode = mode;
    wakeDoneUs = 0;
    freshLightWake = false;
    firstGrabPending = false; // the next capture wakes (and sets it again)
    sleepCount = sleepCount + 1;
    ESP_LOGD(TAG, "Camera powered down (idle, %s)", cameraIdleModeName(mode));
}

// PWDN high 100 ms, low, 100 ms: hardware power-down reset of the sensor before a second wake attempt
static void pwdnPulse(void)
{
    if (camera_config.pin_pwdn < 0)
    {
        return;
    }
    gpio_config_t conf = {};
    conf.pin_bit_mask = 1ULL << camera_config.pin_pwdn;
    conf.mode = GPIO_MODE_OUTPUT;
    gpio_config(&conf);
    gpio_set_level((gpio_num_t)camera_config.pin_pwdn, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level((gpio_num_t)camera_config.pin_pwdn, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
}

// With the camera lock held, after a light wake: the sensor answers over SCCB with its ID and (OV2640) still has the
// JPEG mode set by esp_camera_init(): its registers survived the power-down. The OV2640 datasheet says a hardware
// power-down keeps the registers; this checks it on every wake (/api/v1/diag light_wake_regs_lost). ESP_OK or an
// error (then: full re-init). The decision is ov2640LightWakeVerdict() / ov16LightWakeVerdict() (camera_wake_check.h,
// host tested; the register map is there).
//
// OV2640 reads, in this order (raw SCCB, see below):
//   write 0xFF (BANK_SEL) = 0x01 (sensor bank); read 0x0A (PID, == id.PID 0x26) and 0x0B (VER, == id.VER), as
//   ov2640_detect() does at init;
//   write 0xFF = 0x00 (DSP bank); read 0xDA (IMAGE_MODE, bit 0x10 JPEG enable, JPEG mode only).
// esp32-camera's ov2640.c get_reg() keeps the selected bank in a static variable (reg_bank) and writes 0xFF only
// when the wanted bank differs from it. If the registers were lost, 0xFF no longer holds what that variable says, so
// get_reg() could read the wrong bank: the check selects each bank itself with SCCB_Write(). It leaves the DSP bank
// selected; ov2640ResyncBankCache() then brings the driver's variable to the DSP bank as well.
static void ov2640ResyncBankCache(sensor_t *s)
{
    // get_reg() of a sensor bank register, then of a DSP bank register: whatever reg_bank held, the second call
    // leaves it at the DSP bank with 0xFF written to match (each call writes 0xFF whenever reg_bank differs). Only
    // reads, no register changes.
    s->get_reg(s, 0x100 | OV2640_WAKE_REG_PID, 0xFF);
    s->get_reg(s, OV2640_WAKE_REG_IMAGE_MODE, 0xFF);
}

static esp_err_t lightWakeCheckLocked(sensor_t *s)
{
    if ((s == NULL) || (s->get_reg == NULL))
    {
        return ESP_FAIL;
    }
    camera_wake_check_t verdict;
    switch (s->id.PID)
    {
    case OV2640_PID:
    {
        const uint8_t addr = s->slv_addr;
        int pid = -1;
        int ver = -1;
        int imageMode = -1;
        if (SCCB_Write(addr, OV2640_WAKE_REG_BANK_SEL, OV2640_WAKE_BANK_SENSOR) == 0)
        {
            pid = SCCB_Read(addr, OV2640_WAKE_REG_PID);
            ver = SCCB_Read(addr, OV2640_WAKE_REG_VER);
        }
        if (SCCB_Write(addr, OV2640_WAKE_REG_BANK_SEL, OV2640_WAKE_BANK_DSP) == 0)
        {
            imageMode = SCCB_Read(addr, OV2640_WAKE_REG_IMAGE_MODE);
        }
        ov2640ResyncBankCache(s);
        verdict = ov2640LightWakeVerdict(pid, ver, imageMode, s->id.PID, s->id.VER,
                                         camera_config.pixel_format == PIXFORMAT_JPEG);
        if (verdict != CAMERA_WAKE_CHECK_OK)
        {
            ESP_LOGW(TAG, "Light wake check: PID 0x%02x VER 0x%02x IMAGE_MODE 0x%02x (expected PID 0x%02x VER 0x%02x)",
                     pid & 0xFF, ver & 0xFF, imageMode & 0xFF, (unsigned)s->id.PID, (unsigned)s->id.VER);
        }
        break;
    }
    case OV3660_PID:
    case OV5640_PID:
        verdict = ov16LightWakeVerdict(s->get_reg(s, OV16_WAKE_REG_CHIP_ID_HIGH, 0xFF),
                                       s->get_reg(s, OV16_WAKE_REG_CHIP_ID_LOW, 0xFF), s->id.PID);
        break;
    default:
        return ESP_OK; // no check known: the frame check after the wake still applies
    }
    switch (verdict)
    {
    case CAMERA_WAKE_CHECK_OK:
        return ESP_OK;
    case CAMERA_WAKE_CHECK_REGS_LOST:
        lightWakeRegsLostCount = lightWakeRegsLostCount + 1;
        return ESP_ERR_INVALID_STATE;
    default:
        return ESP_ERR_INVALID_RESPONSE;
    }
}

// With the camera lock held, asleep in light mode: XCLK on, PWDN low, sensor checked. Capture is started by the
// caller after the settings. ESP_OK or an error (the caller then re-initialises the driver).
static esp_err_t lightWakeLocked(void)
{
    if (xclkTimerPaused)
    {
        ledc_timer_resume(LEDC_LOW_SPEED_MODE, camera_config.ledc_timer);
        xclkTimerPaused = false;
    }
    esp_err_t err = camera_enable_out_clock(&camera_config);
    if (err != ESP_OK)
    {
        return err;
    }
    if (camera_config.pin_pwdn >= 0)
    {
        gpio_set_level((gpio_num_t)camera_config.pin_pwdn, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(20)); // sensor out of power-down, SCCB ready
    return lightWakeCheckLocked(esp_camera_sensor_get());
}

// With the camera lock held: wakes a camera powered down by the idle power-down (or left stopped by a failed wake /
// re-init). Light sleep: lightWakeLocked(), if that fails (or the XCLK setting changed) a full re-init. Full: PWDN
// low and esp_camera_init() at the XCLK setting (a second try after a PWDN reset). Then the sensor settings again
// (applySettingsLocked()). true: driver running. false: not initialised / switched off via /api/v1/diag (no
// attempt), or all tries failed (driver stopped, sensor parked; the next capture tries again).
static bool wakeLocked(const char *who)
{
    if (camDriverUp && (idleSleepMode == CAMERA_IDLE_OFF))
    {
        return true;
    }
    if (camDeinitOnPurpose || !CCstatus.CameraInitSuccessful)
    {
        return false;
    }

    WakeInProgress wakeMarker; // a crash from here to the return raises the wake-failure reboot count (next boot)
    const int64_t t0 = esp_timer_get_time();
    bool light = false;
    if ((idleSleepMode == CAMERA_IDLE_LIGHT) && camDriverUp)
    {
        if (camera_config.xclk_freq_hz == xclkMhzSetting * 1000000)
        {
            const esp_err_t lerr = lightWakeLocked();
            if (lerr == ESP_OK)
            {
                light = true;
            }
            else
            {
                lightWakeFallbackCount = lightWakeFallbackCount + 1;
                char buf[16];
                snprintf(buf, sizeof(buf), "0x%x", (unsigned)lerr);
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string(who) + ": camera light wake failed (" + buf +
                                                           (lerr == ESP_ERR_INVALID_STATE ? ", sensor registers lost" : "") +
                                                           "), re-initialising the camera");
            }
        }
        // else: another XCLK is in force now: re-initialised below at it
    }

    if (!light)
    {
        if (camera_config.pin_pwdn >= 0)
        {
            gpio_set_level((gpio_num_t)camera_config.pin_pwdn, 0); // sensor power-up while the driver starts
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        esp_err_t err = driverInitLocked(); // de-inits a driver still up (light sleep) first
        if (err != ESP_OK)
        {
            char buf[16];
            snprintf(buf, sizeof(buf), "0x%x", (unsigned)err);
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string(who) + ": camera wake failed (" + buf + "), " +
                                                       memInfo() + "; power down reset and retry");
            pwdnPulse();
            err = driverInitLocked();
        }
        if (err != ESP_OK)
        {
            if (camDriverUp) // unknown sensor module: stop the driver again
            {
                esp_camera_deinit();
                camDriverUp = false;
            }
            parkLocked();
            idleSleepMode = CAMERA_IDLE_FULL; // driver down: the next wake is a full one
            wakeDoneUs = 0;
            firstGrabPending = false;
            wakeFailCount = wakeFailCount + 1;
            char buf[16];
            snprintf(buf, sizeof(buf), "0x%x", (unsigned)err);
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string(who) + ": camera wake failed again (" + buf + "), " +
                                                        memInfo() + ", no capture");
            return false;
        }
    }

    idleSleepMode = CAMERA_IDLE_OFF;
    if (sensorSettingsKnown || previewPending)
    {
        applySettingsLocked();
    }
    if (light)
    {
        cam_start(); // frames from the next VSYNC (esp_camera_init() starts them itself)
        lightWakeCount = lightWakeCount + 1;
    }
    freshLightWake = light;  // light wake: a first grab without a frame re-initialises once (grabFrameLocked())
    firstGrabPending = true; // any wake (light or full): the next grab runs under the wake marker
    const int ms = (int)msSince(t0);
    lastWakeMs = ms;
    if (ms > maxWakeMs)
    {
        maxWakeMs = ms;
    }
    wakeCount = wakeCount + 1;
    wakeDoneUs = esp_timer_get_time();
    ESP_LOGD(TAG, "Camera woken (%s) in %d ms", light ? "light" : "init", ms);
    return true;
}

// Wait from the end of a wake (or re-init) to the first frame: auto exposure, gain and white balance settle
static int settleMs(void)
{
    const int mhz = (camera_config.xclk_freq_hz >= 1000000) ? (camera_config.xclk_freq_hz / 1000000) : xclkMhzSetting;
    return cameraWakeSettleMs(mhz, settleOverrideMs); // 20 MHz: 1000 ms, 10 MHz: 2000 ms, 8 MHz: 2500 ms
}

// With the camera lock held, before the frame grab: waits until the settle time after the last wake has passed
// (the flash LED delay counts towards it)
static void waitSettledLocked(void)
{
    if (wakeDoneUs == 0)
    {
        return;
    }
    const int64_t elapsed = msSince(wakeDoneUs);
    const int settle = settleMs();
    if (elapsed < settle)
    {
        vTaskDelay(pdMS_TO_TICKS(settle - elapsed));
    }
    wakeDoneUs = 0;
}

// With the camera lock held, the camera awake: settle wait, then a frame (the first one is dropped: it may be one
// queued before a power-down or exposed before the settings). If no frame comes right after a light wake, the
// driver is re-initialised once (full wake) and tried again. NULL: no frame.
// The capture paths (flow, /capture, CaptureToFile, /stream's first frame) grab through this (DiagBurst() and
// testCamera() mark their first grab the same way): the first frame grab after a wake or (re)init (firstGrabPending,
// cleared by that grab on any path) runs under the wake-in-progress marker (WakeInProgress), the settle wait before it
// does not.
static camera_fb_t *grabFrameLocked(const char *who)
{
    waitSettledLocked(); // after a wake: exposure / gain / white balance settle first

    camera_fb_t *fb = NULL;
    bool rewoken = false;
    {
        WakeInProgress marker(firstGrabPending); // a crash in the first grab after a wake is a failed wake too
        fb = esp_camera_fb_get();
        esp_camera_fb_return(fb);
        fb = esp_camera_fb_get();
        firstGrabPending = false; // grabbed (frame or not); a re-init below sets it again

        if (!fb && freshLightWake)
        {
            lightWakeFallbackCount = lightWakeFallbackCount + 1;
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string(who) + ": no frame after a light camera wake, "
                                                                      "re-initialising the camera");
            freshLightWake = false;
            idleSleepMode = CAMERA_IDLE_FULL; // the wake below re-initialises the driver
            rewoken = wakeLocked(who);        // its own marker (nested in this one); sets firstGrabPending
        }
    }
    if (rewoken)
    {
        waitSettledLocked();
        WakeInProgress marker(firstGrabPending); // first grab after that re-init
        fb = esp_camera_fb_get();
        esp_camera_fb_return(fb);
        fb = esp_camera_fb_get();
        firstGrabPending = false;
    }
    freshLightWake = false;
    return fb;
}

esp_err_t CCamera::InitCam(void)
{
    ESP_LOGD(TAG, "Init Camera");

    CameraLockGuard lock; // no capture or sensor access while the driver is replaced
    if (!lock.locked())
    {
        lockTimeout("InitCam");
        return ESP_ERR_TIMEOUT;
    }

    if (!sensorSettingsKnown)
    {
        // Before config.ini is read (boot): CCstatus starts from the driver defaults. Later (/api/v1/diag?camera=init)
        // CCstatus keeps the configured settings and they are applied again below.
        CCstatus.ImageQuality = camera_config.jpeg_quality;
        CCstatus.ImageFrameSize = camera_config.frame_size;
    }

    // A re-init (camera running before, or stopped via /api/v1/diag): a failure below is logged as such
    const bool wasRunning = CCstatus.CameraInitSuccessful || camDeinitOnPurpose;

    CCstatus.CameraInitSuccessful = false; // until the init below succeeds (no capture on a stopped driver)
    idleSleepMode = CAMERA_IDLE_OFF;
    freshLightWake = false;
    firstGrabPending = false;

    esp_err_t err = driverInitLocked();

    if (err == ESP_ERR_NOT_SUPPORTED)
    {
        if (wasRunning)
        {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Camera re-init found an unknown camera module: captures are "
                                                    "skipped (no reboot) until a reboot or a successful camera init");
        }
        return ESP_FAIL;
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Camera Init Failed");
        if (wasRunning)
        {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Camera re-init failed (camera was running before): captures are "
                                                    "skipped (no reboot) until a reboot or a successful camera init");
        }
        return err;
    }

    CCstatus.CameraInitSuccessful = true;
    camDeinitOnPurpose = false;
    if (sensorSettingsKnown || previewPending)
    {
        applySettingsLocked();
    }
    wakeDoneUs = esp_timer_get_time();
    firstGrabPending = true; // the first grab after it runs under the wake marker

    return ESP_OK;
}

esp_err_t CCamera::DeinitCam(esp_err_t *timer_pause_err)
{
    if (timer_pause_err)
    {
        *timer_pause_err = ESP_ERR_TIMEOUT;
    }
    CameraLockGuard lock; // waits for a running capture to return its frame buffer
    if (!lock.locked())
    {
        lockTimeout("DeinitCam");
        return ESP_ERR_TIMEOUT;
    }
    camDeinitOnPurpose = true;               // captures now return ESP_FAIL without a reboot
    CCstatus.CameraInitSuccessful = false;   // camera handlers and the flow check this before using the camera
    // also ledc_stop() on the XCLK channel (camera_disable_out_clock); already done if asleep or powered down (full)
    esp_err_t err = camDriverUp ? esp_camera_deinit() : ESP_OK;
    camDriverUp = false;
    idleSleepMode = CAMERA_IDLE_OFF;
    freshLightWake = false;
    firstGrabPending = false;
    wakeDoneUs = 0;
    esp_err_t perr = ledc_timer_pause(LEDC_LOW_SPEED_MODE, camera_config.ledc_timer);
    xclkTimerPaused = (perr == ESP_OK);
    if (timer_pause_err)
    {
        *timer_pause_err = perr;
    }
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Camera deinitialised (XCLK stopped) via /api/v1/diag");
    return err;
}

void CCamera::SetIdlePowerDownConfig(int mode)
{
    idleConfigured = ((mode >= CAMERA_IDLE_OFF) && (mode <= CAMERA_IDLE_FULL)) ? mode : CAMERA_IDLE_DEFAULT;
}

esp_err_t CCamera::SetIdlePowerDownOverride(int mode)
{
    CameraLockGuard lock;
    if (!lock.locked())
    {
        lockTimeout("SetIdlePowerDownOverride");
        return ESP_ERR_TIMEOUT;
    }
    idleOverride = ((mode >= CAMERA_IDLE_OFF) && (mode <= CAMERA_IDLE_FULL)) ? mode : -1;
    if (camDeinitOnPurpose || !CCstatus.CameraInitSuccessful)
    {
        return ESP_OK;
    }
    // Woken first (also from another sleep mode), then powered down in the new mode at once
    if (!wakeLocked("camera_idle"))
    {
        return ESP_FAIL;
    }
    sleepLocked(); // unless off or a stream runs; off: the camera runs from now on (as stock)
    return ESP_OK;
}

void CCamera::IdlePowerDown(void)
{
    CameraLockGuard lock;
    if (!lock.locked())
    {
        lockTimeout("IdlePowerDown");
        return;
    }
    sleepLocked();
}

void CCamera::ReadWakeGuardBootState(void)
{
    if (guardBootStateRead)
    {
        return; // once per boot: the flag is already consumed
    }
    guardBootStateRead = true;
    resetReasonAtBoot = (int)esp_reset_reason();
    // Power-on: RTC memory is not kept (its content is random), so cameraWakeGuardBoot() ignores count, flag and
    // marker and starts counting from 0. Otherwise a crash during a camera wake (marker set, unplanned crash reset)
    // is a failed wake, counted now (no flag was set before it), saturated.
    // getIsPlannedReboot(): CheckIsPlannedReboot() runs before this in app_main (main.cpp), else it reads false
    const camera_wake_guard_boot_state_t st = cameraWakeGuardBoot(
        wakeGuardRead(), cameraWakeGuardRebootFlagValid(camWakeGuardReboot.magic, camWakeGuardReboot.check),
        cameraWakeInProgressMarkerValid(camWakeInProgress.magic, camWakeInProgress.check), getIsPlannedReboot(),
        resetReasonAtBoot);
    wakeGuardWrite(st.count);
    guardRebootAtBoot = st.guardReboot;
    crashResetAtBoot = st.crashReset; // with the count at the limit: fallback instead of probation
    wakeCrashAtBoot = st.wakeCrash;
    guardBootMode = st.mode;
    // Consumed: a later reboot of any kind must not look like a guard reboot or a crash in a wake
    wakeGuardRebootFlagSet(false);
    wakeInProgressMarkerSet(false);
    // For /api/v1/diag also on boots that never reach CheckWakeRebootGuard() (PSRAM failure paths)
    guardRebootsAtBoot = st.count;
}

void CCamera::CheckWakeRebootGuard(void)
{
    ReadWakeGuardBootState(); // no-op if app_main did it already (it does, first thing)
    if (wakeCrashAtBoot) // ReadWakeGuardBootState() runs before logging is up: its one line here, in any mode
    {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "This boot follows a crash during a camera wake (reset reason " +
                                                   std::to_string(resetReasonAtBoot) +
                                                   "): counted as a failed camera wake, camera wake reboot count now " +
                                                   std::to_string(guardRebootsAtBoot));
    }
    // cameraWakeGuardBoot() at boot: fallback for a guard reboot (flag) or an unplanned crash reset (a crash in a wake
    // raised the count already; any other one is the backstop: fallback instead of probation) at the count
    const camera_wake_guard_boot_t bootMode = guardBootMode;
    if (bootMode == CAMERA_WAKE_GUARD_BOOT_NORMAL)
    {
        return;
    }
    CameraLockGuard lock;
    if (!lock.locked())
    {
        // Fallback / probation set all the same (boot, nothing else uses the camera yet)
        lockTimeout("CheckWakeRebootGuard");
    }
    guardPeriodStartUs = esp_timer_get_time();
    guardPeriodGoodRounds = 0;
    if (bootMode == CAMERA_WAKE_GUARD_BOOT_PROBATION)
    {
        // Ordinary reboot in fallback or probation: the configured idle mode and XCLK (nothing to change, the
        // camera is not initialised yet); the count is kept, so a guard reboot brings the fallback back
        guardProbation = true;
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Camera wake reboot count is " + std::to_string(guardRebootsAtBoot) +
                                                   ", but this reboot was not caused by a failed camera wake: "
                                                   "configured idle power-down and camera clock (no fallback); the "
                                                   "count is cleared after " +
                                                   std::to_string(CAMERA_WAKE_GUARD_RECOVER_ROUNDS) +
                                                   " flow rounds with an image or 24 h without a wake-failure reboot");
        return;
    }
    wakeFallback = true;
    updateXclkSetting();
    const std::string cause =
        (guardRebootAtBoot || wakeCrashAtBoot)
            ? "The last " + std::to_string(guardRebootsAtBoot) + " reboots were caused by failed camera wakes"
            : "Camera wake reboot count is " + std::to_string(guardRebootsAtBoot) +
                  " and this boot follows an unplanned crash reset outside a camera wake (reset reason " +
                  std::to_string(resetReasonAtBoot) + "), treated as a failed camera wake";
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, cause + ": the camera stays on at " +
                                               std::to_string(xclkMhzSetting) +
                                               " MHz (idle power-down off) for " +
                                               std::to_string(CAMERA_WAKE_GUARD_RECOVER_ROUNDS) +
                                               " flow rounds with an image or 24 h, whichever comes first, then the "
                                               "configured setting is tried again");
}

void CCamera::FlowRoundDone(void)
{
    // Rounds without an image do not count, and the 24 h are only checked below: the fallback / probation period
    // (rounds and time) advances only in rounds with an image. Read and cleared (flow task only, like every other
    // access to flowCaptureOk, so no lock needed): each capture counts once, even if this ran twice for one capture
    const bool ok = flowCaptureOk;
    flowCaptureOk = false;
    if (!ok)
    {
        return;
    }
    CameraLockGuard lock;
    if (!lock.locked())
    {
        lockTimeout("FlowRoundDone", ESP_LOG_DEBUG); // every round while a stream holds the camera
        return;
    }
    if (wakeFallback || guardProbation)
    {
        guardPeriodGoodRounds++;
        if (!cameraWakeGuardPeriodDone(guardPeriodGoodRounds, esp_timer_get_time() - guardPeriodStartUs))
        {
            return; // the wake-failure reboot count is kept for now
        }
        const std::string period = std::to_string(guardPeriodGoodRounds) + " flow rounds with an image in " +
                                   std::to_string((esp_timer_get_time() - guardPeriodStartUs) / 60000000LL) + " min";
        guardPeriodStartUs = esp_timer_get_time();
        guardPeriodGoodRounds = 0;
        if (wakeFallback)
        {
            wakeFallback = false;
            guardProbation = true;
            updateXclkSetting(); // a different XCLK: the next wake re-initialises the driver at it
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Camera wake fallback ended after " + period +
                                                       ": idle power-down " + cameraIdleModeName(idleMode()) + " at " +
                                                       std::to_string(xclkMhzSetting) +
                                                       " MHz XCLK on again (wake-failure reboot count kept: a wake "
                                                       "failure reboot brings the fallback back)");
            sleepLocked(); // powered down now in the configured mode (unless off or a stream runs)
            return;
        }
        guardProbation = false;
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Camera idle power-down ran without wake failures for " + period +
                                                   " after the fallback");
    }
    if (wakeGuardRead() != 0)
    {
        wakeGuardWrite(0);
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Flow round with a camera image: camera wake reboot count reset");
    }
}

void CCamera::SetPreviewPending(bool pending)
{
    CameraLockGuard lock;
    if (!lock.locked())
    {
        lockTimeout("SetPreviewPending");
        return;
    }
    previewPending = pending;
}

esp_err_t CCamera::SetXclkMHz(int mhz, bool diagOverride, bool *appliedNow)
{
    if (appliedNow)
    {
        *appliedNow = false;
    }
    if (!cameraXclkMhzValid(mhz))
    {
        return ESP_ERR_INVALID_ARG;
    }
    CameraLockGuard lock;
    if (!lock.locked())
    {
        lockTimeout("SetXclkMHz");
        return ESP_ERR_TIMEOUT;
    }
    if (diagOverride)
    {
        xclkMhzOverride = mhz;
    }
    else
    {
        xclkMhzConfig = mhz;
    }
    updateXclkSetting();
    mhz = xclkMhzSetting;
    if (!camDriverUp || (idleSleepMode != CAMERA_IDLE_OFF) || (camera_config.xclk_freq_hz == mhz * 1000000) ||
        !CCstatus.CameraInitSuccessful)
    {
        return ESP_OK; // used at the next init / wake
    }

    // Running at another clock: re-init now. A runtime re-init: a crash in it counts as a failed wake, so the re-init
    // (driver init, the sensor settings and, on failure, the driver clean-up, as in wakeLocked()) runs under the wake
    // marker; the log lines below do not.
    esp_err_t err;
    {
        WakeInProgress marker;
        err = driverInitLocked();
        if (err == ESP_OK)
        {
            if (sensorSettingsKnown || previewPending)
            {
                applySettingsLocked();
            }
        }
        else
        {
            if (camDriverUp) // unknown sensor module: stop the driver again
            {
                esp_camera_deinit();
                camDriverUp = false;
            }
            parkLocked();
        }
    }
    if (err != ESP_OK)
    {
        idleSleepMode = CAMERA_IDLE_FULL; // the next capture tries a wake (with the PWDN reset retry)
        freshLightWake = false;
        firstGrabPending = false;         // that wake sets it again
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Camera re-init at " + std::to_string(mhz) +
                                                    " MHz XCLK failed; the next capture tries again");
        return (err == ESP_ERR_NOT_SUPPORTED) ? ESP_FAIL : err;
    }
    wakeDoneUs = esp_timer_get_time();
    freshLightWake = false;  // a full re-init, not a light wake
    firstGrabPending = true; // the first grab after it runs under the wake marker
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Camera re-initialised at " + std::to_string(mhz) + " MHz XCLK");
    if (appliedNow)
    {
        *appliedNow = true;
    }
    return ESP_OK;
}

void CCamera::SetWakeSettleOverride(int ms)
{
    settleOverrideMs = (ms < 0) ? -1
                                : ((ms > CAMERA_WAKE_SETTLE_MAX_OVERRIDE_MS) ? CAMERA_WAKE_SETTLE_MAX_OVERRIDE_MS : ms);
}

void CCamera::GetIdleStatus(camera_idle_status_t *st)
{
    st->idleConfigured = idleConfigured;
    st->idleOverride = idleOverride;
    st->idleMode = idleMode();
    st->driverUp = camDriverUp;
    st->asleep = idleSleepMode;
    st->streams = streamCount.load();
    st->xclkMhz = xclkMhzSetting;
    st->xclkMhzConfig = xclkMhzConfig;
    st->xclkMhzOverride = xclkMhzOverride;
    st->xclkMhzRunning = (camDriverUp && (idleSleepMode == CAMERA_IDLE_OFF)) ? (camera_config.xclk_freq_hz / 1000000) : 0;
    st->settleMs = settleMs();
    st->settleOverrideMs = settleOverrideMs;
    st->wakes = wakeCount;
    st->lightWakes = lightWakeCount;
    st->lightWakeFallbacks = lightWakeFallbackCount;
    st->lightWakeRegsLost = lightWakeRegsLostCount;
    st->wakeFailures = wakeFailCount;
    st->sleeps = sleepCount;
    st->lastWakeMs = lastWakeMs;
    st->maxWakeMs = maxWakeMs;
    st->previewPending = previewPending;
    st->fallback = wakeFallback;
    st->probation = guardProbation;
    st->guardRebootAtBoot = guardRebootAtBoot;
    st->crashResetAtBoot = crashResetAtBoot;
    st->wakeCrashAtBoot = wakeCrashAtBoot;
    st->resetReasonAtBoot = resetReasonAtBoot;
    st->guardRebootsAtBoot = guardRebootsAtBoot;
    st->flowWakeFailsInRow = flowWakeFailsInRow;
}

sensor_t *CCamera::SensorAwake(const char *who)
{
    if (((idleSleepMode != CAMERA_IDLE_OFF) || !camDriverUp) && !wakeLocked(who))
    {
        return NULL;
    }
    return esp_camera_sensor_get();
}

esp_err_t CCamera::DiagBurst(int n, camera_burst_frame_t *frames, int *wake_ms, int *total_ms)
{
    *wake_ms = 0;
    *total_ms = 0;
    if ((n < 1) || (n > CAMERA_BURST_MAX))
    {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < n; i++)
    {
        frames[i].ms = 0;
        frames[i].bytes = 0;
    }
    CameraLockGuard lock;
    if (!lock.locked())
    {
        lockTimeout("DiagBurst");
        return ESP_ERR_TIMEOUT;
    }
    if (cameraOff("DiagBurst"))
    {
        return ESP_ERR_INVALID_STATE;
    }
    const bool wasUp = camDriverUp && (idleSleepMode == CAMERA_IDLE_OFF);
    const int64_t t0 = esp_timer_get_time();
    if (!wakeLocked("DiagBurst"))
    {
        return ESP_FAIL;
    }
    if (!wasUp)
    {
        *wake_ms = (int)msSince(t0);
    }
    // Just woken or (re)initialised, no frame since: the first grab runs under the wake marker (as in grabFrameLocked())
    const bool justWoken = firstGrabPending;
    freshLightWake = false;
    esp_err_t res = ESP_OK;
    const int64_t tb = esp_timer_get_time();
    for (int i = 0; i < n; i++)
    {
        const int64_t tf = esp_timer_get_time();
        camera_fb_t *fb;
        {
            WakeInProgress marker(justWoken && (i == 0));
            fb = esp_camera_fb_get();
            firstGrabPending = false; // grabbed (frame or not)
        }
        frames[i].ms = (uint32_t)msSince(tf);
        if (!fb)
        {
            res = ESP_FAIL; // 4 s timeout: stop (the flow task may wait for the lock)
            break;
        }
        frames[i].bytes = fb->len;
        esp_camera_fb_return(fb);
    }
    *total_ms = (int)msSince(tb);
    sleepLocked();
    return res;
}

const camera_config_t *CCamera::GetCameraConfig(void)
{
    return &camera_config;
}

bool CCamera::isDeinitialisedOnPurpose(void)
{
    return camDeinitOnPurpose;
}

bool CCamera::Lock(TickType_t wait)
{
    return (camLock != NULL) && (xSemaphoreTakeRecursive(camLock, wait) == pdTRUE);
}

void CCamera::Unlock(void)
{
    xSemaphoreGiveRecursive(camLock);
}

bool CCamera::testCamera(void)
{
    bool success;
    CameraLockGuard lock;
    if (!lock.locked())
    {
        lockTimeout("testCamera");
        return false;
    }
    if (cameraOff("testCamera") || !wakeLocked("testCamera"))
    {
        return false;
    }
    // Just woken or (re)initialised, no frame since: the grab runs under the wake marker (as in grabFrameLocked())
    freshLightWake = false;
    camera_fb_t *fb;
    {
        WakeInProgress marker(firstGrabPending);
        fb = esp_camera_fb_get();
        firstGrabPending = false; // grabbed (frame or not)
    }

    if (fb)
    {
        success = true;
    }
    else
    {
        success = false;
    }

    esp_camera_fb_return(fb);

    return success;
}

void CCamera::ledc_init(void)
{
#ifdef USE_PWM_LEDFLASH
    // Prepare and then apply the LEDC PWM timer configuration
    ledc_timer_config_t ledc_timer = {};

    ledc_timer.speed_mode = LEDC_MODE;
    ledc_timer.timer_num = LEDC_TIMER;
    ledc_timer.duty_resolution = LEDC_DUTY_RES;
    ledc_timer.freq_hz = LEDC_FREQUENCY; // Set output frequency at 5 kHz
    ledc_timer.clk_cfg = LEDC_AUTO_CLK;

    ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

    // Prepare and then apply the LEDC PWM channel configuration
    ledc_channel_config_t ledc_channel = {};

    ledc_channel.speed_mode = LEDC_MODE;
    ledc_channel.channel = LEDC_CHANNEL;
    ledc_channel.timer_sel = LEDC_TIMER;
    ledc_channel.intr_type = LEDC_INTR_DISABLE;
    ledc_channel.gpio_num = LEDC_OUTPUT_IO;
    ledc_channel.duty = 0; // Set duty to 0%
    ledc_channel.hpoint = 0;
    // ledc_channel.flags.output_invert = LEDC_OUTPUT_INVERT;

    ESP_ERROR_CHECK(ledc_channel_config(&ledc_channel));
#endif
}

int CCamera::SetLEDIntensity(int _intrel)
{
    // CCstatus.ImageLedIntensity = (int)(std::min(std::max((float)0, _intrel), (float)100) / 100 * 8191)
    Camera.LedIntensity = (int)((float)(std::min(std::max(0, _intrel), 100)) / 100 * 8191);
    ESP_LOGD(TAG, "Set led_intensity to %i of 8191", Camera.LedIntensity);
    return Camera.LedIntensity;
}

bool CCamera::getCameraInitSuccessful(void)
{
    return CCstatus.CameraInitSuccessful;
}

esp_err_t CCamera::setSensorDatenFromCCstatus(void)
{
    CameraLockGuard lock; // the sensor is freed by esp_camera_deinit()
    if (!lock.locked())
    {
        lockTimeout("setSensorDatenFromCCstatus");
        return ESP_FAIL;
    }
    previewPending = false; // the saved settings are what the sensor gets from now on (also at the next wake)
    sensor_t *s = SensorAwake("setSensorDatenFromCCstatus");

    if (s != NULL)
    {
        sensorSettingsKnown = true; // CCstatus is complete: a wake applies it again
        s->set_framesize(s, CCstatus.ImageFrameSize);
		
        // s->set_contrast(s, CCstatus.ImageContrast);     // -2 to 2
        // s->set_brightness(s, CCstatus.ImageBrightness); // -2 to 2
        SetCamContrastBrightness(s, CCstatus.ImageContrast, CCstatus.ImageBrightness);
		
        s->set_saturation(s, CCstatus.ImageSaturation); // -2 to 2

        s->set_quality(s, CCstatus.ImageQuality); // 0 - 63
		
        // s->set_gainceiling(s, CCstatus.ImageGainceiling); // Image gain (GAINCEILING_x2, x4, x8, x16, x32, x64 or x128)
        SetCamGainceiling(s, CCstatus.ImageGainceiling);
		
        s->set_gain_ctrl(s, CCstatus.ImageAgc);     // 0 = disable , 1 = enable
        s->set_exposure_ctrl(s, CCstatus.ImageAec); // 0 = disable , 1 = enable
        s->set_hmirror(s, CCstatus.ImageHmirror); // 0 = disable , 1 = enable
        s->set_vflip(s, CCstatus.ImageVflip);     // 0 = disable , 1 = enable
		
        s->set_whitebal(s, CCstatus.ImageAwb);     // 0 = disable , 1 = enable
        s->set_aec2(s, CCstatus.ImageAec2);       // 0 = disable , 1 = enable
        s->set_aec_value(s, CCstatus.ImageAecValue); // 0 to 1200
        // s->set_special_effect(s, CCstatus.ImageSpecialEffect); // 0 to 6 (0 - No Effect, 1 - Negative, 2 - Grayscale, 3 - Red Tint, 4 - Green Tint, 5 - Blue Tint, 6 - Sepia)
        SetCamSpecialEffect(s, CCstatus.ImageSpecialEffect);
        s->set_wb_mode(s, CCstatus.ImageWbMode);               // 0 to 4 - if awb_gain enabled (0 - Auto, 1 - Sunny, 2 - Cloudy, 3 - Office, 4 - Home)
        s->set_ae_level(s, CCstatus.ImageAeLevel);   // -2 to 2
		
        s->set_dcw(s, CCstatus.ImageDcw); // 0 = disable , 1 = enable
        s->set_bpc(s, CCstatus.ImageBpc); // 0 = disable , 1 = enable
        s->set_wpc(s, CCstatus.ImageWpc); // 0 = disable , 1 = enable
        s->set_awb_gain(s, CCstatus.ImageAwbGain); // 0 = disable , 1 = enable
        s->set_agc_gain(s, CCstatus.ImageAgcGain);   // 0 to 30
		
        s->set_raw_gma(s, CCstatus.ImageRawGma); // 0 = disable , 1 = enable
        s->set_lenc(s, CCstatus.ImageLenc);         // 0 = disable , 1 = enable

        // s->set_sharpness(s, CCstatus.ImageSharpness);   // auto-sharpness is not officially supported, default to 0
        SetCamSharpness(CCstatus.ImageAutoSharpness, CCstatus.ImageSharpness);
        s->set_denoise(s, CCstatus.ImageDenoiseLevel); // The OV2640 does not support it, OV3660 and OV5640 (0 to 8)

        TickType_t cam_xDelay = 100 / portTICK_PERIOD_MS;
        vTaskDelay(cam_xDelay);

        return ESP_OK;
    }
    else
    {
        return ESP_FAIL;
    }
}

esp_err_t CCamera::getSensorDatenToCCstatus(void)
{
    CameraLockGuard lock; // the sensor is freed by esp_camera_deinit()
    if (!lock.locked())
    {
        lockTimeout("getSensorDatenToCCstatus");
        return ESP_FAIL;
    }
    if ((idleSleepMode != CAMERA_IDLE_OFF) && sensorSettingsKnown && !previewPending)
    {
        return ESP_OK; // powered down (idle): CCstatus is what a wake applies, no wake needed to read it
    }
    sensor_t *s = SensorAwake("getSensorDatenToCCstatus");

    if (s != NULL)
    {
        CCstatus.CamSensor_id = s->id.PID;

        CCstatus.ImageFrameSize = (framesize_t)s->status.framesize;
		
        CCstatus.ImageContrast = s->status.contrast;
        CCstatus.ImageBrightness = s->status.brightness;
        CCstatus.ImageSaturation = s->status.saturation;
		
        CCstatus.ImageQuality = s->status.quality;
		
        CCstatus.ImageGainceiling = (gainceiling_t)s->status.gainceiling;

        CCstatus.ImageAgc = s->status.agc;
        CCstatus.ImageAec = s->status.aec;
        CCstatus.ImageHmirror = s->status.hmirror;
        CCstatus.ImageVflip = s->status.vflip;
		
        CCstatus.ImageAwb = s->status.awb;
        CCstatus.ImageAec2 = s->status.aec2;
        CCstatus.ImageAecValue = s->status.aec_value;
        CCstatus.ImageSpecialEffect = s->status.special_effect;
        CCstatus.ImageWbMode = s->status.wb_mode;
        CCstatus.ImageAeLevel = s->status.ae_level;
		
        CCstatus.ImageDcw = s->status.dcw;
        CCstatus.ImageBpc = s->status.bpc;
        CCstatus.ImageWpc = s->status.wpc;
        CCstatus.ImageAwbGain = s->status.awb_gain;
        CCstatus.ImageAgcGain = s->status.agc_gain;
		
        CCstatus.ImageRawGma = s->status.raw_gma;
        CCstatus.ImageLenc = s->status.lenc;

        // CCstatus.ImageSharpness = s->status.sharpness; // gibt -1 zurück, da es nicht unterstützt wird
        CCstatus.ImageDenoiseLevel = s->status.denoise;

        return ESP_OK;
    }
    else
    {
        return ESP_FAIL;
    }
}

// on the OV5640, gainceiling must be set with the real value (x2>>>gainceilingLevel = 2, .... x128>>>gainceilingLevel = 128)
int CCamera::SetCamGainceiling(sensor_t *s, gainceiling_t gainceilingLevel)
{
	int ret = 0;
		
    if (CCstatus.CamSensor_id == OV2640_PID)
    {
        ret = s->set_gainceiling(s, gainceilingLevel); // Image gain (GAINCEILING_x2, x4, x8, x16, x32, x64 or x128)
    }
    else
    {
        int _level = (1 << ((int)gainceilingLevel + 1));

        ret = s->set_reg(s, 0x3A18, 0xFF, (_level >> 8) & 3) || s->set_reg(s, 0x3A19, 0xFF, _level & 0xFF);

        if (ret == 0)
        {
            // ESP_LOGD(TAG, "Set gainceiling to: %d", gainceilingLevel);
            s->status.gainceiling = gainceilingLevel;
        }
    }

    return ret;
}

void CCamera::SetCamSharpness(bool autoSharpnessEnabled, int sharpnessLevel)
{
    CameraLockGuard lock; // the sensor is freed by esp_camera_deinit()
    if (!lock.locked())
    {
        lockTimeout("SetCamSharpness");
        return;
    }
    sensor_t *s = SensorAwake("SetCamSharpness");

    if (s != NULL)
    {
        if (CCstatus.CamSensor_id == OV2640_PID)
        {
            sharpnessLevel = min(2, max(-2, sharpnessLevel));
            // The OV2640 does not officially support sharpness, so the detour is made with the ov2640_sharpness.cpp.
            if (autoSharpnessEnabled)
            {
                ov2640_enable_auto_sharpness(s);
            }
            else
            {
                ov2640_set_sharpness(s, sharpnessLevel);
            }
        }
        else
        {
            sharpnessLevel = min(3, max(-3, sharpnessLevel));
            // for CAMERA_OV5640 and CAMERA_OV3660
            if (autoSharpnessEnabled)
            {
                // autoSharpness is not supported, default to zero
                s->set_sharpness(s, 0);
            }
            else
            {
                s->set_sharpness(s, sharpnessLevel);
            }
        }
    }
    else
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "SetCamSharpness, Failed to get Cam control structure");
    }
}

void CCamera::SetCamSpecialEffect(sensor_t *s, int specialEffect)
{
    if (CCstatus.CamSensor_id == OV2640_PID)
    {
        ov2640_set_special_effect(s, specialEffect);
    }
    else
    {
        s->set_special_effect(s, specialEffect);
    }
}

void CCamera::SetCamContrastBrightness(sensor_t *s, int _contrast, int _brightness)
{
    if (CCstatus.CamSensor_id == OV2640_PID)
    {
        ov2640_set_contrast_brightness(s, _contrast, _brightness);
    }
    else
    {
        s->set_contrast(s, _contrast);     // -2 to 2
        s->set_brightness(s, _brightness); // -2 to 2
    }
}

// - It always zooms to the image center when offsets are zero
// - if imageSize = 0 then the image is not zoomed
// - if imageSize = max value, then the image is fully zoomed in
// - a zoom step is >>> Width + 32 px / Height + 24 px
void CCamera::SanitizeZoomParams(int imageSize, int frameSizeX, int frameSizeY, int &imageWidth, int &imageHeight, int &zoomOffsetX, int &zoomOffsetY)
{
    // for OV2640, This works only if the aspect ratio of 4:3 is preserved in the window size.
    // use only values divisible by 8 without remainder
    imageWidth = CCstatus.ImageWidth + (imageSize * 4 * 8);
    imageHeight = CCstatus.ImageHeight + (imageSize * 3 * 8);

    int _maxX = frameSizeX - imageWidth;
    int _maxY = frameSizeY - imageHeight;

    if ((abs(zoomOffsetX) * 2) > _maxX)
    {
        if (zoomOffsetX > 0)
        {
            zoomOffsetX = _maxX;
        }
        else
        {
            zoomOffsetX = 0;
        }
    }
    else
    {
        if (zoomOffsetX > 0)
        {
            zoomOffsetX = ((_maxX / 2) + zoomOffsetX);
        }
        else
        {
            zoomOffsetX = ((_maxX / 2) + zoomOffsetX);
        }
    }

    if ((abs(zoomOffsetY) * 2) > _maxY)
    {
        if (zoomOffsetY > 0)
        {
            zoomOffsetY = _maxY;
        }
        else
        {
            zoomOffsetY = 0;
        }
    }
    else
    {
        if (zoomOffsetY > 0)
        {
            zoomOffsetY = ((_maxY / 2) + zoomOffsetY);
        }
        else
        {
            zoomOffsetY = ((_maxY / 2) + zoomOffsetY);
        }
    }
}

void CCamera::SetZoomSize(bool zoomEnabled, int zoomOffsetX, int zoomOffsetY, int imageSize, int imageVflip)
{
    CameraLockGuard lock; // the sensor is freed by esp_camera_deinit()
    if (!lock.locked())
    {
        lockTimeout("SetZoomSize");
        return;
    }
    sensor_t *s = SensorAwake("SetZoomSize");

    if (s != NULL)
    {
        if (zoomEnabled)
        {
            int _imageSize_temp = 0;
            int _imageWidth = CCstatus.ImageWidth;
            int _imageHeight = CCstatus.ImageHeight;
            int _offsetx = zoomOffsetX;
            int _offsety = zoomOffsetY;
            int frameSizeX;
            int frameSizeY;

            switch (CCstatus.CamSensor_id)
            {
            case OV5640_PID:
                frameSizeX = 2592;
                frameSizeY = 1944;
                // max imageSize = ((frameSizeX - CCstatus.ImageWidth) / 8 / 4) - 1
                // 59 = ((2560 - 640) / 8 / 4) - 1
                if (imageSize < 59)
                {
                    _imageSize_temp = (59 - imageSize);
                }
                SanitizeZoomParams(_imageSize_temp, frameSizeX, frameSizeY, _imageWidth, _imageHeight, _offsetx, _offsety);
                SetCamWindow(s, frameSizeX, frameSizeY, _offsetx, _offsety, _imageWidth, _imageHeight, CCstatus.ImageWidth, CCstatus.ImageHeight, imageVflip);
                break;

            case OV3660_PID:
                frameSizeX = 2048;
                frameSizeY = 1536;
                // max imageSize = ((frameSizeX - CCstatus.ImageWidth) / 8 / 4) -1
                // 43 = ((2048 - 640) / 8 / 4) - 1
                if (imageSize < 43)
                {
                    _imageSize_temp = (43 - imageSize);
                }
                SanitizeZoomParams(_imageSize_temp, frameSizeX, frameSizeY, _imageWidth, _imageHeight, _offsetx, _offsety);
                SetCamWindow(s, frameSizeX, frameSizeY, _offsetx, _offsety, _imageWidth, _imageHeight, CCstatus.ImageWidth, CCstatus.ImageHeight, imageVflip);
                break;

            case OV2640_PID:
                frameSizeX = 1600;
                frameSizeY = 1200;
                // max imageSize = ((frameSizeX - CCstatus.ImageWidth) / 8 / 4) -1
                // 29 = ((1600 - 640) / 8 / 4) - 1
                if (imageSize < 29)
                {
                    _imageSize_temp = (29 - imageSize);
                }
                SanitizeZoomParams(_imageSize_temp, frameSizeX, frameSizeY, _imageWidth, _imageHeight, _offsetx, _offsety);
                SetCamWindow(s, frameSizeX, frameSizeY, _offsetx, _offsety, _imageWidth, _imageHeight, CCstatus.ImageWidth, CCstatus.ImageHeight, imageVflip);
                break;

            default:
                // do nothing
                break;
            }
        }
        else
        {
            s->set_framesize(s, CCstatus.ImageFrameSize);
        }
    }
}

void CCamera::SetQualityZoomSize(int qual, framesize_t resol, bool zoomEnabled, int zoomOffsetX, int zoomOffsetY, int imageSize, int imageVflip)
{
    CameraLockGuard lock; // the sensor is freed by esp_camera_deinit()
    if (!lock.locked())
    {
        lockTimeout("SetQualityZoomSize");
        return;
    }
    sensor_t *s = SensorAwake("SetQualityZoomSize");

    // OV2640 has no lower limit on jpeg quality
    if (CCstatus.CamSensor_id == OV5640_PID)
    {
        qual = min(63, max(8, qual));
    }

    SetImageWidthHeightFromResolution(resol);

    if (s != NULL)
    {
        s->set_quality(s, qual);
        SetZoomSize(zoomEnabled, zoomOffsetX, zoomOffsetY, imageSize, imageVflip);
    }
    else
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "SetQualityZoomSize, Failed to get Cam control structure");
    }
}

void CCamera::SetCamWindow(sensor_t *s, int frameSizeX, int frameSizeY, int xOffset, int yOffset, int xTotal, int yTotal, int xOutput, int yOutput, int imageVflip)
{
    if (CCstatus.CamSensor_id == OV2640_PID)
    {
        s->set_res_raw(s, 0, 0, 0, 0, xOffset, yOffset, xTotal, yTotal, xOutput, yOutput, false, false);
    }
    else
    {
        // for CAMERA_OV5640 and CAMERA_OV3660
        bool scale = !(xOutput == xTotal && yOutput == yTotal);
        bool binning = (xTotal >= (frameSizeX >> 1));

        if (imageVflip == true)
        {
            s->set_res_raw(s, xOffset, yOffset, xOffset + xTotal - 1, yOffset + yTotal - 1, 0, 0, frameSizeX, frameSizeY, xOutput, yOutput, scale, binning);
        }
        else
        {
            s->set_res_raw(s, xOffset, yOffset, xOffset + xTotal, yOffset + yTotal, 0, 0, frameSizeX, frameSizeY, xOutput, yOutput, scale, binning);
        }
    }
}

static size_t jpg_encode_stream(void *arg, size_t index, const void *data, size_t len)
{
    jpg_chunking_t *j = (jpg_chunking_t *)arg;

    if (!index)
    {
        j->len = 0;
    }

    if (httpd_resp_send_chunk(j->req, (const char *)data, len) != ESP_OK)
    {
        return 0;
    }

    j->len += len;

    return len;
}

// With the camera lock held and a frame from grabFrameLocked() in hand: a PSRAM copy of the picture's JPEG bytes
// (buf / len: the frame's, or the demo image's), so that the frame buffer can be returned and the camera powered down
// (sleepLocked()) before the bytes are used: decoded (flow) or sent over HTTP (/capture, /img_tmp/raw.jpg). A running
// camera disturbs WiFi (at 20 MHz /capture sent truncated pictures while the camera stayed awake for the transfer).
// NULL if there is nothing to copy or no PSRAM for it (one warning until a copy succeeds again): the caller then uses
// the frame buffer with the camera awake, as before. Free with heap_caps_free().
static uint8_t *copyPictureLocked(const uint8_t *buf, size_t len, const char *who)
{
    if ((buf == NULL) || (len == 0))
    {
        return NULL;
    }
    static bool copyFailLogged = false; // camera lock held: one warning until a copy succeeds again
    uint8_t *copy = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy == NULL)
    {
        if (!copyFailLogged)
        {
            copyFailLogged = true;
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string(who) + ": no PSRAM for a " + std::to_string(len) +
                                                       " byte copy of the picture (" + memInfo() +
                                                       "): the camera stays on until the picture is used (logged "
                                                       "once until a copy succeeds again)");
        }
        return NULL;
    }
    copyFailLogged = false;
    memcpy(copy, buf, len);
    return copy;
}

// Flow capture (CaptureToBasisImage(), lock held by the caller) whose wake failed or gave no frame: the first time
// the round is skipped (ESP_ERR_NOT_FINISHED, ClassFlowControll ends the round without an image); the second time in
// a row the wake-failure reboot count (RTC memory) is raised and the device reboots. After
// CAMERA_WAKE_GUARD_REBOOTS such reboots in a row the next boot keeps the camera on (CheckWakeRebootGuard()).
static esp_err_t flowWakeFailedLocked(CameraLockGuard &lock, const char *what)
{
    flowWakeFailsInRow++;
    if (flowWakeFailsInRow < 2)
    {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string("CaptureToBasisImage: ") + what + " (" + memInfo() +
                                                   "): this round is skipped; the next failure reboots");
        sleepLocked(); // powered down again until the next round (no-op if the driver is down)
        return ESP_ERR_NOT_FINISHED;
    }
    const uint32_t reboots = cameraWakeGuardCountRaise(wakeGuardRead()); // saturated: never wraps to 0
    wakeGuardWrite(reboots);
    wakeGuardRebootFlagSet(true); // the next boot is a guard reboot (CheckWakeRebootGuard(): fallback at the count),
                                  // set now so that a crash in the log write below still counts as one
    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("CaptureToBasisImage: ") + what + " again (" + memInfo() +
                                                "), most probably a hardware problem. System will reboot (camera wake "
                                                "reboot " + std::to_string(reboots) + "; after " +
                                                std::to_string(CAMERA_WAKE_GUARD_REBOOTS) +
                                                " in a row the camera stays on (fallback) for " +
                                                std::to_string(CAMERA_WAKE_GUARD_RECOVER_ROUNDS) +
                                                " flow rounds with an image or 24 h)");
    lock.unlock(); // task_reboot deletes this (flow) task: it must not own the camera lock then
    doReboot();
    return ESP_FAIL;
}

int CCamera::ClampCaptureDelay(int delay, const char *who)
{
    const int capped = captureFlashDelayClampMs(delay);
    if (capped == delay)
    {
        return delay;
    }
    // A quiet safety net: WaitBeforeTakingPicture is capped where it is read (config.ini, setup page; one ERROR there)
    // and the handlers' query values come through here first, so one warning per new capped value, not per call
    static std::atomic<int> lastLogged{0}; // 0 is never capped
    if (lastLogged.exchange(delay) != delay)
    {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string(who) + ": flash delay " + std::to_string(delay) +
                                                   " ms capped to " + std::to_string(CAPTURE_FLASH_DELAY_MAX_MS) +
                                                   " ms (the wait holds the camera lock; logged again only for "
                                                   "another value)");
    }
    return capped;
}

void CCamera::FlowCaptureFailed(void)
{
    flowCaptureOk = false; // flow task only (as in CaptureToBasisImage())
}

// true if _Image is an RGB image whose buffer holds its width x height x 3 bytes (its allocation, getMemsize()); else
// one error line (until a target fits again) and false. Flow task only.
static bool captureTargetFits(CImageBasis *_Image, const char *who)
{
    static std::atomic<bool> targetLogged{false};
    const int w = _Image->width;
    const int h = _Image->height;
    const int64_t need = (int64_t)w * (int64_t)h * 3;
    const int have = _Image->getMemsize();
    if ((_Image->rgb_image != NULL) && (_Image->channels == 3) && (w > 0) && (h > 0) && (need <= (int64_t)have))
    {
        targetLogged.store(false);
        return true;
    }
    if (!targetLogged.exchange(true))
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string(who) + ": raw image " + std::to_string(w) + "x" +
                                                    std::to_string(h) + "x" + std::to_string(_Image->channels) +
                                                    (_Image->rgb_image ? "" : " without a buffer") + " does not fit "
                                                    "its " + std::to_string(have) +
                                                    " byte buffer (RGB needed): no picture (logged once until it "
                                                    "fits again)");
    }
    return false;
}

esp_err_t CCamera::CaptureToBasisImage(CImageBasis *_Image, int delay)
{
#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("CaptureToBasisImage - Start");
#endif

    // Any return other than ESP_OK means no picture in _Image: the flow skips the rest of the round
    // (ClassFlowTakeImage::CaptureSkipped()) and the round does not count as one with an image (FlowRoundDone()).
    // flowCaptureOk is only used by the flow task (here and FlowRoundDone()), so it is cleared before the lock
    flowCaptureOk = false;

    // WaitBeforeTakingPicture x 1000: waited with the camera lock held (a mistyped value would block the camera)
    delay = ClampCaptureDelay(delay, "CaptureToBasisImage");

    // The target must have an RGB buffer that holds its own width x height (the copy below writes that much): no
    // buffer or a size the buffer was not allocated for, no picture. _Image is not blanked here: on success the copy
    // overwrites all of it; with no picture the caller blanks it (ClassFlowTakeImage::takePictureWithFlash())
    if ((_Image == NULL) || !captureTargetFits(_Image, "CaptureToBasisImage"))
    {
        return ESP_FAIL;
    }

    // Held until the frame buffer is returned: /api/v1/diag?camera=deinit|init waits for it
    CameraLockGuard lock;
    if (!lock.locked())
    {
        lockTimeout("CaptureToBasisImage");
        return ESP_FAIL;
    }
    if (cameraOff("CaptureToBasisImage")) // switched off on purpose: no frame, no reboot
    {
        return ESP_FAIL;
    }
    // This capture wakes the camera, or it was woken / re-initialised and no frame has been grabbed since
    // (firstGrabPending; e.g. a SetXclkMHz() re-init or a settings wake (SensorAwake()) just before the capture)
    const bool woken = !camDriverUp || (idleSleepMode != CAMERA_IDLE_OFF) || firstGrabPending;
    if (!wakeLocked("CaptureToBasisImage")) // powered down (idle) and all wake tries failed
    {
        return flowWakeFailedLocked(lock, "camera wake failed");
    }

    LEDOnOff(true); // Status-LED on

    if (delay > 0)
    {
        LightOnOff(true); // Flash-LED on
        const TickType_t xDelay = delay / portTICK_PERIOD_MS;
        vTaskDelay(xDelay);
    }

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("CaptureToBasisImage - After LightOn");
#endif

    camera_fb_t *fb = grabFrameLocked("CaptureToBasisImage"); // first grab after a wake: under the wake marker

    if (!fb)
    {
        LEDOnOff(false);   // Status-LED off
        LightOnOff(false); // Flash-LED off

        if (woken)
        {
            // No frame after this capture's wake: as a failed wake (skip one round, then reboot; reboot-loop guard)
            return flowWakeFailedLocked(lock, "no frame after the camera wake");
        }
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "is not working anymore (CaptureToBasisImage) - most probably caused "
                                                "by a hardware problem (instablility, ...). System will reboot.");
        lock.unlock(); // task_reboot deletes this (flow) task: it must not own the camera lock then
        doReboot();

        return ESP_FAIL;
    }
    flowWakeFailsInRow = 0;
    flowCaptureOk = true;

    // The driver's own frame buffer: put back before esp_camera_fb_return() (the demo image takes its place below,
    // and esp_camera_deinit(), i.e. every full power-down, frees the frame's buffer pointer)
    uint8_t *const camBuf = fb->buf;
    const size_t camLen = fb->len;
    // Read with the camera lock held (also used below once it is released); demoWanted: off at once on
    // useDemoMode(false), even when that timed out on the lock
    const bool demo = isDemoActive();
    if (demo)
    {
        // Use images stored on SD-Card instead of camera image
        /* Replace Framebuffer with image from SD-Card */
        loadNextDemoImage(fb);
    }

    // The JPEG copied out, the frame buffer returned and the camera powered down (idle setting) right after the frame
    // is taken: the decode below, the rest of the round (alignment, digits, MQTT / InfluxDB / webhook publishing)
    // and any other task's network traffic run with the camera off. No PSRAM for the copy: decoded from the frame
    // buffer with the camera awake, as before.
    // The picture size the camera was set to, read with the camera lock held: SetQualityZoomSize() (e.g. the setup
    // page preview) can change CCstatus once the lock is released below
    const int camWidth = CCstatus.ImageWidth;
    const int camHeight = CCstatus.ImageHeight;
    const size_t picLen = fb->len;
    uint8_t *pic = copyPictureLocked(fb->buf, picLen, "CaptureToBasisImage");
    if (pic)
    {
        fb->buf = camBuf;
        fb->len = camLen;
        esp_camera_fb_return(fb);
        fb = NULL;
        LEDOnOff(false); // Status-LED off
        if (delay > 0)
        {
            LightOnOff(false); // Flash-LED off
        }
        sleepLocked(); // idle power-down until the next capture
        lock.unlock(); // the camera is not used below
    }

    CImageBasis *_zwImage = new CImageBasis("zwImage");

    if (_zwImage)
    {
        // No reboot inside LoadFromMemory(): the camera lock may still be held here (see below)
        if (!_zwImage->LoadFromMemory(pic ? pic : fb->buf, (int)picLen, false))
        {
            if (pic)
            {
                heap_caps_free(pic);
            }
            else
            {
                fb->buf = camBuf;
                fb->len = camLen;
                esp_camera_fb_return(fb);
                LEDOnOff(false); // Status-LED off
                if (delay > 0)
                {
                    LightOnOff(false); // Flash-LED off
                }
            }
            delete _zwImage;
            flowCaptureOk = false; // no picture
            lock.unlock(); // task_reboot deletes this (flow) task: it must not own the camera lock then
            doReboot();
            return ESP_FAIL;
        }
    }
    else
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToBasisImage: Can't allocate _zwImage");
        flowCaptureOk = false; // no picture (returned below, after the frame buffer)
    }

    if (pic)
    {
        heap_caps_free(pic);
    }
    else
    {
        fb->buf = camBuf;
        fb->len = camLen;
        esp_camera_fb_return(fb);

#ifdef DEBUG_DETAIL_ON
        LogFile.WriteHeapInfo("CaptureToBasisImage - After fb_get");
#endif

        LEDOnOff(false); // Status-LED off

        if (delay > 0)
        {
            LightOnOff(false); // Flash-LED off
        }

        sleepLocked(); // idle power-down until the next capture
        lock.unlock();
    }

    //    TickType_t xDelay = 1000 / portTICK_PERIOD_MS;
    //    vTaskDelay( xDelay );  // wait for power to recover

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("CaptureToBasisImage - After LoadFromMemory");
#endif

    if (_zwImage == NULL)
    {
        return ESP_FAIL; // no picture (flowCaptureOk cleared above)
    }

    const int channels = 3; // LoadFromMemory() decodes to RGB (STBI_rgb); _Image is RGB (captureTargetFits())
    if (_zwImage->rgb_image == NULL)
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToBasisImage: no decoded picture to copy");
        delete _zwImage;
        flowCaptureOk = false; // no picture
        return ESP_FAIL;
    }
    // The decoded picture must have the target's size: a picture of another size (the camera's resolution changed
    // since the target was allocated, without a reboot; in demo mode a demo JPEG whose size is not ImageSize's) is
    // not copied, so no mixed or cut picture is read; the round is skipped. A lasting state (every round until a
    // reboot, or in demo mode until ImageSize or the demo pictures change), so one ERROR line (visible at the default
    // LogLevel 1) until a picture of the right size comes again (in demo mode: once per boot).
    // In demo mode the line is latched for the whole boot (never reset): the demo pictures cycle, so pictures of the
    // right size between them would otherwise log it again every cycle.
    static std::atomic<bool> sizeMismatchLogged{false};
    static std::atomic<bool> demoSizeMismatchLogged{false};
    if ((_zwImage->width != _Image->width) || (_zwImage->height != _Image->height))
    {
        if (!(demo ? demoSizeMismatchLogged : sizeMismatchLogged).exchange(true))
        {
            if (demo)
            {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToBasisImage: demo picture size " +
                                                            std::to_string(_zwImage->width) + "x" +
                                                            std::to_string(_zwImage->height) +
                                                            " differs from the raw image's " +
                                                            std::to_string(_Image->width) + "x" +
                                                            std::to_string(_Image->height) +
                                                            " (ImageSize): no picture, round skipped. Demo mode "
                                                            "needs demo pictures of ImageSize's size (the bundled "
                                                            "ones are 640x480: ImageSize VGA) (logged once per boot)");
            }
            else
            {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToBasisImage: picture size " +
                                                            std::to_string(_zwImage->width) + "x" +
                                                            std::to_string(_zwImage->height) + " (camera set to " +
                                                            std::to_string(camWidth) + "x" + std::to_string(camHeight) +
                                                            ") differs from the raw image's " +
                                                            std::to_string(_Image->width) + "x" +
                                                            std::to_string(_Image->height) +
                                                            ": no picture, rounds skipped until a reboot (the raw "
                                                            "image is allocated at start; logged once until the "
                                                            "sizes match again)");
            }
        }
        delete _zwImage;
        flowCaptureOk = false; // no picture
        return ESP_FAIL;
    }
    sizeMismatchLogged.store(false);
    const int width = _Image->width;
    const int height = _Image->height;

#ifdef DEBUG_DETAIL_ON
    std::string _zw = "Targetimage: " + std::to_string((int)_Image->rgb_image) + " Size: " + std::to_string(_Image->width) + ", " + std::to_string(_Image->height);
    _zw = _zw + " _zwImage: " + std::to_string((int)_zwImage->rgb_image) + " Size: " + std::to_string(_zwImage->width) + ", " + std::to_string(_zwImage->height);
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, _zw);
#endif

    // Same size and both RGB with a buffer of at least width x height x 3 bytes (captureTargetFits(); _zwImage was
    // decoded to exactly that): one copy of the whole picture. RGBImageLock() / RGBImageRelease() are advisory only
    // (CImageBasis never sets its islocked flag, so this neither locks nor waits; it returns the buffer): the copy is
    // safe because rawImage is only used by the flow task (this one) during a round.
    uint8_t *target = _Image->RGBImageLock();
    if (target == NULL)
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToBasisImage: raw image has no buffer: no picture");
        delete _zwImage;
        flowCaptureOk = false; // no picture
        return ESP_FAIL;
    }
    memcpy(target, _zwImage->rgb_image, (size_t)width * (size_t)height * (size_t)channels);
    _Image->RGBImageRelease();

    delete _zwImage;

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("CaptureToBasisImage - Done");
#endif

    return ESP_OK;
}

esp_err_t CCamera::CaptureToFile(std::string nm, int delay)
{
    string ftype;

    delay = ClampCaptureDelay(delay, "CaptureToFile"); // waited with the camera lock held

    CameraLockGuard lock; // held until the frame buffer is returned
    if (!lock.locked())
    {
        lockTimeout("CaptureToFile");
        return ESP_FAIL;
    }
    if (cameraOff("CaptureToFile") || !wakeLocked("CaptureToFile"))
    {
        return ESP_FAIL;
    }

    LEDOnOff(true); // Status-LED on

    if (delay > 0)
    {
        LightOnOff(true); // Flash-LED on
        const TickType_t xDelay = delay / portTICK_PERIOD_MS;
        vTaskDelay(xDelay);
    }

    camera_fb_t *fb = grabFrameLocked("CaptureToFile");

    if (!fb)
    {
        LEDOnOff(false);   // Status-LED off
        LightOnOff(false); // Flash-LED off
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToFile: Capture Failed. "
                                                "Check camera module and/or proper electrical connection");
        // doReboot();
        sleepLocked(); // idle power-down: the next capture starts the driver again

        return ESP_FAIL;
    }

    LEDOnOff(false); // Status-LED off

#ifdef DEBUG_DETAIL_ON
    ESP_LOGD(TAG, "w %d, h %d, size %d", fb->width, fb->height, fb->len);
#endif

    nm = FormatFileName(nm);

#ifdef DEBUG_DETAIL_ON
    ESP_LOGD(TAG, "Save Camera to: %s", nm.c_str());
#endif

    ftype = toUpper(getFileType(nm));

#ifdef DEBUG_DETAIL_ON
    ESP_LOGD(TAG, "Filetype: %s", ftype.c_str());
#endif

    uint8_t *buf = NULL;
    size_t buf_len = 0;
    bool converted = false;

    if (ftype.compare("BMP") == 0)
    {
        frame2bmp(fb, &buf, &buf_len);
        converted = true;
    }

    if (ftype.compare("JPG") == 0)
    {
        if (fb->format != PIXFORMAT_JPEG)
        {
            bool jpeg_converted = frame2jpg(fb, CCstatus.ImageQuality, &buf, &buf_len);
            converted = true;

            if (!jpeg_converted)
            {
                ESP_LOGE(TAG, "JPEG compression failed");
            }
        }
        else
        {
            buf_len = fb->len;
            buf = fb->buf;
        }
    }

    FILE *fp = fopen(nm.c_str(), "wb");

    if (fp == NULL)
    {
        // If an error occurs during the file creation
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToFile: Failed to open file " + nm);
    }
    else
    {
        fwrite(buf, sizeof(uint8_t), buf_len, fp);
        fclose(fp);
    }

    if (converted)
    {
        free(buf);
    }

    esp_camera_fb_return(fb);

    if (delay > 0)
    {
        LightOnOff(false); // Flash-LED off
    }

    sleepLocked(); // idle power-down until the next capture

    return ESP_OK;
}

esp_err_t CCamera::CaptureToHTTP(httpd_req_t *req, int delay)
{
    esp_err_t res = ESP_OK;
    size_t fb_len = 0;
    int64_t fr_start = esp_timer_get_time();

    delay = ClampCaptureDelay(delay, "CaptureToHTTP"); // waited with the camera lock held

    CameraLockGuard lock; // held until the frame buffer is returned (before the HTTP send, see below)
    if (!lock.locked())
    {
        lockTimeout("CaptureToHTTP");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera busy");
        return ESP_FAIL;
    }
    if (cameraOff("CaptureToHTTP"))
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera not initialised");
        return ESP_FAIL;
    }
    if (!wakeLocked("CaptureToHTTP"))
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera wake failed");
        return ESP_FAIL;
    }

    LEDOnOff(true); // Status-LED on

    if (delay > 0)
    {
        LightOnOff(true); // Flash-LED on
        const TickType_t xDelay = delay / portTICK_PERIOD_MS;
        vTaskDelay(xDelay);
    }

    camera_fb_t *fb = grabFrameLocked("CaptureToHTTP");

    if (!fb)
    {
        LEDOnOff(false);   // Status-LED off
        LightOnOff(false); // Flash-LED off
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToHTTP: Capture Failed. "
                                                "Check camera module and/or proper electrical connection");
        httpd_resp_send_500(req);
        //        doReboot();
        sleepLocked(); // idle power-down: the next capture starts the driver again

        return ESP_FAIL;
    }

    LEDOnOff(false); // Status-LED off
    if (delay > 0)
    {
        LightOnOff(false); // Flash-LED off: the frame is taken, off before the send on every path
    }

    // The driver's own frame buffer: put back before esp_camera_fb_return() (the demo image takes its place below,
    // and esp_camera_deinit(), i.e. every full power-down, frees the frame's buffer pointer)
    uint8_t *const camBuf = fb->buf;
    const size_t camLen = fb->len;
    const bool demo = isDemoActive(); // read once with the lock held: see CaptureToBasisImage()
    if (demo)
    {
        // Use images stored on SD-Card instead of camera image
        LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Using Demo image!");
        /* Replace Framebuffer with image from SD-Card */
        loadNextDemoImage(fb);
    }

    // The JPEG copied to PSRAM, the frame buffer returned, the camera powered down (idle setting) and the camera lock
    // released before the bytes go out: the camera is off during the network transfer (bench, 20 MHz with the camera
    // awake for the send: 5,645 of about 12,600 bytes in 11.8 s, then httpd send error 11). No PSRAM for the copy (or
    // no JPEG): sent from the frame buffer with the camera awake and the lock held, as before.
    uint8_t *pic = NULL;
    size_t picLen = 0;
    if (demo || (fb->format == PIXFORMAT_JPEG))
    {
        picLen = fb->len;
        pic = copyPictureLocked(fb->buf, picLen, "CaptureToHTTP");
    }
    if (pic)
    {
        fb->buf = camBuf;
        fb->len = camLen;
        esp_camera_fb_return(fb);
        fb = NULL;
        sleepLocked(); // idle power-down until the next capture
        lock.unlock(); // not held during the network transfer
    }

    res = httpd_resp_set_type(req, "image/jpeg");

    if (res == ESP_OK)
    {
        res = httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=raw.jpg");
    }

    if (res == ESP_OK)
    {
        if (pic)
        {
            fb_len = picLen;
            res = httpd_resp_send(req, (const char *)pic, picLen);
        }
        else if (demo || (fb->format == PIXFORMAT_JPEG))
        {
            fb_len = fb->len;
            res = httpd_resp_send(req, (const char *)fb->buf, fb->len);
        }
        else
        {
            jpg_chunking_t jchunk = {req, 0};
            res = frame2jpg_cb(fb, 80, jpg_encode_stream, &jchunk) ? ESP_OK : ESP_FAIL;
            httpd_resp_send_chunk(req, NULL, 0);
            fb_len = jchunk.len;
        }
    }

    if (pic)
    {
        heap_caps_free(pic);
    }
    else
    {
        fb->buf = camBuf;
        fb->len = camLen;
        esp_camera_fb_return(fb);
        sleepLocked(); // idle power-down until the next capture
    }
    int64_t fr_end = esp_timer_get_time();

    ESP_LOGI(TAG, "JPG: %dKB %dms", (int)(fb_len / 1024), (int)((fr_end - fr_start) / 1000));

    return res;
}

esp_err_t CCamera::CaptureToStream(httpd_req_t *req, bool FlashlightOn)
{
    esp_err_t res = ESP_OK;
    size_t fb_len = 0;
    int64_t fr_start;
    char *part_buf[64];

    // wenn die Kameraeinstellungen durch Erstellen eines neuen Referenzbildes verändert wurden, müssen sie neu gesetzt werden
    if (CFstatus.changedCameraSettings)
    {
        Camera.setSensorDatenFromCCstatus(); // CCstatus >>> Kamera
        Camera.SetQualityZoomSize(CCstatus.ImageQuality, CCstatus.ImageFrameSize, CCstatus.ImageZoomEnabled, CCstatus.ImageZoomOffsetX, CCstatus.ImageZoomOffsetY, CCstatus.ImageZoomSize, CCstatus.ImageVflip);
        Camera.LedIntensity = CCstatus.ImageLedIntensity;
        CFstatus.changedCameraSettings = false;
    }

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Live stream started");

    // Keeps the camera awake (no idle power-down) until the stream ends; woken below for the first frame
    streamCount++;

    if (FlashlightOn)
    {
        LEDOnOff(true);   // Status-LED on
        LightOnOff(true); // Flash-LED on
    }

    // httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");  //stream is blocking web interface, only serving to local

    httpd_resp_set_type(req, _STREAM_CONTENT_TYPE);
    httpd_resp_send_chunk(req, _STREAM_BOUNDARY, strlen(_STREAM_BOUNDARY));

    while (1)
    {
        fr_start = esp_timer_get_time();
        // Per frame, so /api/v1/diag?camera=deinit|init can run between frames
        CameraLockGuard lock;
        if (!lock.locked())
        {
            lockTimeout("CaptureToStream");
            res = ESP_FAIL;
            break;
        }
        if (cameraOff("CaptureToStream") || !wakeLocked("CaptureToStream"))
        {
            res = ESP_FAIL;
            break;
        }
        // After a wake (first frame): the settle wait first, so the stream does not start with frames taken while
        // exposure / gain / white balance still settle; no-op later
        camera_fb_t *fb = grabFrameLocked("CaptureToStream");

        if (!fb)
        {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "CaptureToStream: Camera framebuffer not available");
            break;
        }

        fb_len = fb->len;

        if (res == ESP_OK)
        {
            size_t hlen = snprintf((char *)part_buf, sizeof(part_buf), _STREAM_PART, fb_len);
            res = httpd_resp_send_chunk(req, (const char *)part_buf, hlen);
        }

        if (res == ESP_OK)
        {
            res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb_len);
        }

        if (res == ESP_OK)
        {
            res = httpd_resp_send_chunk(req, _STREAM_BOUNDARY, strlen(_STREAM_BOUNDARY));
        }

        esp_camera_fb_return(fb);
        lock.unlock(); // not held while waiting for the next frame
        // Always yield before the lock is taken again (also when a frame took longer than the refresh rate), so a
        // capture of the flow task waiting for the lock gets it between frames
        vTaskDelay(pdMS_TO_TICKS(10));

        int64_t fr_end = esp_timer_get_time();
        ESP_LOGD(TAG, "JPG: %dKB %dms", (int)(fb_len / 1024), (int)((fr_end - fr_start) / 1000));

        if (res != ESP_OK)
        {
            // Exit loop, e.g. also when closing the webpage
            break;
        }

        int64_t fr_delta_ms = (fr_end - fr_start) / 1000;

        if (CAM_LIVESTREAM_REFRESHRATE > fr_delta_ms)
        {
            const TickType_t xDelay = (CAM_LIVESTREAM_REFRESHRATE - fr_delta_ms) / portTICK_PERIOD_MS;
            ESP_LOGD(TAG, "Stream: sleep for: %ldms", (long)xDelay * 10);
            vTaskDelay(xDelay);
        }
    }

    LEDOnOff(false);   // Status-LED off
    LightOnOff(false); // Flash-LED off

    streamCount--;
    IdlePowerDown(); // unless another stream still runs

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Live stream stopped");

    return res;
}

void CCamera::SetFlashLightDiagOff(void)
{
    flashLightDiagOff = true;
}

bool CCamera::isFlashLightDiagOff(void)
{
    return flashLightDiagOff;
}

void CCamera::LightOnOff(bool status)
{
    if (flashLightDiagOff)
    {
        // /api/v1/diag?led=off: the flash LED stays off (its LEDC channel stopped, timer paused) until reboot;
        // ledc_update_duty() here would start the channel again
        return;
    }

    GpioHandler *gpioHandler = gpio_handler_get();

    if ((gpioHandler != NULL) && (gpioHandler->isEnabled()))
    {
        ESP_LOGD(TAG, "Use gpioHandler to trigger flashlight");
        gpioHandler->flashLightEnable(status);
    }
    else
    {
#ifdef USE_PWM_LEDFLASH
        if (status)
        {
            ESP_LOGD(TAG, "Internal Flash-LED turn on with PWM %d", Camera.LedIntensity);
            ESP_ERROR_CHECK(ledc_set_duty(LEDC_MODE, LEDC_CHANNEL, Camera.LedIntensity));
            // Update duty to apply the new value
            ESP_ERROR_CHECK(ledc_update_duty(LEDC_MODE, LEDC_CHANNEL));
        }
        else
        {
            ESP_LOGD(TAG, "Internal Flash-LED turn off PWM");
            ESP_ERROR_CHECK(ledc_set_duty(LEDC_MODE, LEDC_CHANNEL, 0));
            ESP_ERROR_CHECK(ledc_update_duty(LEDC_MODE, LEDC_CHANNEL));
        }
#else
        // Init the GPIO
        gpio_pad_select_gpio(FLASH_GPIO);

        // Set the GPIO as a push/pull output
        gpio_set_direction(FLASH_GPIO, GPIO_MODE_OUTPUT);

        if (status)
        {
            gpio_set_level(FLASH_GPIO, 1);
        }
        else
        {
            gpio_set_level(FLASH_GPIO, 0);
        }
#endif
    }
}

void CCamera::LEDOnOff(bool status)
{
    if (xHandle_task_StatusLED == NULL)
    {
        // Init the GPIO
        gpio_pad_select_gpio(BLINK_GPIO);

        /* Set the GPIO as a push/pull output */
        gpio_set_direction(BLINK_GPIO, GPIO_MODE_OUTPUT);

        if (!status)
        {
            gpio_set_level(BLINK_GPIO, 1);
        }
        else
        {
            gpio_set_level(BLINK_GPIO, 0);
        }
    }
}

void CCamera::SetImageWidthHeightFromResolution(framesize_t resol)
{
    if (resol == FRAMESIZE_QVGA)
    {
        CCstatus.ImageWidth = 320;
        CCstatus.ImageHeight = 240;
    }
    else if (resol == FRAMESIZE_VGA)
    {
        CCstatus.ImageWidth = 640;
        CCstatus.ImageHeight = 480;
    }
    else if (resol == FRAMESIZE_SVGA)
    {
        CCstatus.ImageWidth = 800;
        CCstatus.ImageHeight = 600;
    }
    else if (resol == FRAMESIZE_XGA)
    {
        CCstatus.ImageWidth = 1024;
        CCstatus.ImageHeight = 768;
    }
    else if (resol == FRAMESIZE_HD)
    {
        CCstatus.ImageWidth = 1280;
        CCstatus.ImageHeight = 720;
    }
    else if (resol == FRAMESIZE_SXGA)
    {
        CCstatus.ImageWidth = 1280;
        CCstatus.ImageHeight = 1024;
    }
    else if (resol == FRAMESIZE_UXGA)
    {
        CCstatus.ImageWidth = 1600;
        CCstatus.ImageHeight = 1200;
    }
    else if (resol == FRAMESIZE_QXGA)
    {
        CCstatus.ImageWidth = 2048;
        CCstatus.ImageHeight = 1536;
    }
    else if (resol == FRAMESIZE_WQXGA)
    {
        CCstatus.ImageWidth = 2560;
        CCstatus.ImageHeight = 1600;
    }
    else if (resol == FRAMESIZE_QSXGA)
    {
        CCstatus.ImageWidth = 2560;
        CCstatus.ImageHeight = 1920;
    }
    else
    {
        CCstatus.ImageWidth = 640;
        CCstatus.ImageHeight = 480;
    }
}

framesize_t CCamera::TextToFramesize(const char *_size)
{
    if (strcmp(_size, "QVGA") == 0)
    {
        return FRAMESIZE_QVGA; // 320x240
    }
    else if (strcmp(_size, "VGA") == 0)
    {
        return FRAMESIZE_VGA; // 640x480
    }
    else if (strcmp(_size, "SVGA") == 0)
    {
        return FRAMESIZE_SVGA; // 800x600
    }
    else if (strcmp(_size, "XGA") == 0)
    {
        return FRAMESIZE_XGA; // 1024x768
    }
    else if (strcmp(_size, "SXGA") == 0)
    {
        return FRAMESIZE_SXGA; // 1280x1024
    }
    else if (strcmp(_size, "UXGA") == 0)
    {
        return FRAMESIZE_UXGA; // 1600x1200
    }
    else if (strcmp(_size, "QXGA") == 0)
    {
        return FRAMESIZE_QXGA; // 2048x1536
    }
    else if (strcmp(_size, "WQXGA") == 0)
    {
        return FRAMESIZE_WQXGA; // 2560x1600
    }
    else if (strcmp(_size, "QSXGA") == 0)
    {
        return FRAMESIZE_QSXGA; // 2560x1920
    }
    else
    {
        return FRAMESIZE_VGA; // 640x480
    }

    // return CCstatus.ImageFrameSize;
}

std::vector<std::string> demoFiles;

// enable: Demo line in config.ini on. Every write of CCstatus.DemoMode happens here, under the camera lock: it is
// cleared first and set only when the demo files were read (at least one listed) and the buffer is there.
// enable = false only clears it (and the list). On a camera lock timeout, enable = false still turns demo mode off
// (demoWanted, checked by the captures with DemoMode; the list and buffer are left for a capture that is running),
// while enable = true keeps the old state. Runs again on a config reload: the list is read anew and the buffer
// kept. The list is cleared and refilled under the camera lock, so a capture (which reads it in loadNextDemoImage()
// with the lock held) never sees it half built.
#define DEMO_LIST_LINE_MAX 128 // longest name kept from files.txt is DEMO_LIST_LINE_MAX - 2 characters; longer lines are skipped

void CCamera::useDemoMode(bool enable)
{
    CameraLockGuard lock; // recursive: also fine where the caller already holds it
    if (!lock.locked())
    {
        if (enable)
        {
            // Keeps the old state (on with the old list, or off)
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Can not start Demo mode: camera busy (lock timeout)");
            return;
        }
        // Off all the same: the captures check demoWanted. demoFiles / demoImage are not touched without the lock (a
        // capture may be reading them). demoWanted is true only while demo mode is on (the list is filled and
        // DemoMode set under the lock, in one go), so it also says whether the list was non-empty.
        const bool wasOn = demoWanted.exchange(false);
        LogFile.WriteToFile(wasOn ? ESP_LOG_WARN : ESP_LOG_DEBUG, TAG,
                            std::string("Demo mode stop: camera busy (lock timeout); ") +
                                (wasOn ? "demo pictures are off from the next capture on, until demo mode is started again"
                                       : "it was not on"));
        return;
    }

    CCstatus.DemoMode = false;
    demoWanted.store(false);
    demoFiles.clear();

    if (!enable)
    {
        return;
    }

    // One more than the longest line kept with its newline, so a name of DEMO_LIST_LINE_MAX - 2 characters still
    // fits with CR LF
    char line[DEMO_LIST_LINE_MAX + 1];

    FILE *fd = fopen(DEMO_DIR "/files.txt", "r");

    if (!fd)
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Can not start Demo mode, the folder '" DEMO_DIR "/' does not contain the needed files!");
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "See Details on https://jomjol.github.io/AI-on-the-edge-device-docs/Demo-Mode!");
        return;
    }

    if (demoImage == NULL)
    {
        demoImage = (uint8_t *)malloc(DEMO_IMAGE_SIZE);
    }

    if (demoImage == NULL)
    {
        fclose(fd);
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to acquire required memory for demo image!");
        return;
    }

    const auto logTooLong = []() // the message built only when needed
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Demo mode: skipped a line in '" DEMO_DIR "/files.txt' longer than " +
                                                    std::to_string(DEMO_LIST_LINE_MAX - 2) + " characters");
    };
    bool skipping = false; // inside a line that was too long: drop the rest of it
    for (;;)
    {
        // Zeroed first: a newline found in the buffer is then one fgets() read now (it stops after it), also where
        // the line holds a NUL byte (strlen() would stop there)
        memset(line, 0, sizeof(line));
        const long posBefore = ftell(fd); // -1 if not known: the byte count then falls back to the zeroed buffer
        if (fgets(line, sizeof(line), fd) == NULL)
        {
            break;
        }
        const char *const newline = (const char *)memchr(line, '\n', sizeof(line));
        // Only needed for a last line without newline (see below)
        const long posAfter = ((newline == NULL) && (posBefore >= 0)) ? ftell(fd) : -1;
        const bool complete = (newline != NULL) || feof(fd); // also a last line without newline
        if (!complete && ferror(fd))
        {
            break; // a read error, not a long line: logged after the loop
        }
        if (skipping)
        {
            skipping = !complete; // the end of the long line: read normally from the next one
            continue;
        }
        if (!complete)
        {
            // No newline in a full buffer: the line is too long (not split into two names)
            logTooLong();
            skipping = true;
            continue;
        }
        // End of the name: the newline, or (last line without one) after the last byte read: counted with ftell()
        // (so NUL bytes at its end count too and the line is skipped below), else (ftell() failed) the last
        // non-NUL byte of the zeroed buffer. A CR right before it is dropped (CR LF files; the limit is on the name
        // without them)
        size_t end;
        if (newline != NULL)
        {
            end = (size_t)(newline - line);
        }
        else if ((posAfter >= posBefore) && (posBefore >= 0) && ((size_t)(posAfter - posBefore) < sizeof(line)))
        {
            end = (size_t)(posAfter - posBefore);
        }
        else
        {
            end = sizeof(line);
            while ((end > 0) && (line[end - 1] == '\0'))
            {
                end--;
            }
        }
        if ((end > 0) && (line[end - 1] == '\r'))
        {
            end--;
        }
        if (end > DEMO_LIST_LINE_MAX - 2)
        {
            logTooLong();
            continue;
        }
        line[strcspn(line, "\r\n")] = '\0';
        const size_t len = strlen(line);
        if (len != end)
        {
            // A NUL byte or a lone CR inside the name: skipped, not kept cut short
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Demo mode: skipped a line in '" DEMO_DIR "/files.txt' with a NUL "
                                                    "byte or a CR inside the name");
            continue;
        }
        if (len == 0)
        {
            continue; // empty line
        }
        demoFiles.push_back(line);
    }

    if (ferror(fd))
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Demo mode: read error in '" DEMO_DIR "/files.txt', demo list may be incomplete");
    }

    fclose(fd);

    if (demoFiles.empty())
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Can not start Demo mode, '" DEMO_DIR "/files.txt' lists no files!");
        return;
    }

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Using Demo mode (" + std::to_string(demoFiles.size()) + " files) instead of real camera image!");

    for (auto file : demoFiles)
    {
        LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, file);
    }

    demoWanted.store(true);
    CCstatus.DemoMode = true;
}

// Callers hold the camera lock (CaptureToBasisImage(), CaptureToHTTP()), as useDemoMode() does while it refills
// the list
bool CCamera::loadNextDemoImage(camera_fb_t *fb)
{
    char filename[sizeof(DEMO_DIR) + DEMO_LIST_LINE_MAX];
    int readBytes;
    long fileSize;

    // No list or no buffer (demo mode not started: useDemoMode() did not set DemoMode): no demo picture
    const size_t count = demoFiles.size();
    if ((count == 0) || (demoImage == NULL))
    {
        return false;
    }

    snprintf(filename, sizeof(filename), DEMO_DIR "/%s", demoFiles[getCountFlowRounds() % count].c_str());

    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Using " + std::string(filename) + " as demo image");

    /* Inject saved image */

    FILE *fp = fopen(filename, "rb");

    if (!fp)
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to read file: " + std::string(filename) + "!");
        return false;
    }

    fileSize = GetFileSize(filename);

    if (fileSize > DEMO_IMAGE_SIZE)
    {
        char buf[100];
        snprintf(buf, sizeof(buf), "Demo Image (%d bytes) is larger than provided buffer (%d bytes)!", (int)fileSize, DEMO_IMAGE_SIZE);
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string(buf));
        fclose(fp); // was left open (one file handle lost per round)
        return false;
    }

    readBytes = fread(demoImage, 1, DEMO_IMAGE_SIZE, fp);
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "read " + std::to_string(readBytes) + " bytes");
    fclose(fp);

    fb->buf = demoImage; // Update pointer
    fb->len = readBytes;
    // ToDo do we also need to set height, width, format and timestamp?

    return true;
}

long CCamera::GetFileSize(std::string filename)
{
    struct stat stat_buf;
    long rc = stat(filename.c_str(), &stat_buf);
    return rc == 0 ? stat_buf.st_size : -1;
}
