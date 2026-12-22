// Host tests of camera_wake_check.cpp (light wake check verdicts, reboot-loop guard recovery period)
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

int main(void)
{
    testOv2640();
    testOv16();
    testGuardPeriod();
    if (failures)
    {
        std::printf("%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("test_camera_wake_check: all passed\n");
    return EXIT_SUCCESS;
}
