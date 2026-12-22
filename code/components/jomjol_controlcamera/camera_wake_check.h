#ifndef CAMERA_WAKE_CHECK_H
#define CAMERA_WAKE_CHECK_H

// Pure decisions of the camera idle power-down (no ESP-IDF; host tests in test/host):
// - the light wake check: does the sensor still answer with its ID and keep its registers?
// - the reboot-loop guard: when does a boot in fallback (camera always on) turn the idle mode back on?

#include <stdint.h>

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

#endif // CAMERA_WAKE_CHECK_H
