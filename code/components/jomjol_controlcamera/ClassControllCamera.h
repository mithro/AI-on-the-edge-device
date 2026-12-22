#pragma once

#ifndef CLASSCONTROLLCAMERA_H
#define CLASSCONTROLLCAMERA_H

#include <string>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "esp_camera.h"
#include <string>
#include <esp_http_server.h>
#include "CImageBasis.h"
#include "../../include/defines.h"

typedef struct
{
    uint16_t CamSensor_id;

    framesize_t ImageFrameSize = FRAMESIZE_VGA; // 0 - 10
    gainceiling_t ImageGainceiling;             // Image gain (GAINCEILING_x2, x4, x8, x16, x32, x64 or x128)

    int ImageQuality;    // 0 - 63
    int ImageBrightness; // (-2 to 2) - set brightness
    int ImageContrast;   //-2 - 2
    int ImageSaturation; //-2 - 2
    int ImageSharpness;  //-2 - 2
    bool ImageAutoSharpness;
    int ImageSpecialEffect; // 0 - 6
    int ImageWbMode;        // 0 to 4 - if awb_gain enabled (0 - Auto, 1 - Sunny, 2 - Cloudy, 3 - Office, 4 - Home)
    int ImageAwb;           // white balance enable (0 or 1)
    int ImageAwbGain;       // Auto White Balance enable (0 or 1)
    int ImageAec;           // auto exposure off (1 or 0)
    int ImageAec2;          // automatic exposure sensor  (0 or 1)
    int ImageAeLevel;       // auto exposure levels (-2 to 2)
    int ImageAecValue;      // set exposure manually  (0-1200)
    int ImageAgc;           // auto gain off (1 or 0)
    int ImageAgcGain;       // set gain manually (0 - 30)
    int ImageBpc;           // black pixel correction
    int ImageWpc;           // white pixel correction
    int ImageRawGma;        // (1 or 0)
    int ImageLenc;          // lens correction (1 or 0)
    int ImageHmirror;       // (0 or 1) flip horizontally
    int ImageVflip;         // Invert image (0 or 1)
    int ImageDcw;           // downsize enable (1 or 0)

    int ImageDenoiseLevel; // The OV2640 does not support it, OV3660 and OV5640 (0 to 8)

    int ImageWidth;
    int ImageHeight;

    int ImageLedIntensity;

    bool ImageZoomEnabled;
    int ImageZoomOffsetX;
    int ImageZoomOffsetY;
    int ImageZoomSize;

    int WaitBeforePicture;
    bool isImageSize;

    bool CameraInitSuccessful;
    bool changedCameraSettings;
    bool DemoMode; // demo mode is active only when CCamera::isDemoActive() is true (this and demoWanted)
    bool SaveAllFiles;
} camera_controll_config_temp_t;

extern camera_controll_config_temp_t CCstatus;

// Idle power-down (config.ini [TakeImage] CameraPowerDownIdle = off|light|full, /api/v1/diag?camera_idle=): the running
// camera (XCLK and the sensor's PCLK / data bus) costs WiFi 25-75 % packet loss on the bench
// (docs-fork/wifi-in-flash.md "Camera idle power-down"), so between captures:
// - full (default): the driver is deinitialised (I2S DMA, frame buffers, task, SCCB freed; XCLK stopped, timer
//   paused, PWDN high); the wake is esp_camera_init() (the boot path). Bench: about 340 ms per wake, 0 of 1,600 pings
//   lost.
// - light (not recommended: on the OV2640 tested the sensor loses its registers in PWDN, so every light wake falls
//   back to a full re-init and is slower, about 470 ms): the driver, its DMA / frame buffers, task and SCCB stay
//   allocated. Capture stopped (I2S / DMA stopped, VSYNC interrupt off: cam_stop()), sensor in hardware power-down
//   (PWDN high), XCLK LEDC channel stopped with GPIO0 held low and the XCLK LEDC timer paused. Wake: timer resumed,
//   XCLK channel started again, PWDN low, the sensor checked over SCCB (ID; OV2640: JPEG mode register still set,
//   i.e. the registers survived the power-down), the sensor settings applied again through the setters, capture
//   started (cam_start()). A failed check falls back to a full re-init.
// - off: the camera runs between captures (as stock v16.1.0).
// After a wake the first frame is taken only after the settle time (auto exposure / gain / white balance):
// cameraWakeSettleMs() (camera_wake_check.h). Defaults, the fallback clock and the pure rules: camera_wake_check.h.
#include "camera_wake_check.h"

// config.ini / diag value to a mode: cameraIdleModeFromString() (off|light|full; older config.ini true / on = full,
// false = off). -1 if unknown.
int cameraIdleModeParse(const std::string &value);

// Bench state of the idle power-down and the camera clock (/api/v1/diag)
typedef struct
{
    int idleConfigured;    // config.ini CameraPowerDownIdle (CAMERA_IDLE_*, default CAMERA_IDLE_DEFAULT)
    int idleOverride;      // /api/v1/diag?camera_idle=: -1 none, else CAMERA_IDLE_* (until reboot)
    int idleMode;          // the mode in force (CAMERA_IDLE_*)
    bool driverUp;         // esp_camera_init() done, no esp_camera_deinit() since (also while asleep in light mode)
    int asleep;            // CAMERA_IDLE_OFF: awake; else the mode it was powered down in (not camera=deinit)
    int streams;           // /stream requests running (keep the camera awake)
    int xclkMhz;           // XCLK in force, used at the next esp_camera_init() / wake
    int xclkMhzConfig;     // config.ini CamXclkFreq (default CAMERA_XCLK_MHZ_DEFAULT)
    int xclkMhzOverride;   // /api/v1/diag?xclk_mhz=, -1 none
    int xclkMhzRunning;    // XCLK of the running driver, 0 if stopped or asleep
    int settleMs;          // wait from the end of a wake to the first frame
    int settleOverrideMs;  // /api/v1/diag?wake_settle_ms=, -1: automatic (cameraWakeSettleMs())
    uint32_t wakes;
    uint32_t lightWakes;          // wakes done the light way (else esp_camera_init())
    uint32_t lightWakeFallbacks;  // light wakes that fell back to esp_camera_init() (check failed)
    uint32_t lightWakeRegsLost;   // of these: the sensor answered but had lost its registers (OV2640 JPEG mode)
    uint32_t wakeFailures; // wakes that failed (also after the retry with a power reset)
    uint32_t sleeps;
    int lastWakeMs;        // wake incl. sensor settings
    int maxWakeMs;
    bool previewPending;   // the setup page preview settings (CFstatus) are what a wake applies
    bool fallback;         // reboot-loop guard: camera always on at CAMERA_XCLK_MHZ_FALLBACK for this boot
    bool probation;        // reboot-loop guard: configured idle mode back, wake-failure reboot count kept for now
    bool guardRebootAtBoot; // this boot followed a reboot caused by a failed camera wake (guard-reboot flag)
    bool crashResetAtBoot;  // this boot followed an unplanned panic / watchdog / brownout reset (matters only with
                            // the count at 2 or more: fallback instead of probation)
    bool wakeCrashAtBoot;   // that crash came during a camera wake (wake-in-progress marker): count raised by one
    int resetReasonAtBoot;  // esp_reset_reason() of this boot
    uint32_t guardRebootsAtBoot; // wake-failure reboots in a row counted at boot (RTC memory)
    int flowWakeFailsInRow;      // flow captures in a row whose wake failed (this boot)
} camera_idle_status_t;

// One frame of /api/v1/diag?burst=N
typedef struct
{
    uint32_t ms;     // esp_camera_fb_get() time
    uint32_t bytes;  // JPEG size, 0 if no frame
} camera_burst_frame_t;

#define CAMERA_BURST_MAX 30

// CAPTURE_FLASH_DELAY_MAX_MS (longest flash LED wait before a grab) and WAIT_BEFORE_PICTURE_MAX_S: camera_wake_check.h

class CCamera
{
protected:
    void ledc_init(void);
    bool loadNextDemoImage(camera_fb_t *fb);
    long GetFileSize(std::string filename);
    void SetCamWindow(sensor_t *s, int frameSizeX, int frameSizeY, int xOffset, int yOffset, int xTotal, int yTotal, int xOutput, int yOutput, int imageVflip);
    void SetImageWidthHeightFromResolution(framesize_t resol);
    void SanitizeZoomParams(int imageSize, int frameSizeX, int frameSizeY, int &imageWidth, int &imageHeight, int &zoomOffsetX, int &zoomOffsetY);

public:
    int LedIntensity = 4096;

    CCamera(void);
    esp_err_t InitCam(void);
    // Bench diagnostics (GET /api/v1/diag?camera=deinit): esp_camera_deinit() (stops the I2S DMA, frees the frame
    // buffers, stops the XCLK LEDC channel) and also pauses the XCLK LEDC timer. Marks the camera not initialised
    // and switched off on purpose: until InitCam() succeeds again every capture (CaptureTo*(), testCamera()) returns
    // ESP_FAIL with one log line, without a reboot (no idle wake either). Waits for a running capture (camera lock,
    // CAMERA_LOCK_WAIT_MS); from the idle power-down state the driver is already stopped (ESP_OK).
    // ESP_ERR_TIMEOUT if it does not end, nothing changed then. *timer_pause_err: result of ledc_timer_pause()
    // (ESP_ERR_TIMEOUT if not run). InitCam() starts both again.
    esp_err_t DeinitCam(esp_err_t *timer_pause_err);
    // true: DeinitCam() switched the camera off and no InitCam() has succeeded since
    bool isDeinitialisedOnPurpose(void);

    // Camera lock (a recursive mutex). Held around every esp_camera_fb_get() / esp_camera_fb_return() pair, every
    // esp_camera_sensor_get() use and esp_camera_init() / esp_camera_deinit(), so that /api/v1/diag?camera=deinit|init
    // (httpd task) cannot free the driver's queues, frame buffers or sensor while the flow task uses them.
    // Lock(): false if not taken within wait ticks.
    bool Lock(TickType_t wait);
    void Unlock(void);
    // The esp_camera_init() settings this class uses (XCLK frequency, LEDC timer / channel, pins, frame buffers)
    const camera_config_t *GetCameraConfig(void);

    // Idle power-down (see CAMERA_IDLE_*). SetIdlePowerDownConfig(): config.ini value, takes effect at the next
    // IdlePowerDown(). SetIdlePowerDownOverride(-1 | CAMERA_IDLE_*): /api/v1/diag (until reboot); a sleeping camera is
    // woken first, then powered down at once in the new mode (unless off or a stream runs). IdlePowerDown(): powers
    // the camera down in the mode in force unless it is off, a stream runs or the camera is switched off via
    // /api/v1/diag?camera=deinit (captures call it themselves).
    void SetIdlePowerDownConfig(int mode);
    esp_err_t SetIdlePowerDownOverride(int mode);
    void IdlePowerDown(void);
    // Reboot-loop guard, first thing in app_main (before any init step that could crash or reboot; no logging), right
    // after CheckIsPlannedReboot() (it reads getIsPlannedReboot()): reads and clears the guard-reboot flag (RTC memory,
    // set just before a reboot caused by a failed camera wake) and the wake-in-progress marker (set while a camera wake
    // runs), so neither can reach a later boot. An unplanned crash reset (panic, watchdog, brownout) with the marker
    // set was a failed wake: the count is raised by one (logged later by CheckWakeRebootGuard()). Any other unplanned
    // crash reset is only noted (with the count at 2 or more: fallback instead of probation). A power-on reset clears
    // the count, the flag and the marker. The decision is cameraWakeGuardBoot() (camera_wake_check.h; count saturated
    // at CAMERA_WAKE_GUARD_COUNT_MAX); the count at boot is kept for /api/v1/diag here, so it shows also on boots that
    // never reach CheckWakeRebootGuard() (PSRAM failure). Once per boot (later calls do nothing).
    void ReadWakeGuardBootState(void);
    // Reboot-loop guard: clears the wake-in-progress marker (RTC memory write only; no camera lock, no logging, safe
    // while another task holding the camera lock is suspended for good). For a restart that is certain to follow
    // with a task stopped mid-wake (/ota_direct with the flow task suspended): that unfinished wake is then not
    // counted as a crash in a wake if a watchdog ends the restart. Not for any other use: a crash in a wake that
    // another task runs meanwhile is not counted either.
    void AbandonWakeMarker(void);
    // Reboot-loop guard, called once at boot before the first InitCam(): if the last two reboots in a row were caused
    // by failed camera wakes (count kept in RTC memory over esp_restart(), with a check value) and this boot is one of
    // them (guard-reboot flag, or a crash during a wake, which raised the count) or follows another unplanned crash
    // reset (panic, watchdog, brownout: backstop for a wake crash not seen, so an unrelated crash with that count gives
    // fallback too), it runs the camera always on at CAMERA_XCLK_MHZ_FALLBACK (10 MHz; idle power-down off, unless
    // /api/v1/diag says otherwise) and logs one warning. With that count but an ordinary reboot (config save, OTA,
    // /reboot: planned) it resumes probation: configured idle mode, count kept (one warning). A boot after a crash
    // during a wake logs one more warning, in any mode.
    void CheckWakeRebootGuard(void);
    // End of a flow round (task_autodoFlow), if the round's capture succeeded: in fallback, after 288 such rounds or
    // 24 h the configured idle mode and XCLK come back at runtime (probation: count kept, so a wake-failure reboot
    // returns to fallback), after the same period in probation the count is reset; otherwise the count is reset at
    // once. Camera lock busy (a stream): the round is not counted (debug log line). The period (rounds and the 24 h)
    // only advances in rounds with an image: the elapsed time is checked here only, so without images (rounds
    // skipped) fallback / probation does not end, however long it has been.
    void FlowRoundDone(void);
    // Setup page preview (MainFlowControl test_take): true after the preview settings (CFstatus) were applied, so a
    // wake applies them again instead of the saved settings (CCstatus); cleared by setSensorDatenFromCCstatus().
    void SetPreviewPending(bool pending);
    // Camera clock in MHz (8, 10 or 20; else ESP_ERR_INVALID_ARG): config.ini CamXclkFreq (diagOverride false) or
    // /api/v1/diag?xclk_mhz= (true: wins over config.ini and the reboot-loop guard until reboot). If the clock in
    // force changes and the camera runs, it is re-initialised now at that clock (settings applied again,
    // *appliedNow true); powered down (light or full): used at the next wake (a light sleep then wakes the full way).
    esp_err_t SetXclkMHz(int mhz, bool diagOverride, bool *appliedNow = NULL);
    // /api/v1/diag?wake_settle_ms=: -1 automatic (cameraWakeSettleMs(): scaled by XCLK), else 0..10000 ms
    void SetWakeSettleOverride(int ms);
    void GetIdleStatus(camera_idle_status_t *st);
    // The sensor with the camera lock held by the caller: wakes a powered-down camera first. NULL if the camera is
    // switched off via /api/v1/diag?camera=deinit, not initialised or the wake failed.
    sensor_t *SensorAwake(const char *who);
    // /api/v1/diag?burst=N: N (1..CAMERA_BURST_MAX) frames back to back under the camera lock, flash LED off, no
    // settle wait (a light wake may hand out one frame queued before the power-down first); wakes the camera first (*wake_ms, 0 if it was awake) and powers it down after (idle setting).
    esp_err_t DiagBurst(int n, camera_burst_frame_t *frames, int *wake_ms, int *total_ms);

    void LightOnOff(bool status);
    // Bench diagnostics (GET /api/v1/diag?led=off): from now until reboot LightOnOff() does nothing, so the flow,
    // captures and the light handlers do not switch the flash LED on again. Call before stopping the LED.
    void SetFlashLightDiagOff(void);
    bool isFlashLightDiagOff(void);
    void LEDOnOff(bool status);

    esp_err_t setSensorDatenFromCCstatus(void);
    esp_err_t getSensorDatenToCCstatus(void);

    int SetCamGainceiling(sensor_t *s, gainceiling_t gainceilingLevel);
    void SetCamSharpness(bool autoSharpnessEnabled, int sharpnessLevel);
    void SetCamSpecialEffect(sensor_t *s, int specialEffect);
    void SetCamContrastBrightness(sensor_t *s, int _contrast, int _brightness);

    // One picture as image/jpeg. The JPEG is copied out of the frame buffer into PSRAM, the frame buffer returned,
    // the camera powered down (idle setting) and the camera lock released before the bytes go out over HTTP, so the
    // camera is off during the transfer (at 20 MHz a running camera truncated it). No PSRAM for the copy: sent from
    // the frame buffer with the camera awake and the lock held (as before; one warning). delay > 0: the flash LED is
    // switched on under the camera lock after the wake, delay ms before the grab (counts towards the settle wait), and
    // off right after the grab, before anything is sent (also when the grab fails); 1 ms: flash on, no wait of its own.
    // delay is clamped to CAPTURE_FLASH_DELAY_MAX_MS (ClampCaptureDelay()).
    esp_err_t CaptureToHTTP(httpd_req_t *req, int delay = 0);
    // Live stream: keeps the camera awake (no idle power-down) until it ends, frames sent from the frame buffer
    esp_err_t CaptureToStream(httpd_req_t *req, bool FlashlightOn);

    void SetQualityZoomSize(int qual, framesize_t resol, bool zoomEnabled, int zoomOffsetX, int zoomOffsetY, int imageSize, int imageVflip);
    void SetZoomSize(bool zoomEnabled, int zoomOffsetX, int zoomOffsetY, int imageSize, int imageVflip);

    int SetLEDIntensity(int _intrel);
    bool testCamera(void);
    bool getCameraInitSuccessful(void);
    bool isDemoActive(void) const; // CCstatus.DemoMode && demoWanted; call with the camera lock held (else only a snapshot)
    void useDemoMode(bool enable); // the only writer of CCstatus.DemoMode (under the camera lock); false takes effect also on a lock timeout

    framesize_t TextToFramesize(const char *text);

    // delay: flash LED wait before the grab in ms, clamped to CAPTURE_FLASH_DELAY_MAX_MS (as in CaptureToHTTP())
    esp_err_t CaptureToFile(std::string nm, int delay = 0);
    // Flow capture into _Image (rawImage). delay as CaptureToFile(). Anything but ESP_OK: no picture in _Image
    esp_err_t CaptureToBasisImage(CImageBasis *_Image, int delay = 0);
    // The flow round's capture gave no picture without calling CaptureToBasisImage() (e.g. no raw image buffer):
    // the round does not count as one with an image (FlowRoundDone())
    void FlowCaptureFailed(void);
    // delay (ms) limited to CAPTURE_FLASH_DELAY_MAX_MS. A quiet safety net (the settings are capped where they are
    // read, the handlers cap their query values): one warning only when the capped input value changes
    static int ClampCaptureDelay(int delay, const char *who);
};

extern CCamera Camera;

// How long camera users wait for the camera lock (longest holder: a capture with an idle wake (full: about 0.35 s,
// twice plus a PWDN reset if the first try fails; light: about 0.5 s with its fallback), the flash wait / wake settle
// time, two 4 s esp_camera_fb_get() timeouts and, only without PSRAM for the copy, the HTTP send of the frame). A light
// wake whose frame does not come adds a full re-init and two more timeouts: that rare failure path can outlast this
// wait, other users then skip with a log line)
#define CAMERA_LOCK_WAIT_MS 20000

// Takes Camera.Lock() for its scope; check locked()
class CameraLockGuard
{
public:
    explicit CameraLockGuard(TickType_t wait = pdMS_TO_TICKS(CAMERA_LOCK_WAIT_MS)) : locked_(Camera.Lock(wait)) {}
    ~CameraLockGuard()
    {
        if (locked_)
        {
            Camera.Unlock();
        }
    }
    CameraLockGuard(const CameraLockGuard &) = delete;
    CameraLockGuard &operator=(const CameraLockGuard &) = delete;
    bool locked(void) const { return locked_; }
    // Gives the lock back before the end of the scope
    void unlock(void)
    {
        if (locked_)
        {
            Camera.Unlock();
            locked_ = false;
        }
    }

private:
    bool locked_;
};

// Reboot-loop guard: wake-in-progress marker (RTC memory) set for the life of this object, so a crash reset meanwhile
// (panic, watchdog, brownout; not a planned reboot) raises the wake-failure reboot count at the next boot
// (ReadWakeGuardBootState()). For camera wakes and runtime re-inits (wakeLocked(), SetXclkMHz(): driver init and
// sensor settings, /api/v1/diag camera=init) and the first frame grab after a wake or (re)init; not the boot-time
// InitCam() itself. Nests: only the outermost scope clears the marker. active false: does nothing. The camera lock must
// be held by the calling task (one task at a time; asserted in debug builds, i.e. without NDEBUG).
class WakeInProgress
{
public:
    explicit WakeInProgress(bool active = true);
    ~WakeInProgress();
    WakeInProgress(const WakeInProgress &) = delete;
    WakeInProgress &operator=(const WakeInProgress &) = delete;

private:
    const bool active_;
};
#endif