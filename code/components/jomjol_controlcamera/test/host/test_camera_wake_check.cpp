// Host tests of camera_wake_check.cpp (idle mode / camera clock settings and defaults, settle time, flash wait cap,
// light wake check verdicts, reboot-loop guard recovery period, guard-reboot flag and boot mode)
#include "camera_wake_check.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static int failures = 0;

#define EXPECT(cond)                                                                                                 \
    do                                                                                                               \
    {                                                                                                                \
        if (!(cond))                                                                                                 \
        {                                                                                                            \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                              \
            failures++;                                                                                              \
        }                                                                                                            \
    } while (0)

static void testIdleModeSetting(void)
{
    // Defaults (bench 22 Dec 2026: light wakes lost the OV2640 registers every time)
    EXPECT(CAMERA_IDLE_DEFAULT == CAMERA_IDLE_FULL);
    EXPECT(cameraIdleModeFromString("off") == CAMERA_IDLE_OFF);
    EXPECT(cameraIdleModeFromString("light") == CAMERA_IDLE_LIGHT);
    EXPECT(cameraIdleModeFromString("full") == CAMERA_IDLE_FULL);
    // Older config.ini values: true / on = full (the recommended power-down), false = off
    EXPECT(cameraIdleModeFromString("true") == CAMERA_IDLE_FULL);
    EXPECT(cameraIdleModeFromString("on") == CAMERA_IDLE_FULL);
    EXPECT(cameraIdleModeFromString("false") == CAMERA_IDLE_OFF);
    // Case and surrounding spaces
    EXPECT(cameraIdleModeFromString("  Full\t") == CAMERA_IDLE_FULL);
    EXPECT(cameraIdleModeFromString("LIGHT") == CAMERA_IDLE_LIGHT);
    EXPECT(cameraIdleModeFromString(" TRUE ") == CAMERA_IDLE_FULL);
    EXPECT(cameraIdleModeFromString("Off\r\n") == CAMERA_IDLE_OFF);
    // Unknown
    EXPECT(cameraIdleModeFromString("") == -1);
    EXPECT(cameraIdleModeFromString("   ") == -1);
    EXPECT(cameraIdleModeFromString("fullx") == -1);
    EXPECT(cameraIdleModeFromString("f ull") == -1);
    EXPECT(cameraIdleModeFromString("1") == -1);
    EXPECT(cameraIdleModeFromString("a-very-long-value") == -1);
    EXPECT(cameraIdleModeFromString(NULL) == -1);
    // Names (anything unknown reads as the default)
    EXPECT(std::strcmp(cameraIdleModeName(CAMERA_IDLE_OFF), "off") == 0);
    EXPECT(std::strcmp(cameraIdleModeName(CAMERA_IDLE_LIGHT), "light") == 0);
    EXPECT(std::strcmp(cameraIdleModeName(CAMERA_IDLE_FULL), "full") == 0);
    EXPECT(std::strcmp(cameraIdleModeName(-1), "full") == 0);
    // Round trip
    for (int m = CAMERA_IDLE_OFF; m <= CAMERA_IDLE_FULL; m++)
    {
        EXPECT(cameraIdleModeFromString(cameraIdleModeName(m)) == m);
    }
    // In force: diag override wins, else off in the guard's fallback, else configured
    EXPECT(cameraIdleModeInForce(-1, false, CAMERA_IDLE_FULL) == CAMERA_IDLE_FULL);
    EXPECT(cameraIdleModeInForce(-1, false, CAMERA_IDLE_LIGHT) == CAMERA_IDLE_LIGHT);
    EXPECT(cameraIdleModeInForce(-1, true, CAMERA_IDLE_FULL) == CAMERA_IDLE_OFF);
    EXPECT(cameraIdleModeInForce(CAMERA_IDLE_LIGHT, true, CAMERA_IDLE_FULL) == CAMERA_IDLE_LIGHT);
    EXPECT(cameraIdleModeInForce(CAMERA_IDLE_OFF, false, CAMERA_IDLE_FULL) == CAMERA_IDLE_OFF);
}

static void testXclkSetting(void)
{
    // Default and fallback 10 MHz (bench: always on at 20 MHz lost 66.5 % of the pings, 10 and 8 MHz none)
    EXPECT(CAMERA_XCLK_MHZ_DEFAULT == 10);
    EXPECT(CAMERA_XCLK_MHZ_FALLBACK == 10);
    EXPECT(cameraXclkMhzValid(CAMERA_XCLK_MHZ_DEFAULT));
    EXPECT(cameraXclkMhzValid(CAMERA_XCLK_MHZ_FALLBACK));
    EXPECT(cameraXclkMhzValid(8));
    EXPECT(cameraXclkMhzValid(10));
    EXPECT(cameraXclkMhzValid(20));
    EXPECT(!cameraXclkMhzValid(16));
    EXPECT(!cameraXclkMhzValid(0));
    EXPECT(!cameraXclkMhzValid(-10));
    EXPECT(!cameraXclkMhzValid(24));
    // In force: diag override wins, else the fallback clock in fallback, else configured
    EXPECT(cameraXclkMhzInForce(-1, false, 20) == 20);
    EXPECT(cameraXclkMhzInForce(-1, false, 8) == 8);
    EXPECT(cameraXclkMhzInForce(-1, true, 20) == CAMERA_XCLK_MHZ_FALLBACK);
    EXPECT(cameraXclkMhzInForce(-1, true, 8) == CAMERA_XCLK_MHZ_FALLBACK);
    EXPECT(cameraXclkMhzInForce(20, true, 8) == 20);
    EXPECT(cameraXclkMhzInForce(8, false, 10) == 8);
}

static void testSettleTime(void)
{
    // Automatic: 1000 ms at 20 MHz, scaled by the frame rate (20 / XCLK MHz)
    EXPECT(cameraWakeSettleMs(20, -1) == 1000);
    EXPECT(cameraWakeSettleMs(10, -1) == 2000);
    EXPECT(cameraWakeSettleMs(8, -1) == 2500);
    EXPECT(cameraWakeSettleMs(CAMERA_XCLK_MHZ_DEFAULT, -1) == 2000);
    EXPECT(cameraWakeSettleMs(0, -1) == 1000);  // clock not known: the reference clock
    EXPECT(cameraWakeSettleMs(-5, -1) == 1000);
    // Lower clock, never shorter
    EXPECT(cameraWakeSettleMs(8, -1) >= cameraWakeSettleMs(10, -1));
    EXPECT(cameraWakeSettleMs(10, -1) >= cameraWakeSettleMs(20, -1));
    // Diag override wins, clamped
    EXPECT(cameraWakeSettleMs(10, 0) == 0);
    EXPECT(cameraWakeSettleMs(10, 500) == 500);
    EXPECT(cameraWakeSettleMs(20, 10000) == 10000);
    EXPECT(cameraWakeSettleMs(20, 20000) == CAMERA_WAKE_SETTLE_MAX_OVERRIDE_MS);
}

static void testFlashWait(void)
{
    // Capture delay (ms): capped, smaller values (no flash wait at <= 0) unchanged
    EXPECT(captureFlashDelayClampMs(0) == 0);
    EXPECT(captureFlashDelayClampMs(-5) == -5);
    EXPECT(captureFlashDelayClampMs(2500) == 2500);
    EXPECT(captureFlashDelayClampMs(CAPTURE_FLASH_DELAY_MAX_MS) == CAPTURE_FLASH_DELAY_MAX_MS);
    EXPECT(captureFlashDelayClampMs(CAPTURE_FLASH_DELAY_MAX_MS + 1) == CAPTURE_FLASH_DELAY_MAX_MS);
    EXPECT(captureFlashDelayClampMs(2147483647) == CAPTURE_FLASH_DELAY_MAX_MS);
    // WaitBeforeTakingPicture (s): 0 .. 10 s
    EXPECT(WAIT_BEFORE_PICTURE_MAX_S == 10);
    EXPECT(waitBeforePictureClampS(2) == 2);
    EXPECT(waitBeforePictureClampS(10) == 10);
    EXPECT(waitBeforePictureClampS(11) == 10);
    EXPECT(waitBeforePictureClampS(600) == 10);
    EXPECT(waitBeforePictureClampS(0) == 0);
    EXPECT(waitBeforePictureClampS(-3) == 0);
    EXPECT(waitBeforePictureClampS(2147483647L) == 10);
    EXPECT(waitBeforePictureClampS(-2147483647L - 1) == 0);
    // ... to ms without overflow (2147484 s x 1000 would overflow an int)
    EXPECT(waitBeforePictureMs(2) == 2000);
    EXPECT(waitBeforePictureMs(10) == CAPTURE_FLASH_DELAY_MAX_MS);
    EXPECT(waitBeforePictureMs(2147484L) == CAPTURE_FLASH_DELAY_MAX_MS);
    EXPECT(waitBeforePictureMs(2147483647L) == CAPTURE_FLASH_DELAY_MAX_MS);
    EXPECT(waitBeforePictureMs(-2147483647L - 1) == 0);
}

static void testFlashWaitParse(void)
{
    bool clamped = true;
    // 0, no number, "" and "-": zeroValue (config.ini: 2, setup page: 0), not clamped
    EXPECT(waitBeforePictureParseS("0", 2, &clamped) == 2);
    EXPECT(!clamped);
    EXPECT(waitBeforePictureParseS("0", 0, &clamped) == 0);
    EXPECT(!clamped);
    clamped = true;
    EXPECT(waitBeforePictureParseS("", 2, &clamped) == 2);
    EXPECT(!clamped);
    clamped = true;
    EXPECT(waitBeforePictureParseS("-", 2, &clamped) == 2);
    EXPECT(!clamped);
    EXPECT(waitBeforePictureParseS("abc", 2, &clamped) == 2);
    EXPECT(!clamped);
    EXPECT(waitBeforePictureParseS(NULL, 2, &clamped) == 2);
    EXPECT(!clamped);
    // whole seconds, as std::stoi() read them
    EXPECT(waitBeforePictureParseS("2.5", 0, &clamped) == 2);
    EXPECT(!clamped);
    EXPECT(waitBeforePictureParseS(" 5", 2, &clamped) == 5);
    EXPECT(!clamped);
    EXPECT(waitBeforePictureParseS("10", 2, &clamped) == 10);
    EXPECT(!clamped);
    EXPECT(waitBeforePictureParseS("0.5", 2, &clamped) == 2); // reads as 0
    EXPECT(!clamped);
    // negatives: no flash wait, clamped
    EXPECT(waitBeforePictureParseS("-1", 2, &clamped) == 0);
    EXPECT(clamped);
    EXPECT(waitBeforePictureParseS("-3.7", 2, &clamped) == 0);
    EXPECT(clamped);
    EXPECT(waitBeforePictureParseS("-99999999999999999999999", 2, &clamped) == 0);
    EXPECT(clamped);
    // too large, also past long (strtol() saturates): the cap, clamped
    EXPECT(waitBeforePictureParseS("11", 2, &clamped) == WAIT_BEFORE_PICTURE_MAX_S);
    EXPECT(clamped);
    EXPECT(waitBeforePictureParseS("2147483648", 2, &clamped) == WAIT_BEFORE_PICTURE_MAX_S);
    EXPECT(clamped);
    EXPECT(waitBeforePictureParseS("99999999999999999999999", 2, &clamped) == WAIT_BEFORE_PICTURE_MAX_S);
    EXPECT(clamped);
    // clamped may be NULL
    EXPECT(waitBeforePictureParseS("600", 2, NULL) == WAIT_BEFORE_PICTURE_MAX_S);
    EXPECT(waitBeforePictureParseS("3", 2, NULL) == 3);
}

static void testOv2640(void)
{
    const uint16_t pid = 0x26; // OV2640_PID
    const uint8_t ver = 0x42;
    // The review finding: register 0x0A reads 0x26 (the whole PID), not PID >> 8 (0x00)
    EXPECT(ov2640LightWakeVerdict(0x26, 0x42, 0x10, pid, ver, true) == CAMERA_WAKE_CHECK_OK);
    EXPECT(ov2640LightWakeVerdict(0x26, 0x42, 0x10 | 0x0F, pid, ver, true) == CAMERA_WAKE_CHECK_OK);
    EXPECT(ov2640LightWakeVerdict((pid >> 8) & 0xFF, 0x42, 0x10, pid, ver, true) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    // Another version, no answer (SCCB read failure reads 0x00 or 0xFF), a read error
    EXPECT(ov2640LightWakeVerdict(0x26, 0x41, 0x10, pid, ver, true) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    EXPECT(ov2640LightWakeVerdict(0x00, 0x00, 0x00, pid, ver, true) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    EXPECT(ov2640LightWakeVerdict(0xFF, 0xFF, 0xFF, pid, ver, true) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    EXPECT(ov2640LightWakeVerdict(-1, 0x42, 0x10, pid, ver, true) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    EXPECT(ov2640LightWakeVerdict(0x26, -1, 0x10, pid, ver, true) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    // A DSP bank value read with the sensor bank still selected (stale bank) is no ID
    EXPECT(ov2640LightWakeVerdict(0x7F, 0x42, 0x10, pid, ver, true) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    // ID fine, JPEG bit gone: registers lost
    EXPECT(ov2640LightWakeVerdict(0x26, 0x42, 0x00, pid, ver, true) == CAMERA_WAKE_CHECK_REGS_LOST);
    EXPECT(ov2640LightWakeVerdict(0x26, 0x42, 0xEF, pid, ver, true) == CAMERA_WAKE_CHECK_REGS_LOST);
    EXPECT(ov2640LightWakeVerdict(0x26, 0x42, -1, pid, ver, true) == CAMERA_WAKE_CHECK_REGS_LOST);
    // Not JPEG: IMAGE_MODE is not checked
    EXPECT(ov2640LightWakeVerdict(0x26, 0x42, 0x00, pid, ver, false) == CAMERA_WAKE_CHECK_OK);
}

static void testOv16(void)
{
    EXPECT(ov16LightWakeVerdict(0x36, 0x60, 0x3660) == CAMERA_WAKE_CHECK_OK);
    EXPECT(ov16LightWakeVerdict(0x56, 0x40, 0x5640) == CAMERA_WAKE_CHECK_OK);
    EXPECT(ov16LightWakeVerdict(0x36, 0x40, 0x3660) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    EXPECT(ov16LightWakeVerdict(0x56, 0x60, 0x3660) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    EXPECT(ov16LightWakeVerdict(-1, 0x60, 0x3660) == CAMERA_WAKE_CHECK_ID_MISMATCH);
    EXPECT(ov16LightWakeVerdict(0x36, -1, 0x3660) == CAMERA_WAKE_CHECK_ID_MISMATCH);
}

static void testGuardPeriod(void)
{
    const int64_t hour = 60LL * 60 * 1000000;
    EXPECT(!cameraWakeGuardPeriodDone(0, 0));
    EXPECT(!cameraWakeGuardPeriodDone(287, 24 * hour - 1));
    EXPECT(cameraWakeGuardPeriodDone(288, 0));             // rounds first
    EXPECT(cameraWakeGuardPeriodDone(1, 24 * hour));       // time first
    EXPECT(cameraWakeGuardPeriodDone(0xFFFFFFFFu, 48 * hour));
    EXPECT(!cameraWakeGuardPeriodDone(10, -5));            // clock not past the start
}

static void testGuardRebootFlag(void)
{
    EXPECT(cameraWakeGuardRebootFlagValid(CAMERA_WAKE_GUARD_REBOOT_MAGIC, CAMERA_WAKE_GUARD_REBOOT_CHECK));
    EXPECT(!cameraWakeGuardRebootFlagValid(0, 0)); // cleared at every boot
    EXPECT(!cameraWakeGuardRebootFlagValid(CAMERA_WAKE_GUARD_REBOOT_MAGIC, 0));
    EXPECT(!cameraWakeGuardRebootFlagValid(0, CAMERA_WAKE_GUARD_REBOOT_CHECK));
    EXPECT(!cameraWakeGuardRebootFlagValid(CAMERA_WAKE_GUARD_REBOOT_MAGIC, CAMERA_WAKE_GUARD_REBOOT_CHECK ^ 1u));
    EXPECT(!cameraWakeGuardRebootFlagValid(0xFFFFFFFFu, 0xFFFFFFFFu));
    EXPECT(!cameraWakeGuardRebootFlagValid(CAMERA_WAKE_GUARD_REBOOT_MAGIC, CAMERA_WAKE_GUARD_REBOOT_MAGIC));
    EXPECT(CAMERA_WAKE_GUARD_REBOOT_CHECK != CAMERA_WAKE_GUARD_REBOOT_MAGIC);
    EXPECT(CAMERA_WAKE_GUARD_REBOOT_CHECK != ~CAMERA_WAKE_GUARD_REBOOT_MAGIC);
}

static void testGuardBootMode(void)
{
    // Below the count: normal, flag or not
    EXPECT(cameraWakeGuardBootMode(0, false) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(cameraWakeGuardBootMode(0, true) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(cameraWakeGuardBootMode(1, false) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(cameraWakeGuardBootMode(1, true) == CAMERA_WAKE_GUARD_BOOT_NORMAL); // first guard reboot
    // At or above the count: fallback only right after a guard reboot
    EXPECT(cameraWakeGuardBootMode(CAMERA_WAKE_GUARD_REBOOTS, true) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);
    EXPECT(cameraWakeGuardBootMode(CAMERA_WAKE_GUARD_REBOOTS + 5, true) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);
    // The review finding: an ordinary reboot in fallback / probation resumes probation, no fresh 24 h fallback
    EXPECT(cameraWakeGuardBootMode(CAMERA_WAKE_GUARD_REBOOTS, false) == CAMERA_WAKE_GUARD_BOOT_PROBATION);
    EXPECT(cameraWakeGuardBootMode(CAMERA_WAKE_GUARD_REBOOTS + 5, false) == CAMERA_WAKE_GUARD_BOOT_PROBATION);
}

static void testGuardCrashReset(void)
{
    // ESP-IDF 5.3 esp_reset_reason_t: 0 UNKNOWN, 1 POWERON, 2 EXT, 3 SW, 4 PANIC, 5 INT_WDT, 6 TASK_WDT, 7 WDT,
    // 8 DEEPSLEEP, 9 BROWNOUT, 10 SDIO, 11 USB, 12 JTAG, 13 EFUSE, 14 PWR_GLITCH, 15 CPU_LOCKUP
    EXPECT(cameraWakeGuardResetIsCrash(4));
    EXPECT(cameraWakeGuardResetIsCrash(5));
    EXPECT(cameraWakeGuardResetIsCrash(6));
    EXPECT(cameraWakeGuardResetIsCrash(7));
    EXPECT(cameraWakeGuardResetIsCrash(9));
    const int notCrash[] = {0, 1, 2, 3, 8, 10, 11, 12, 13, 14, 15, -1, 100};
    for (int r : notCrash)
    {
        EXPECT(!cameraWakeGuardResetIsCrash(r));
    }

    // Flag set: always a guard reboot (doReboot() marks it planned too; a crash while it shuts down as well)
    EXPECT(cameraWakeGuardCountsAsGuardReboot(true, true, 3));
    EXPECT(cameraWakeGuardCountsAsGuardReboot(true, false, 3));
    EXPECT(cameraWakeGuardCountsAsGuardReboot(true, true, CAMERA_WAKE_RST_PANIC));
    EXPECT(cameraWakeGuardCountsAsGuardReboot(true, false, CAMERA_WAKE_RST_BROWNOUT));
    // No flag, unplanned crash: counts (a wake that fails by crashing the board)
    EXPECT(cameraWakeGuardCountsAsGuardReboot(false, false, CAMERA_WAKE_RST_PANIC));
    EXPECT(cameraWakeGuardCountsAsGuardReboot(false, false, CAMERA_WAKE_RST_INT_WDT));
    EXPECT(cameraWakeGuardCountsAsGuardReboot(false, false, CAMERA_WAKE_RST_TASK_WDT));
    EXPECT(cameraWakeGuardCountsAsGuardReboot(false, false, CAMERA_WAKE_RST_WDT));
    EXPECT(cameraWakeGuardCountsAsGuardReboot(false, false, CAMERA_WAKE_RST_BROWNOUT));
    // No flag, planned (config save, /reboot, OTA; also a watchdog while such a reboot shuts down): ordinary
    EXPECT(!cameraWakeGuardCountsAsGuardReboot(false, true, CAMERA_WAKE_RST_PANIC));
    EXPECT(!cameraWakeGuardCountsAsGuardReboot(false, true, CAMERA_WAKE_RST_WDT));
    EXPECT(!cameraWakeGuardCountsAsGuardReboot(false, true, 3)); // ESP_RST_SW
    // No flag, not a crash: ordinary
    EXPECT(!cameraWakeGuardCountsAsGuardReboot(false, false, 3));  // esp_restart() without the marker
    EXPECT(!cameraWakeGuardCountsAsGuardReboot(false, false, 1));  // power-on (count cleared anyway)
    EXPECT(!cameraWakeGuardCountsAsGuardReboot(false, false, 8));  // deep sleep
    EXPECT(!cameraWakeGuardCountsAsGuardReboot(false, false, 0));  // unknown

    // With the count at the limit: an unplanned crash gives fallback (the review finding), a planned reboot probation
    EXPECT(cameraWakeGuardBootMode(CAMERA_WAKE_GUARD_REBOOTS,
                                   cameraWakeGuardCountsAsGuardReboot(false, false, CAMERA_WAKE_RST_BROWNOUT)) ==
           CAMERA_WAKE_GUARD_BOOT_FALLBACK);
    EXPECT(cameraWakeGuardBootMode(CAMERA_WAKE_GUARD_REBOOTS,
                                   cameraWakeGuardCountsAsGuardReboot(false, true, CAMERA_WAKE_RST_PANIC)) ==
           CAMERA_WAKE_GUARD_BOOT_PROBATION);
    // Below the limit a crash changes nothing
    EXPECT(cameraWakeGuardBootMode(1, cameraWakeGuardCountsAsGuardReboot(false, false, CAMERA_WAKE_RST_PANIC)) ==
           CAMERA_WAKE_GUARD_BOOT_NORMAL);
}

static void testWakeCrashMarker(void)
{
    EXPECT(cameraWakeInProgressMarkerValid(CAMERA_WAKE_IN_PROGRESS_MAGIC, CAMERA_WAKE_IN_PROGRESS_CHECK));
    EXPECT(!cameraWakeInProgressMarkerValid(0, 0)); // cleared after every wake and at every boot
    EXPECT(!cameraWakeInProgressMarkerValid(CAMERA_WAKE_IN_PROGRESS_MAGIC, 0));
    EXPECT(!cameraWakeInProgressMarkerValid(0, CAMERA_WAKE_IN_PROGRESS_CHECK));
    EXPECT(!cameraWakeInProgressMarkerValid(0xFFFFFFFFu, 0xFFFFFFFFu));
    EXPECT(!cameraWakeInProgressMarkerValid(CAMERA_WAKE_IN_PROGRESS_MAGIC, CAMERA_WAKE_IN_PROGRESS_CHECK ^ 1u));
    // Not the guard-reboot flag's pair, either way round
    EXPECT(!cameraWakeInProgressMarkerValid(CAMERA_WAKE_GUARD_REBOOT_MAGIC, CAMERA_WAKE_GUARD_REBOOT_CHECK));
    EXPECT(!cameraWakeGuardRebootFlagValid(CAMERA_WAKE_IN_PROGRESS_MAGIC, CAMERA_WAKE_IN_PROGRESS_CHECK));
    EXPECT(CAMERA_WAKE_IN_PROGRESS_CHECK != CAMERA_WAKE_GUARD_REBOOT_CHECK);

    // Marker set, unplanned crash: a crash in a wake
    EXPECT(cameraWakeGuardCrashInWake(true, false, CAMERA_WAKE_RST_PANIC));
    EXPECT(cameraWakeGuardCrashInWake(true, false, CAMERA_WAKE_RST_INT_WDT));
    EXPECT(cameraWakeGuardCrashInWake(true, false, CAMERA_WAKE_RST_TASK_WDT));
    EXPECT(cameraWakeGuardCrashInWake(true, false, CAMERA_WAKE_RST_WDT));
    EXPECT(cameraWakeGuardCrashInWake(true, false, CAMERA_WAKE_RST_BROWNOUT));
    // Planned (a reboot, or a crash while a planned reboot shuts down, during a wake): not counted
    EXPECT(!cameraWakeGuardCrashInWake(true, true, CAMERA_WAKE_RST_PANIC));
    EXPECT(!cameraWakeGuardCrashInWake(true, true, CAMERA_WAKE_RST_BROWNOUT));
    EXPECT(!cameraWakeGuardCrashInWake(true, true, 3));
    // Not a crash (esp_restart() without the planned marker, power-on, deep sleep, unknown)
    EXPECT(!cameraWakeGuardCrashInWake(true, false, 3));
    EXPECT(!cameraWakeGuardCrashInWake(true, false, 1));
    EXPECT(!cameraWakeGuardCrashInWake(true, false, 8));
    EXPECT(!cameraWakeGuardCrashInWake(true, false, 0));
    // No marker: a crash outside a wake
    EXPECT(!cameraWakeGuardCrashInWake(false, false, CAMERA_WAKE_RST_PANIC));
    EXPECT(!cameraWakeGuardCrashInWake(false, false, CAMERA_WAKE_RST_BROWNOUT));
}

// The RTC state over a sequence of boots, as ClassControllCamera.cpp keeps it: count (cleared at power-on and
// after a recovery period), flag (set just before a guard reboot, read and cleared at every boot), wake-in-progress
// marker (set while a wake runs, read and cleared at every boot)
struct GuardRtc
{
    uint32_t reboots;
    uint32_t flagMagic;
    uint32_t flagCheck;
    uint32_t markerMagic;
    uint32_t markerCheck;
    uint32_t countMagic; // count record (with reboots): valid only as written by writeCount()
    uint32_t countCheck;
};

// wakeGuardWrite() of ClassControllCamera.cpp
static void writeCount(GuardRtc &rtc, uint32_t reboots)
{
    rtc.countMagic = CAMERA_WAKE_GUARD_MAGIC;
    rtc.reboots = reboots;
    rtc.countCheck = cameraWakeGuardCheckValue(reboots);
}

enum BootKind
{
    BOOT_POWER_ON,
    BOOT_GUARD,        // the flow's second wake failure in a row: count + 1, flag set, esp_restart()
    BOOT_ORDINARY,     // config save, OTA, /reboot (planned): RTC memory kept, flag not set
    BOOT_CRASH,        // unplanned panic / watchdog / brownout outside a wake (or one the marker missed)
    BOOT_WAKE_CRASH,   // unplanned brownout during a wake (marker set; e.g. the camera's inrush at power-up)
    BOOT_WAKE_PLANNED, // a planned reboot during a wake (marker set; a panic while it shuts down)
};

// wakeGuardRead() of ClassControllCamera.cpp: the same pure rule (record not valid, or a count above
// CAMERA_WAKE_GUARD_COUNT_MAX: 0)
static uint32_t storedCount(const GuardRtc &rtc)
{
    return cameraWakeGuardStoredCount(rtc.countMagic, rtc.reboots, rtc.countCheck);
}

// One boot as ClassControllCamera.cpp does it: the reboot before it (flowWakeFailedLocked() raises the count and sets
// the flag; a wake sets the marker), then ReadWakeGuardBootState() (cameraWakeGuardBoot(), the firmware's own
// decision) and CheckWakeRebootGuard() (its mode)
static camera_wake_guard_boot_t bootWith(GuardRtc &rtc, BootKind kind)
{
    if (kind == BOOT_GUARD)
    {
        writeCount(rtc, cameraWakeGuardCountRaise(storedCount(rtc)));
        rtc.flagMagic = CAMERA_WAKE_GUARD_REBOOT_MAGIC;
        rtc.flagCheck = CAMERA_WAKE_GUARD_REBOOT_CHECK;
    }
    if ((kind == BOOT_WAKE_CRASH) || (kind == BOOT_WAKE_PLANNED))
    {
        rtc.markerMagic = CAMERA_WAKE_IN_PROGRESS_MAGIC;
        rtc.markerCheck = CAMERA_WAKE_IN_PROGRESS_CHECK;
    }
    // doReboot() marks it planned
    const bool planned = (kind == BOOT_ORDINARY) || (kind == BOOT_GUARD) || (kind == BOOT_WAKE_PLANNED);
    int reason = 3; // ESP_RST_SW
    if (kind == BOOT_POWER_ON)
    {
        reason = CAMERA_WAKE_RST_POWERON;
    }
    else if ((kind == BOOT_CRASH) || (kind == BOOT_WAKE_CRASH))
    {
        reason = CAMERA_WAKE_RST_BROWNOUT;
    }
    else if (kind == BOOT_WAKE_PLANNED)
    {
        reason = CAMERA_WAKE_RST_PANIC;
    }
    const camera_wake_guard_boot_state_t st =
        cameraWakeGuardBoot(storedCount(rtc), cameraWakeGuardRebootFlagValid(rtc.flagMagic, rtc.flagCheck),
                            cameraWakeInProgressMarkerValid(rtc.markerMagic, rtc.markerCheck), planned, reason);
    writeCount(rtc, st.count); // wakeGuardWrite()
    rtc.flagMagic = 0;      // consumed at every boot
    rtc.flagCheck = 0;
    rtc.markerMagic = 0;
    rtc.markerCheck = 0;
    return st.mode;
}

// cameraWakeGuardCountRaise() and cameraWakeGuardBoot() directly: saturation, power-on, the state fields
static void testGuardBootDecision(void)
{
    EXPECT(cameraWakeGuardCountRaise(0) == 1);
    EXPECT(cameraWakeGuardCountRaise(1) == 2);
    EXPECT(cameraWakeGuardCountRaise(CAMERA_WAKE_GUARD_COUNT_MAX - 1) == CAMERA_WAKE_GUARD_COUNT_MAX);
    EXPECT(cameraWakeGuardCountRaise(CAMERA_WAKE_GUARD_COUNT_MAX) == CAMERA_WAKE_GUARD_COUNT_MAX);
    EXPECT(cameraWakeGuardCountRaise(0xFFFFFFFFu) == CAMERA_WAKE_GUARD_COUNT_MAX); // never wraps to 0
    EXPECT(CAMERA_WAKE_GUARD_COUNT_MAX >= CAMERA_WAKE_GUARD_REBOOTS);

    // Power-on: count, flag, marker and planned ignored (random RTC memory)
    camera_wake_guard_boot_state_t st = cameraWakeGuardBoot(5, true, true, true, CAMERA_WAKE_RST_POWERON);
    EXPECT(st.count == 0);
    EXPECT(!st.guardReboot && !st.crashReset && !st.wakeCrash);
    EXPECT(st.mode == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    st = cameraWakeGuardBoot(5, false, true, false, CAMERA_WAKE_RST_POWERON);
    EXPECT((st.count == 0) && !st.wakeCrash && (st.mode == CAMERA_WAKE_GUARD_BOOT_NORMAL));

    // Guard reboot at the limit: fallback, count unchanged (raised before the reboot)
    st = cameraWakeGuardBoot(2, true, false, true, 3);
    EXPECT((st.count == 2) && st.guardReboot && !st.crashReset && !st.wakeCrash);
    EXPECT(st.mode == CAMERA_WAKE_GUARD_BOOT_FALLBACK);
    // Crash in a wake: raised by one
    st = cameraWakeGuardBoot(1, false, true, false, CAMERA_WAKE_RST_TASK_WDT);
    EXPECT((st.count == 2) && !st.guardReboot && st.crashReset && st.wakeCrash);
    EXPECT(st.mode == CAMERA_WAKE_GUARD_BOOT_FALLBACK);
    // ... saturated at the limit
    st = cameraWakeGuardBoot(CAMERA_WAKE_GUARD_COUNT_MAX, false, true, false, CAMERA_WAKE_RST_BROWNOUT);
    EXPECT((st.count == CAMERA_WAKE_GUARD_COUNT_MAX) && st.wakeCrash);
    EXPECT(st.mode == CAMERA_WAKE_GUARD_BOOT_FALLBACK);
    // A count above the limit: the firmware never passes one (cameraWakeGuardStoredCount() reads such a record as 0,
    // see testGuardStoredCount()); cameraWakeGuardBoot() clamps it all the same (defensive only), never wraps it
    st = cameraWakeGuardBoot(0xFFFFFFFFu, false, true, false, CAMERA_WAKE_RST_PANIC);
    EXPECT(st.count == CAMERA_WAKE_GUARD_COUNT_MAX);
    // Crash outside a wake at the limit: fallback (backstop), count kept
    st = cameraWakeGuardBoot(3, false, false, false, CAMERA_WAKE_RST_PANIC);
    EXPECT((st.count == 3) && st.crashReset && !st.wakeCrash && (st.mode == CAMERA_WAKE_GUARD_BOOT_FALLBACK));
    // Planned reboot at the limit (an OTA backstop watchdog reset is marked planned): probation, not counted
    st = cameraWakeGuardBoot(3, false, true, true, CAMERA_WAKE_RST_WDT);
    EXPECT((st.count == 3) && !st.crashReset && !st.wakeCrash && (st.mode == CAMERA_WAKE_GUARD_BOOT_PROBATION));
    // Below the limit, nothing set: normal
    st = cameraWakeGuardBoot(0, false, false, false, 3);
    EXPECT((st.count == 0) && (st.mode == CAMERA_WAKE_GUARD_BOOT_NORMAL));
}

// The stored count record (wakeGuardRead()): valid only with the magic, the check value and a count up to the limit
static void testGuardStoredCount(void)
{
    EXPECT(cameraWakeGuardStoredCount(CAMERA_WAKE_GUARD_MAGIC, 0, cameraWakeGuardCheckValue(0)) == 0);
    EXPECT(cameraWakeGuardStoredCount(CAMERA_WAKE_GUARD_MAGIC, 1, cameraWakeGuardCheckValue(1)) == 1);
    EXPECT(cameraWakeGuardStoredCount(CAMERA_WAKE_GUARD_MAGIC, CAMERA_WAKE_GUARD_REBOOTS,
                                      cameraWakeGuardCheckValue(CAMERA_WAKE_GUARD_REBOOTS)) == CAMERA_WAKE_GUARD_REBOOTS);
    EXPECT(cameraWakeGuardStoredCount(CAMERA_WAKE_GUARD_MAGIC, CAMERA_WAKE_GUARD_COUNT_MAX,
                                      cameraWakeGuardCheckValue(CAMERA_WAKE_GUARD_COUNT_MAX)) ==
           CAMERA_WAKE_GUARD_COUNT_MAX);
    // Above the limit (never written by the firmware): not valid, read as 0
    EXPECT(cameraWakeGuardStoredCount(CAMERA_WAKE_GUARD_MAGIC, CAMERA_WAKE_GUARD_COUNT_MAX + 1,
                                      cameraWakeGuardCheckValue(CAMERA_WAKE_GUARD_COUNT_MAX + 1)) == 0);
    EXPECT(cameraWakeGuardStoredCount(CAMERA_WAKE_GUARD_MAGIC, 0xFFFFFFFFu, cameraWakeGuardCheckValue(0xFFFFFFFFu)) ==
           0);
    // Wrong magic or check value (random RTC memory after a power-on, a cleared record)
    EXPECT(cameraWakeGuardStoredCount(0, 2, cameraWakeGuardCheckValue(2)) == 0);
    EXPECT(cameraWakeGuardStoredCount(CAMERA_WAKE_GUARD_MAGIC, 2, cameraWakeGuardCheckValue(3)) == 0);
    EXPECT(cameraWakeGuardStoredCount(CAMERA_WAKE_GUARD_MAGIC, 2, 0) == 0);
    EXPECT(cameraWakeGuardStoredCount(0xDEADBEEFu, 0xDEADBEEFu, 0xDEADBEEFu) == 0);
    EXPECT(cameraWakeGuardStoredCount(0, 0, 0) == 0);
    // The check value depends on the count
    EXPECT(cameraWakeGuardCheckValue(1) != cameraWakeGuardCheckValue(2));
}

// A board that keeps failing wakes stays at the limit (in fallback), it never wraps back to normal
static void testGuardSaturation(void)
{
    GuardRtc rtc = {0, 0, 0, 0, 0, 0, 0};
    for (uint32_t i = 0; i < CAMERA_WAKE_GUARD_COUNT_MAX + 20; i++)
    {
        const camera_wake_guard_boot_t m = bootWith(rtc, (i % 2) ? BOOT_GUARD : BOOT_WAKE_CRASH);
        EXPECT(m == ((i + 1 < CAMERA_WAKE_GUARD_REBOOTS) ? CAMERA_WAKE_GUARD_BOOT_NORMAL
                                                         : CAMERA_WAKE_GUARD_BOOT_FALLBACK));
        EXPECT(rtc.reboots == ((i + 1 < CAMERA_WAKE_GUARD_COUNT_MAX) ? i + 1 : CAMERA_WAKE_GUARD_COUNT_MAX));
    }
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION);
    EXPECT(rtc.reboots == CAMERA_WAKE_GUARD_COUNT_MAX);
}

static void testGuardSequence(void)
{
    GuardRtc rtc = {0xDEADBEEFu, CAMERA_WAKE_GUARD_REBOOT_MAGIC, CAMERA_WAKE_GUARD_REBOOT_CHECK, 0, 0,
                    0xDEADBEEFu, 0xDEADBEEFu}; // random RTC
    EXPECT(bootWith(rtc, BOOT_POWER_ON) == CAMERA_WAKE_GUARD_BOOT_NORMAL);   // stale flag ignored at power-on
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_NORMAL);   // and cleared then
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_NORMAL);      // count 1
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);    // count 2
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION); // /reboot in fallback: no new 24 h
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION); // OTA in probation: still probation
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);    // a wake failure in probation: back
    EXPECT(rtc.reboots == 3);
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION); // flag of the last boot not reused
    writeCount(rtc, 0); // probation period done (FlowRoundDone())
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_NORMAL);      // count 1 again
    EXPECT(bootWith(rtc, BOOT_POWER_ON) == CAMERA_WAKE_GUARD_BOOT_NORMAL);   // power-on clears the count
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_NORMAL);      // count 1, not 2
}

// Backstop: crashes the wake marker did not see (or unrelated ones) with the count at the limit must not loop in
// probation
static void testGuardCrashSequence(void)
{
    GuardRtc rtc = {0, 0, 0, 0, 0, 0, 0};
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_NORMAL);    // count 1
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);  // count 2
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION); // config save: probation
    // Probation turns the idle power-down on; the board crashes (marker not set): back to fallback, every time
    for (int i = 0; i < 5; i++)
    {
        EXPECT(bootWith(rtc, BOOT_CRASH) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);
    }
    EXPECT(rtc.reboots == 2); // a crash does not raise the count
    // Below the count a crash is an ordinary boot
    writeCount(rtc, 0);
    EXPECT(bootWith(rtc, BOOT_CRASH) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    writeCount(rtc, 1);
    EXPECT(bootWith(rtc, BOOT_CRASH) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
}

// Wakes that fail by crashing the board raise the count (wake-in-progress marker)
static void testWakeCrashSequence(void)
{
    GuardRtc rtc = {0, 0, 0, 0, 0, 0, 0};
    EXPECT(bootWith(rtc, BOOT_WAKE_CRASH) == CAMERA_WAKE_GUARD_BOOT_NORMAL); // count 0 -> 1
    EXPECT(rtc.reboots == 1);
    EXPECT(bootWith(rtc, BOOT_WAKE_CRASH) == CAMERA_WAKE_GUARD_BOOT_FALLBACK); // count 1 -> 2
    EXPECT(rtc.reboots == 2);
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION); // marker of the last boot not reused
    EXPECT(rtc.reboots == 2);
    EXPECT(bootWith(rtc, BOOT_WAKE_CRASH) == CAMERA_WAKE_GUARD_BOOT_FALLBACK); // a wake crash in probation: back
    EXPECT(rtc.reboots == 3);

    // A guard reboot and a wake crash count together
    rtc = {0, 0, 0, 0, 0, 0, 0};
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_NORMAL);      // count 1
    EXPECT(bootWith(rtc, BOOT_WAKE_CRASH) == CAMERA_WAKE_GUARD_BOOT_FALLBACK); // count 2
    rtc = {0, 0, 0, 0, 0, 0, 0};
    EXPECT(bootWith(rtc, BOOT_WAKE_CRASH) == CAMERA_WAKE_GUARD_BOOT_NORMAL); // count 1
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);    // count 2

    // A planned reboot during a wake (even a panic while it shuts down): not counted
    rtc = {0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 3; i++)
    {
        EXPECT(bootWith(rtc, BOOT_WAKE_PLANNED) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    }
    EXPECT(rtc.reboots == 0);
    writeCount(rtc, 1);
    EXPECT(bootWith(rtc, BOOT_WAKE_PLANNED) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(rtc.reboots == 1);

    // A crash outside a wake: not counted
    rtc = {0, 0, 0, 0, 0, 0, 0};
    EXPECT(bootWith(rtc, BOOT_CRASH) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(bootWith(rtc, BOOT_CRASH) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(rtc.reboots == 0);

    // Power-on with random RTC memory that happens to hold a valid marker: ignored, and cleared (a later crash
    // outside a wake does not count)
    rtc = {0xDEADBEEFu, 0, 0, CAMERA_WAKE_IN_PROGRESS_MAGIC, CAMERA_WAKE_IN_PROGRESS_CHECK, 0xDEADBEEFu, 0xDEADBEEFu};
    EXPECT(bootWith(rtc, BOOT_POWER_ON) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(rtc.reboots == 0);
    EXPECT(bootWith(rtc, BOOT_CRASH) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(rtc.reboots == 0);
}

int main(void)
{
    testIdleModeSetting();
    testXclkSetting();
    testSettleTime();
    testFlashWait();
    testFlashWaitParse();
    testOv2640();
    testOv16();
    testGuardPeriod();
    testGuardRebootFlag();
    testGuardBootMode();
    testGuardCrashReset();
    testGuardSequence();
    testGuardCrashSequence();
    testWakeCrashMarker();
    testWakeCrashSequence();
    testGuardStoredCount();
    testGuardBootDecision();
    testGuardSaturation();
    if (failures)
    {
        std::printf("%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("test_camera_wake_check: all passed\n");
    return EXIT_SUCCESS;
}
