#ifndef CAMERA_WAKE_CHECK_H
#define CAMERA_WAKE_CHECK_H

// Pure decisions of the camera idle power-down (no ESP-IDF; host tests in test/host):
// - the idle mode and camera clock settings: config.ini values, defaults, what is in force (diag override, fallback)
// - the settle time after a wake (scaled by the camera clock)
// - the light wake check: does the sensor still answer with its ID and keep its registers?
// - the reboot-loop guard: when does a boot in fallback (camera always on) turn the idle mode back on?

#include <stdint.h>

// Idle power-down modes (config.ini [TakeImage] CameraPowerDownIdle, /api/v1/diag?camera_idle=; see
// ClassControllCamera.h). Default full: on the bench (OV2640, ESP32-CAM, 22 Dec 2026) every light wake found the
// sensor registers lost after PWDN (70 of 70 fell back to a full re-init) and was slower than a full wake.
#define CAMERA_IDLE_OFF 0
#define CAMERA_IDLE_LIGHT 1
#define CAMERA_IDLE_FULL 2
#define CAMERA_IDLE_DEFAULT CAMERA_IDLE_FULL

// Camera clock (XCLK, MHz). Default 10: on the bench a camera running always on lost 66.5 % of the pings at 20 MHz
// and none at 10 or 8 MHz, and /capture at 20 MHz sent truncated pictures. The reboot-loop guard's fallback (camera
// always on) runs at CAMERA_XCLK_MHZ_FALLBACK for the same reason.
#define CAMERA_XCLK_MHZ_DEFAULT 10   // config.ini [TakeImage] CamXclkFreq (8, 10, 20)
#define CAMERA_XCLK_MHZ_FALLBACK 10  // reboot-loop guard fallback: camera always on at this clock

// Wait from the end of a wake to the first frame (auto exposure / gain / white balance settle): CAMERA_WAKE_SETTLE_MS
// at CAMERA_WAKE_SETTLE_REF_MHZ, scaled by the frame rate, i.e. by REF / XCLK MHz (10 MHz: 2000 ms, 8 MHz: 2500 ms)
#define CAMERA_WAKE_SETTLE_MS 1000
#define CAMERA_WAKE_SETTLE_REF_MHZ 20
#define CAMERA_WAKE_SETTLE_MAX_OVERRIDE_MS 10000

// config.ini / diag text to a mode, case-insensitive, spaces around ignored: off, light, full; older config.ini
// values: true / on = full (the recommended power-down), false = off. -1 if unknown (also NULL).
int cameraIdleModeFromString(const char *value);
// "off", "light", "full" (anything else: "full", the default)
const char *cameraIdleModeName(int mode);
// XCLK values the camera accepts (MHz): 8, 10, 20 (the 1-bit LEDC timer divides 80 MHz APB by 5, 4, 2). 16 MHz is
// not offered: 80 / (2 x 16) = 2.5 needs a fractional LEDC divider (clock jitter).
bool cameraXclkMhzValid(long mhz);
// The idle mode in force: the diag override (>= 0), else off in the guard's fallback, else the configured mode
int cameraIdleModeInForce(int overrideMode, bool fallback, int configured);
// The XCLK in force (MHz): the diag override (> 0), else CAMERA_XCLK_MHZ_FALLBACK in the guard's fallback, else the
// configured clock
int cameraXclkMhzInForce(int overrideMhz, bool fallback, int configured);
// Settle wait (ms) at xclkMhz (<= 0: CAMERA_WAKE_SETTLE_REF_MHZ); overrideMs >= 0 (diag, clamped to
// CAMERA_WAKE_SETTLE_MAX_OVERRIDE_MS) wins
int cameraWakeSettleMs(int xclkMhz, int overrideMs);

// Longest flash LED wait before a grab (ms): CaptureToHTTP() (/capture_with_flashlight `delay`), CaptureToFile()
// (/save `delay`) and CaptureToBasisImage() (flow: WaitBeforeTakingPicture x 1000) wait it with the camera lock held,
// so a larger value would hold up the flow round and every other camera user (stream, settings, /capture) for that
// long. WaitBeforeTakingPicture (seconds) is capped once where it is read (config.ini, setup page: one ERROR);
// CCamera::ClampCaptureDelay() caps every capture's delay again as a quiet safety net.
#define CAPTURE_FLASH_DELAY_MAX_MS 10000
#define WAIT_BEFORE_PICTURE_MAX_S (CAPTURE_FLASH_DELAY_MAX_MS / 1000)

// Capture delay (ms) capped at CAPTURE_FLASH_DELAY_MAX_MS; smaller values (also <= 0: no flash wait) unchanged
int captureFlashDelayClampMs(int delayMs);
// WaitBeforeTakingPicture (s) as stored: limited to 0 .. WAIT_BEFORE_PICTURE_MAX_S (a negative value waits no more
// than 0, i.e. no flash wait, as before)
int waitBeforePictureClampS(long seconds);
// WaitBeforeTakingPicture (s) to the flow's flash wait in ms, without int overflow for any value: clamped first
// (waitBeforePictureClampS()), then x 1000
int waitBeforePictureMs(long seconds);
// WaitBeforeTakingPicture text (config.ini, setup page) to the stored seconds: read as strtol() does (whole seconds:
// "2.5" gives 2; no number, "" or "-" gives 0; out-of-range text saturates), 0 gives zeroValue (config.ini: 2, as
// before), any other value limited by waitBeforePictureClampS(). *clamped (if not NULL) is set when the value was
// limited, so the caller can log it. NULL text is read as "".
int waitBeforePictureParseS(const char *text, int zeroValue, bool *clamped);

// OV2640 register map used by the light wake check (esp32-camera sensors/ov2640.c ov2640_detect(),
// sensors/private_include/ov2640_regs.h). Register 0xFF (BANK_SEL) selects the bank every other address refers to:
//   0xFF BANK_SEL         0x00 = DSP bank (BANK_DSP), 0x01 = sensor bank (BANK_SENSOR)
//   sensor bank 0x0A PID  0x26 (OV2640_PID); ov2640_detect() reads it with BANK_SEL = 1, as sensor_t id.PID
//   sensor bank 0x0B VER  read by ov2640_detect() at init into sensor_t id.VER
//   DSP bank 0xDA IMAGE_MODE, bit 0x10 (IMAGE_MODE_JPEG_EN): set by esp_camera_init() for PIXFORMAT_JPEG, 0 after a
//                         register reset (so 0 there after a wake: the registers were lost)
#define OV2640_WAKE_REG_BANK_SEL 0xFF
#define OV2640_WAKE_BANK_DSP 0x00
#define OV2640_WAKE_BANK_SENSOR 0x01
#define OV2640_WAKE_REG_PID 0x0A     // sensor bank
#define OV2640_WAKE_REG_VER 0x0B     // sensor bank
#define OV2640_WAKE_REG_IMAGE_MODE 0xDA // DSP bank
#define OV2640_WAKE_IMAGE_MODE_JPEG_EN 0x10

// OV3660 / OV5640 (16-bit register addresses, no banks): chip ID high / low byte, as their *_detect() read them
#define OV16_WAKE_REG_CHIP_ID_HIGH 0x300A
#define OV16_WAKE_REG_CHIP_ID_LOW 0x300B

typedef enum
{
    CAMERA_WAKE_CHECK_OK = 0,
    CAMERA_WAKE_CHECK_ID_MISMATCH, // no answer or another ID: the sensor did not come back as it was
    CAMERA_WAKE_CHECK_REGS_LOST,   // ID fine but the registers set at init are gone (register reset)
} camera_wake_check_t;

// OV2640 after a light wake. pid / ver / imageMode: values read (negative: read failed). expectedPid / expectedVer:
// sensor_t id.PID / id.VER from the probe at init. jpeg: the driver runs in PIXFORMAT_JPEG (only then is the
// IMAGE_MODE JPEG bit known to be set).
camera_wake_check_t ov2640LightWakeVerdict(int pid, int ver, int imageMode, uint16_t expectedPid, uint8_t expectedVer,
                                           bool jpeg);

// OV3660 / OV5640 after a light wake: chip ID bytes read (negative: read failed) against sensor_t id.PID
camera_wake_check_t ov16LightWakeVerdict(int idHigh, int idLow, uint16_t expectedPid);

// Reboot-loop guard: a boot in fallback (camera always on, see ClassControllCamera.cpp) turns the configured idle
// power-down back on after CAMERA_WAKE_GUARD_RECOVER_ROUNDS flow rounds with a camera image or
// CAMERA_WAKE_GUARD_RECOVER_US, whichever comes first. The same period with the idle mode back on (and no wake
// failure) then clears the wake-failure reboot count.
#define CAMERA_WAKE_GUARD_RECOVER_ROUNDS 288u
#define CAMERA_WAKE_GUARD_RECOVER_US (24LL * 60 * 60 * 1000000)

// goodRounds: flow rounds with a camera image since the period started; elapsedUs: time since it started
bool cameraWakeGuardPeriodDone(uint32_t goodRounds, int64_t elapsedUs);

// Wake-failure reboots in a row (RTC memory) from which the next guard reboot starts in fallback
#define CAMERA_WAKE_GUARD_REBOOTS 2u
// The count stops rising here (cameraWakeGuardCountRaise()), so a board that keeps failing wakes stays at the limit
// instead of wrapping back to 0 (normal mode). The firmware never stores a count above it: a stored record with one
// is not valid (cameraWakeGuardStoredCount() reads it as 0, like random RTC memory)
#define CAMERA_WAKE_GUARD_COUNT_MAX 100u

// Stored count record (RTC memory, ClassControllCamera.cpp wakeGuardRead() / wakeGuardWrite()): magic, count and a
// check value derived from the count. Valid only with this magic, the matching check value and a count of at most
// CAMERA_WAKE_GUARD_COUNT_MAX (RTC memory holds random data after a power-on).
#define CAMERA_WAKE_GUARD_MAGIC 0x43574B47u // "CWKG"
// Check value stored with the count
uint32_t cameraWakeGuardCheckValue(uint32_t reboots);
// The count of a stored record (magic / reboots / check as read from RTC memory), 0 if the record is not valid
uint32_t cameraWakeGuardStoredCount(uint32_t magic, uint32_t reboots, uint32_t check);

// count + 1, saturated at CAMERA_WAKE_GUARD_COUNT_MAX (both places that raise the count: the guard reboot, and a
// crash during a wake counted at the next boot)
uint32_t cameraWakeGuardCountRaise(uint32_t count);

// Guard-reboot flag (RTC memory, ClassControllCamera.cpp): set by the flow capture immediately before the reboot
// that a failed camera wake causes, read and cleared once at every boot. Valid only as the exact magic / check pair
// (RTC memory holds random data after a power-on, zeros after the clear).
#define CAMERA_WAKE_GUARD_REBOOT_MAGIC 0x43574252u // "CWBR"
#define CAMERA_WAKE_GUARD_REBOOT_CHECK (~CAMERA_WAKE_GUARD_REBOOT_MAGIC ^ 0x1F0D5EEDu)
bool cameraWakeGuardRebootFlagValid(uint32_t magic, uint32_t check);

typedef enum
{
    CAMERA_WAKE_GUARD_BOOT_NORMAL = 0, // configured idle mode; a flow round with an image clears the count
    CAMERA_WAKE_GUARD_BOOT_FALLBACK,   // camera always on at CAMERA_XCLK_MHZ_FALLBACK, then probation
    CAMERA_WAKE_GUARD_BOOT_PROBATION,  // configured idle mode, count kept until a recovery period without failures
} camera_wake_guard_boot_t;

// Reset reasons (esp_reset_reason_t values of ESP-IDF 5.3 esp_system.h, mirrored here so the host tests need no
// ESP-IDF; ClassControllCamera.cpp static_asserts that they match): power-on, and those that count as a crash
#define CAMERA_WAKE_RST_POWERON 1   // ESP_RST_POWERON: RTC memory holds random data (count, flag, marker ignored)
#define CAMERA_WAKE_RST_PANIC 4     // ESP_RST_PANIC: exception / panic
#define CAMERA_WAKE_RST_INT_WDT 5   // ESP_RST_INT_WDT: interrupt watchdog
#define CAMERA_WAKE_RST_TASK_WDT 6  // ESP_RST_TASK_WDT: task watchdog
#define CAMERA_WAKE_RST_WDT 7       // ESP_RST_WDT: other watchdogs (RTC WDT, ...)
#define CAMERA_WAKE_RST_BROWNOUT 9  // ESP_RST_BROWNOUT: brownout (e.g. the camera's inrush at power-up)

// resetReason (esp_reset_reason()) is a panic, a watchdog or a brownout
bool cameraWakeGuardResetIsCrash(int resetReason);

// This boot counts as a guard reboot for cameraWakeGuardBootMode(): the guard-reboot flag was set (the reboot a failed
// wake caused), or the reset was a crash (cameraWakeGuardResetIsCrash()) that was not a planned reboot
// (plannedReboot: the planned-reboot marker of MarkPlannedReboot(), set by config save, /reboot, OTA and every
// doReboot(); a crash or watchdog while such a reboot shuts down keeps it set). A wake that fails by crashing the
// board (brownout when the camera powers up, a panic or watchdog in the driver) sets no flag, so without this a board
// in probation would loop: crash, probation (idle power-down on), wake, crash. This does not raise the count (a crash
// seen in a wake does: cameraWakeGuardCrashInWake()); it is the backstop for a wake crash the marker missed. The
// price: an unrelated crash while the count is CAMERA_WAKE_GUARD_REBOOTS or more also gives a fallback boot (camera
// always on for one period) instead of probation.
bool cameraWakeGuardCountsAsGuardReboot(bool guardFlag, bool plannedReboot, int resetReason);

// Wake-in-progress marker (RTC memory, ClassControllCamera.cpp): set while a camera wake runs (wakeLocked(): light
// wake, both full-wake tries, the sensor settings, cam_start(); a runtime re-init: SetXclkMHz() (driver init and
// sensor settings), /api/v1/diag camera=init; and the first frame grab after a wake or (re)init (any capture path),
// not its settle wait), cleared when it returns. CCamera::AbandonWakeMarker() clears it early (/ota_direct with the
// flow task suspended). Read and cleared once at every boot. Valid only as the exact magic / check pair.
#define CAMERA_WAKE_IN_PROGRESS_MAGIC 0x43574950u // "CWIP"
#define CAMERA_WAKE_IN_PROGRESS_CHECK (~CAMERA_WAKE_IN_PROGRESS_MAGIC ^ 0x7A3C91E5u)
bool cameraWakeInProgressMarkerValid(uint32_t magic, uint32_t check);

// This boot follows a crash during a camera wake: the wake-in-progress marker was set (marker: valid), the reset was
// a crash (cameraWakeGuardResetIsCrash()) and not a planned reboot. Such a boot raises the wake-failure reboot count
// by one (as a guard reboot does), so wakes that fail by crashing the board (brownout at camera power-up, a panic or
// watchdog in the driver) reach the fallback after CAMERA_WAKE_GUARD_REBOOTS in a row, also from a count of 0.
bool cameraWakeGuardCrashInWake(bool marker, bool plannedReboot, int resetReason);

// What this boot does. reboots: the wake-failure reboot count read at boot (0 after a power-on);
// guardReboot: this boot counts as a guard reboot (cameraWakeGuardCountsAsGuardReboot(): the reboot a failed wake
// caused, or an unplanned crash reset). Fallback only for a guard reboot with the count at CAMERA_WAKE_GUARD_REBOOTS
// or more, so an unrelated crash with that count gives fallback too. An ordinary reboot (config save, OTA, /reboot,
// the two reboots without a wake: no frame from a running camera, LoadFromMemory failure) with that count, i.e. from
// fallback or probation, resumes probation: the fallback's 24 h are not started again, and the count is kept, so the
// next guard reboot brings the fallback back.
camera_wake_guard_boot_t cameraWakeGuardBootMode(uint32_t reboots, bool guardReboot);

// The whole boot decision of the guard (ReadWakeGuardBootState() / CheckWakeRebootGuard(), and the host tests)
typedef struct
{
    uint32_t count;                // wake-failure reboot count for this boot (to store in RTC memory)
    bool guardReboot;              // the guard-reboot flag was set (a failed wake caused the reboot)
    bool crashReset;               // an unplanned crash reset (cameraWakeGuardResetIsCrash(), not planned)
    bool wakeCrash;                // that crash came during a camera wake (marker): count raised by one
    camera_wake_guard_boot_t mode; // cameraWakeGuardBootMode(count, guardReboot || crashReset)
} camera_wake_guard_boot_state_t;

// count: the stored count (cameraWakeGuardStoredCount(): 0 if not valid, never above CAMERA_WAKE_GUARD_COUNT_MAX);
// flagValid / markerValid: guard-reboot flag and wake-in-progress marker valid; planned: planned-reboot marker;
// resetReason: esp_reset_reason(). A power-on (CAMERA_WAKE_RST_POWERON) ignores count, flag, marker and planned
// (random RTC memory): count 0, normal mode. Otherwise a crash in a wake raises the count (cameraWakeGuardCountRaise():
// saturated). A count above CAMERA_WAKE_GUARD_COUNT_MAX (only from a caller that skipped cameraWakeGuardStoredCount())
// is clamped to it: defensive only, the firmware never passes one.
camera_wake_guard_boot_state_t cameraWakeGuardBoot(uint32_t count, bool flagValid, bool markerValid, bool planned,
                                                   int resetReason);

#endif // CAMERA_WAKE_CHECK_H
