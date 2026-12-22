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
