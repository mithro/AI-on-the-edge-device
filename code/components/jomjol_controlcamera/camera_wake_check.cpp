#include "camera_wake_check.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

int cameraIdleModeFromString(const char *value)
{
    if (value == NULL)
    {
        return -1;
    }
    while (isspace((unsigned char)*value))
    {
        value++;
    }
    size_t len = strlen(value);
    while ((len > 0) && isspace((unsigned char)value[len - 1]))
    {
        len--;
    }
    char v[8];
    if ((len == 0) || (len >= sizeof(v)))
    {
        return -1;
    }
    for (size_t i = 0; i < len; i++)
    {
        v[i] = (char)tolower((unsigned char)value[i]);
    }
    v[len] = '\0';
    if ((strcmp(v, "off") == 0) || (strcmp(v, "false") == 0))
    {
        return CAMERA_IDLE_OFF;
    }
    if (strcmp(v, "light") == 0)
    {
        return CAMERA_IDLE_LIGHT;
    }
    if ((strcmp(v, "full") == 0) || (strcmp(v, "true") == 0) || (strcmp(v, "on") == 0))
    {
        return CAMERA_IDLE_FULL;
    }
    return -1;
}

const char *cameraIdleModeName(int mode)
{
    switch (mode)
    {
    case CAMERA_IDLE_OFF:
        return "off";
    case CAMERA_IDLE_LIGHT:
        return "light";
    default:
        return "full";
    }
}

bool cameraXclkMhzValid(long mhz)
{
    return (mhz == 8) || (mhz == 10) || (mhz == 20);
}

int cameraIdleModeInForce(int overrideMode, bool fallback, int configured)
{
    if (overrideMode >= 0)
    {
        return overrideMode;
    }
    return fallback ? CAMERA_IDLE_OFF : configured;
}

int cameraXclkMhzInForce(int overrideMhz, bool fallback, int configured)
{
    if (overrideMhz > 0)
    {
        return overrideMhz;
    }
    return fallback ? CAMERA_XCLK_MHZ_FALLBACK : configured;
}

int cameraWakeSettleMs(int xclkMhz, int overrideMs)
{
    if (overrideMs >= 0)
    {
        return (overrideMs > CAMERA_WAKE_SETTLE_MAX_OVERRIDE_MS) ? CAMERA_WAKE_SETTLE_MAX_OVERRIDE_MS : overrideMs;
    }
    const int mhz = (xclkMhz > 0) ? xclkMhz : CAMERA_WAKE_SETTLE_REF_MHZ;
    return CAMERA_WAKE_SETTLE_MS * CAMERA_WAKE_SETTLE_REF_MHZ / mhz;
}

int captureFlashDelayClampMs(int delayMs)
{
    return (delayMs > CAPTURE_FLASH_DELAY_MAX_MS) ? CAPTURE_FLASH_DELAY_MAX_MS : delayMs;
}

int waitBeforePictureClampS(long seconds)
{
    if (seconds < 0)
    {
        return 0;
    }
    return (seconds > WAIT_BEFORE_PICTURE_MAX_S) ? WAIT_BEFORE_PICTURE_MAX_S : (int)seconds;
}

int waitBeforePictureMs(long seconds)
{
    return waitBeforePictureClampS(seconds) * 1000;
}

int waitBeforePictureParseS(const char *text, int zeroValue, bool *clamped)
{
    if (clamped != NULL)
    {
        *clamped = false;
    }
    // As std::stoi() did ("2.5" gives 2), but strtol() saturates where std::stoi() would throw (no C++ exceptions
    // on the device: an abort)
    const long seconds = strtol((text != NULL) ? text : "", NULL, 10);
    if (seconds == 0)
    {
        return zeroValue;
    }
    const int stored = waitBeforePictureClampS(seconds);
    if ((clamped != NULL) && (stored != seconds))
    {
        *clamped = true;
    }
    return stored;
}

camera_wake_check_t ov2640LightWakeVerdict(int pid, int ver, int imageMode, uint16_t expectedPid, uint8_t expectedVer,
                                           bool jpeg)
{
    if ((pid < 0) || (ver < 0) || (pid != (int)expectedPid) || (ver != (int)expectedVer))
    {
        return CAMERA_WAKE_CHECK_ID_MISMATCH;
    }
    if (jpeg && ((imageMode < 0) || !(imageMode & OV2640_WAKE_IMAGE_MODE_JPEG_EN)))
    {
        return CAMERA_WAKE_CHECK_REGS_LOST;
    }
    return CAMERA_WAKE_CHECK_OK;
}

camera_wake_check_t ov16LightWakeVerdict(int idHigh, int idLow, uint16_t expectedPid)
{
    if ((idHigh < 0) || (idLow < 0) || (idHigh != ((expectedPid >> 8) & 0xFF)) || (idLow != (expectedPid & 0xFF)))
    {
        return CAMERA_WAKE_CHECK_ID_MISMATCH;
    }
    return CAMERA_WAKE_CHECK_OK;
}

bool cameraWakeGuardPeriodDone(uint32_t goodRounds, int64_t elapsedUs)
{
    return (goodRounds >= CAMERA_WAKE_GUARD_RECOVER_ROUNDS) || (elapsedUs >= CAMERA_WAKE_GUARD_RECOVER_US);
}

uint32_t cameraWakeGuardCheckValue(uint32_t reboots)
{
    return CAMERA_WAKE_GUARD_MAGIC ^ (reboots * 0x9E3779B1u) ^ 0x5A17C0DEu;
}

uint32_t cameraWakeGuardStoredCount(uint32_t magic, uint32_t reboots, uint32_t check)
{
    if ((magic != CAMERA_WAKE_GUARD_MAGIC) || (check != cameraWakeGuardCheckValue(reboots)) ||
        (reboots > CAMERA_WAKE_GUARD_COUNT_MAX))
    {
        return 0;
    }
    return reboots;
}

uint32_t cameraWakeGuardCountRaise(uint32_t count)
{
    return (count >= CAMERA_WAKE_GUARD_COUNT_MAX) ? CAMERA_WAKE_GUARD_COUNT_MAX : (count + 1);
}

bool cameraWakeGuardRebootFlagValid(uint32_t magic, uint32_t check)
{
    return (magic == CAMERA_WAKE_GUARD_REBOOT_MAGIC) && (check == CAMERA_WAKE_GUARD_REBOOT_CHECK);
}

bool cameraWakeGuardResetIsCrash(int resetReason)
{
    switch (resetReason)
    {
    case CAMERA_WAKE_RST_PANIC:
    case CAMERA_WAKE_RST_INT_WDT:
    case CAMERA_WAKE_RST_TASK_WDT:
    case CAMERA_WAKE_RST_WDT:
    case CAMERA_WAKE_RST_BROWNOUT:
        return true;
    default:
        return false;
    }
}

bool cameraWakeGuardCountsAsGuardReboot(bool guardFlag, bool plannedReboot, int resetReason)
{
    return guardFlag || (!plannedReboot && cameraWakeGuardResetIsCrash(resetReason));
}

bool cameraWakeInProgressMarkerValid(uint32_t magic, uint32_t check)
{
    return (magic == CAMERA_WAKE_IN_PROGRESS_MAGIC) && (check == CAMERA_WAKE_IN_PROGRESS_CHECK);
}

bool cameraWakeGuardCrashInWake(bool marker, bool plannedReboot, int resetReason)
{
    return marker && !plannedReboot && cameraWakeGuardResetIsCrash(resetReason);
}

camera_wake_guard_boot_t cameraWakeGuardBootMode(uint32_t reboots, bool guardReboot)
{
    if (reboots < CAMERA_WAKE_GUARD_REBOOTS)
    {
        return CAMERA_WAKE_GUARD_BOOT_NORMAL;
    }
    return guardReboot ? CAMERA_WAKE_GUARD_BOOT_FALLBACK : CAMERA_WAKE_GUARD_BOOT_PROBATION;
}

camera_wake_guard_boot_state_t cameraWakeGuardBoot(uint32_t count, bool flagValid, bool markerValid, bool planned,
                                                   int resetReason)
{
    camera_wake_guard_boot_state_t st = {0, false, false, false, CAMERA_WAKE_GUARD_BOOT_NORMAL};
    if (resetReason == CAMERA_WAKE_RST_POWERON)
    {
        return st; // RTC memory not kept over a power-on: start from 0
    }
    // Defensive only: the firmware passes cameraWakeGuardStoredCount(), which is never above the limit
    st.count = (count > CAMERA_WAKE_GUARD_COUNT_MAX) ? CAMERA_WAKE_GUARD_COUNT_MAX : count;
    st.guardReboot = flagValid;
    st.crashReset = cameraWakeGuardCountsAsGuardReboot(false, planned, resetReason);
    st.wakeCrash = cameraWakeGuardCrashInWake(markerValid, planned, resetReason);
    if (st.wakeCrash)
    {
        st.count = cameraWakeGuardCountRaise(st.count);
    }
    st.mode = cameraWakeGuardBootMode(st.count, st.guardReboot || st.crashReset);
    return st;
}
