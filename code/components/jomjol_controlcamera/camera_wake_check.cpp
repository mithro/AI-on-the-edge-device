#include "camera_wake_check.h"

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
