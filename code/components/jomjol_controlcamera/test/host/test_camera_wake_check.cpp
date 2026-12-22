// Host tests of camera_wake_check.cpp (light wake check verdicts, reboot-loop guard recovery period, guard-reboot
// flag and boot mode)
#include "camera_wake_check.h"

#include <cstdio>
#include <cstdlib>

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

// The RTC state over a sequence of boots, as ClassControllCamera.cpp keeps it: count (cleared at power-on and
// after a recovery period), flag (set just before a guard reboot, read and cleared at every boot)
struct GuardRtc
{
    uint32_t reboots;
    uint32_t flagMagic;
    uint32_t flagCheck;
};

enum BootKind
{
    BOOT_POWER_ON,
    BOOT_GUARD,    // the flow's second wake failure in a row: count + 1, flag set, esp_restart()
    BOOT_ORDINARY, // config save, OTA, /reboot, panic: RTC memory kept, flag not set
};

static camera_wake_guard_boot_t bootWith(GuardRtc &rtc, BootKind kind)
{
    if (kind == BOOT_GUARD)
    {
        rtc.reboots++;
        rtc.flagMagic = CAMERA_WAKE_GUARD_REBOOT_MAGIC;
        rtc.flagCheck = CAMERA_WAKE_GUARD_REBOOT_CHECK;
    }
    bool flag;
    if (kind == BOOT_POWER_ON)
    {
        rtc.reboots = 0;
        flag = false;
    }
    else
    {
        flag = cameraWakeGuardRebootFlagValid(rtc.flagMagic, rtc.flagCheck);
    }
    rtc.flagMagic = 0; // consumed at every boot
    rtc.flagCheck = 0;
    return cameraWakeGuardBootMode(rtc.reboots, flag);
}

static void testGuardSequence(void)
{
    GuardRtc rtc = {0xDEADBEEFu, CAMERA_WAKE_GUARD_REBOOT_MAGIC, CAMERA_WAKE_GUARD_REBOOT_CHECK}; // random RTC
    EXPECT(bootWith(rtc, BOOT_POWER_ON) == CAMERA_WAKE_GUARD_BOOT_NORMAL);   // stale flag ignored at power-on
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_NORMAL);   // and cleared then
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_NORMAL);      // count 1
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);    // count 2
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION); // /reboot in fallback: no new 24 h
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION); // OTA in probation: still probation
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_FALLBACK);    // a wake failure in probation: back
    EXPECT(rtc.reboots == 3);
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_PROBATION); // flag of the last boot not reused
    rtc.reboots = 0; // probation period done (FlowRoundDone())
    EXPECT(bootWith(rtc, BOOT_ORDINARY) == CAMERA_WAKE_GUARD_BOOT_NORMAL);
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_NORMAL);      // count 1 again
    EXPECT(bootWith(rtc, BOOT_POWER_ON) == CAMERA_WAKE_GUARD_BOOT_NORMAL);   // power-on clears the count
    EXPECT(bootWith(rtc, BOOT_GUARD) == CAMERA_WAKE_GUARD_BOOT_NORMAL);      // count 1, not 2
}

int main(void)
{
    testOv2640();
    testOv16();
    testGuardPeriod();
    testGuardRebootFlag();
    testGuardBootMode();
    testGuardSequence();
    if (failures)
    {
        std::printf("%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("test_camera_wake_check: all passed\n");
    return EXIT_SUCCESS;
}
