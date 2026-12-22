#include <iostream>
#include <string>
#include <vector>
#include <regex>
#include <cstdlib>

#include "ClassFlowTakeImage.h"
#include "Helper.h"
#include "ClassLogFile.h"

#include "CImageBasis.h"
#include "ClassControllCamera.h"
#include "MainFlowControl.h"

#include "esp_wifi.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "../../include/defines.h"
#include "psram.h"

#include <time.h>

// #define DEBUG_DETAIL_ON
// #define WIFITURNOFF

static const char *TAG = "TAKEIMAGE";

int WaitBeforePictureFromText(const std::string &text, int zeroValue, const char *source)
{
    bool clamped = false;
    const int stored = waitBeforePictureParseS(text.c_str(), zeroValue, &clamped); // camera_wake_check.cpp
    if (clamped)
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string(source) + ": WaitBeforeTakingPicture = " + text +
                                                    " s is outside 0 .. " + std::to_string(WAIT_BEFORE_PICTURE_MAX_S) +
                                                    " s (the flash wait holds the camera lock), using " +
                                                    std::to_string(stored) + " s");
    }
    return stored;
}

void ClassFlowTakeImage::takePictureWithFlash(int flash_duration)
{
    if (rawImage == NULL)
    {
        captureSkipped = true;
        Camera.FlowCaptureFailed(); // not a round with an image (FlowRoundDone())
        return;
    }

    // In case the image was flipped (ClassFlowAlignment swaps width and height), it is reset here to the size its
    // buffer was allocated with (ReadParameter()). Not to CCstatus: the camera's resolution may have changed since
    // (without a reboot) and a larger size would overflow the buffer. A new size is not reallocated here either: the
    // alignment's tmpImage (shared PSRAM region) and the other images are sized at start. The capture then gets a
    // picture of another size and gives no picture (round skipped) until the next reboot. A lasting "no picture"
    // state: one ERROR line (visible at the default LogLevel 1) until the sizes match again.
    if ((CCstatus.ImageWidth != rawImageWidth) || (CCstatus.ImageHeight != rawImageHeight))
    {
        if (!rawSizeChangeLogged)
        {
            rawSizeChangeLogged = true;
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Camera picture size " + std::to_string(CCstatus.ImageWidth) + "x" +
                                                        std::to_string(CCstatus.ImageHeight) +
                                                        " differs from the raw image allocated at start (" +
                                                        std::to_string(rawImageWidth) + "x" +
                                                        std::to_string(rawImageHeight) +
                                                        "): no camera image (rounds skipped) until a reboot, which "
                                                        "takes the new size (logged once)");
        }
    }
    else
    {
        rawSizeChangeLogged = false;
    }
    rawImage->width = rawImageWidth;
    rawImage->height = rawImageHeight;

    ESP_LOGD(TAG, "flash_duration: %d", flash_duration);

    // Anything but ESP_OK: no picture in rawImage (wake failed once, camera off or busy, a picture of another size,
    // no buffer, ...): the rest of the round is skipped (ClassFlowControll::doFlow(), CaptureSkipped())
    const esp_err_t result = Camera.CaptureToBasisImage(rawImage, flash_duration);
    captureSkipped = (result != ESP_OK);
    if (captureSkipped)
    {
        blankRawImage();
    }

    time(&TimeImageTaken);
    localtime(&TimeImageTaken);

    // SaveAllFiles no longer writes raw.jpg to the card: every round here is an automatic one
    // (single steps from the setup pages do not run this step), and /img_tmp/raw.jpg is served
    // from the camera, not from a file (STORAGE_DESIGN.md "img_tmp").
}

void ClassFlowTakeImage::blankRawImage(void)
{
    // rawImage is the alignment's ImageBasis (served as /img_tmp/alg.jpg): after a skipped round it would still hold
    // the last round's aligned (possibly flipped) image, so it is blanked at the size its buffer was allocated with
    // (stock blanked it before every capture). A round with a picture overwrites all of it (no blanking needed), so
    // during a capture /img_tmp/alg.jpg still shows the previous round's image; black only after a skipped one. Only
    // a buffer that holds the size (no buffer: nothing to blank). An /img_tmp/alg.jpg served meanwhile may show it half
    // blanked: the same race as the round's own decode into rawImage (left as it is)
    if (rawImage == NULL)
    {
        return;
    }
    rawImage->width = rawImageWidth;
    rawImage->height = rawImageHeight;
    if ((rawImage->rgb_image != NULL) &&
        ((int64_t)rawImage->width * rawImage->height * rawImage->channels <= (int64_t)rawImage->getMemsize()))
    {
        rawImage->EmptyImage();
    }
}

void ClassFlowTakeImage::SetInitialParameter(void)
{
    TimeImageTaken = 0;
    rawImage = NULL;
    disabled = false;
}

// auslesen der Kameraeinstellungen aus der config.ini
// wird beim Start aufgerufen
bool ClassFlowTakeImage::ReadParameter(FILE *pfile, string &aktparamgraph)
{
    Camera.getSensorDatenToCCstatus(); // Kamera >>> CCstatus

    std::vector<string> splitted;

    aktparamgraph = trim(aktparamgraph);

    if (aktparamgraph.size() == 0)
    {
        if (!this->GetNextParagraph(pfile, aktparamgraph))
        {
            return false;
        }
    }

    if (aktparamgraph.compare("[TakeImage]") != 0)
    {
        // Paragraph does not fit TakeImage
        return false;
    }

    // Defaults when the line is missing (also on a config reload that removed it)
    // Demo mode only with a Demo line that enables it and demo files that could be read (useDemoMode(true) sets it;
    // useDemoMode() is the only writer of CCstatus.DemoMode, under the camera lock)
    Camera.useDemoMode(false);
    int cameraPowerDownIdle = CAMERA_IDLE_DEFAULT;
    int camXclkMHz = CAMERA_XCLK_MHZ_DEFAULT;

    while (this->getNextLine(pfile, &aktparamgraph) && !this->isNewParagraph(aktparamgraph))
    {
        splitted = ZerlegeZeile(aktparamgraph);

        if ((toUpper(splitted[0]) == "RAWIMAGESLOCATION") && (splitted.size() > 1))
        {
            // Raw images go to the "raw" image ring on card partition 3; the location only
            // names them in the image index (e.g. "source/raw_20261221-083000.jpg").
            SetImagesLocation(splitted[1]);
            isLogImage = true;
        }

        else if ((toUpper(splitted[0]) == "RAWIMAGESRETENTION") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                this->imagesRetention = std::stod(splitted[1]);
                NoteRetentionIgnored("RawImagesRetention", this->imagesRetention);
            }          
        }

        else if ((toUpper(splitted[0]) == "SAVEALLFILES") && (splitted.size() > 1))
        {
            CCstatus.SaveAllFiles = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "WAITBEFORETAKINGPICTURE") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                // 0: 2 s (as stock); capped at 10 s here, once (one ERROR), so the capture's own cap stays quiet
                CCstatus.WaitBeforePicture = WaitBeforePictureFromText(splitted[1], 2, "config.ini [TakeImage]");
            }
        }

        else if ((toUpper(splitted[0]) == "CAMGAINCEILING") && (splitted.size() > 1))
        {
            std::string _ImageGainceiling = toUpper(splitted[1]);

            if (isStringNumeric(_ImageGainceiling))
            {
                int _ImageGainceiling_ = std::stoi(_ImageGainceiling);
                switch (_ImageGainceiling_)
                {
                case 1:
                    CCstatus.ImageGainceiling = GAINCEILING_4X;
                    break;
                case 2:
                    CCstatus.ImageGainceiling = GAINCEILING_8X;
                    break;
                case 3:
                    CCstatus.ImageGainceiling = GAINCEILING_16X;
                    break;
                case 4:
                    CCstatus.ImageGainceiling = GAINCEILING_32X;
                    break;
                case 5:
                    CCstatus.ImageGainceiling = GAINCEILING_64X;
                    break;
                case 6:
                    CCstatus.ImageGainceiling = GAINCEILING_128X;
                    break;
                default:
                    CCstatus.ImageGainceiling = GAINCEILING_2X;
                }
            }
            else
            {
                if (_ImageGainceiling == "X4")
                {
                    CCstatus.ImageGainceiling = GAINCEILING_4X;
                }
                else if (_ImageGainceiling == "X8")
                {
                    CCstatus.ImageGainceiling = GAINCEILING_8X;
                }
                else if (_ImageGainceiling == "X16")
                {
                    CCstatus.ImageGainceiling = GAINCEILING_16X;
                }
                else if (_ImageGainceiling == "X32")
                {
                    CCstatus.ImageGainceiling = GAINCEILING_32X;
                }
                else if (_ImageGainceiling == "X64")
                {
                    CCstatus.ImageGainceiling = GAINCEILING_64X;
                }
                else if (_ImageGainceiling == "X128")
                {
                    CCstatus.ImageGainceiling = GAINCEILING_128X;
                }
                else
                {
                    CCstatus.ImageGainceiling = GAINCEILING_2X;
                }
            }
        }

        else if ((toUpper(splitted[0]) == "CAMQUALITY") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageQuality = std::stoi(splitted[1]);
                CCstatus.ImageQuality = clipInt(_ImageQuality, 63, 6);
            }
        }

        else if ((toUpper(splitted[0]) == "CAMBRIGHTNESS") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageBrightness = std::stoi(splitted[1]);
                CCstatus.ImageBrightness = clipInt(_ImageBrightness, 2, -2);
            }
        }

        else if ((toUpper(splitted[0]) == "CAMCONTRAST") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageContrast = std::stoi(splitted[1]);
                CCstatus.ImageContrast = clipInt(_ImageContrast, 2, -2);
            }
        }

        else if ((toUpper(splitted[0]) == "CAMSATURATION") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageSaturation = std::stoi(splitted[1]);
                CCstatus.ImageSaturation = clipInt(_ImageSaturation, 2, -2);
            }
        }

        else if ((toUpper(splitted[0]) == "CAMSHARPNESS") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageSharpness = std::stoi(splitted[1]);
                if (CCstatus.CamSensor_id == OV2640_PID)
                {
                    CCstatus.ImageSharpness = clipInt(_ImageSharpness, 2, -2);
                }
                else
                {
                    CCstatus.ImageSharpness = clipInt(_ImageSharpness, 3, -3);
                }
            }
        }

        else if ((toUpper(splitted[0]) == "CAMAUTOSHARPNESS") && (splitted.size() > 1))
        {
            CCstatus.ImageAutoSharpness = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMSPECIALEFFECT") && (splitted.size() > 1))
        {
            std::string _ImageSpecialEffect = toUpper(splitted[1]);

            if (isStringNumeric(_ImageSpecialEffect))
            {
                int _ImageSpecialEffect_ = std::stoi(_ImageSpecialEffect);
                CCstatus.ImageSpecialEffect = clipInt(_ImageSpecialEffect_, 6, 0);
            }
            else
            {
                if (_ImageSpecialEffect == "NEGATIVE")
                {
                    CCstatus.ImageSpecialEffect = 1;
                }
                else if (_ImageSpecialEffect == "GRAYSCALE")
                {
                    CCstatus.ImageSpecialEffect = 2;
                }
                else if (_ImageSpecialEffect == "RED")
                {
                    CCstatus.ImageSpecialEffect = 3;
                }
                else if (_ImageSpecialEffect == "GREEN")
                {
                    CCstatus.ImageSpecialEffect = 4;
                }
                else if (_ImageSpecialEffect == "BLUE")
                {
                    CCstatus.ImageSpecialEffect = 5;
                }
                else if (_ImageSpecialEffect == "RETRO")
                {
                    CCstatus.ImageSpecialEffect = 6;
                }
                else
                {
                    CCstatus.ImageSpecialEffect = 0;
                }
            }
        }

        else if ((toUpper(splitted[0]) == "CAMWBMODE") && (splitted.size() > 1))
        {
            std::string _ImageWbMode = toUpper(splitted[1]);

            if (isStringNumeric(_ImageWbMode))
            {
                int _ImageWbMode_ = std::stoi(_ImageWbMode);
                CCstatus.ImageWbMode = clipInt(_ImageWbMode_, 4, 0);
            }
            else
            {
                if (_ImageWbMode == "SUNNY")
                {
                    CCstatus.ImageWbMode = 1;
                }
                else if (_ImageWbMode == "CLOUDY")
                {
                    CCstatus.ImageWbMode = 2;
                }
                else if (_ImageWbMode == "OFFICE")
                {
                    CCstatus.ImageWbMode = 3;
                }
                else if (_ImageWbMode == "HOME")
                {
                    CCstatus.ImageWbMode = 4;
                }
                else
                {
                    CCstatus.ImageWbMode = 0;
                }
            }
        }

        else if ((toUpper(splitted[0]) == "CAMAWB") && (splitted.size() > 1))
        {
            CCstatus.ImageAwb = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMAWBGAIN") && (splitted.size() > 1))
        {
            CCstatus.ImageAwbGain = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMAEC") && (splitted.size() > 1))
        {
            CCstatus.ImageAec = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMAEC2") && (splitted.size() > 1))
        {
            CCstatus.ImageAec2 = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMAELEVEL") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageAeLevel = std::stoi(splitted[1]);
                if (CCstatus.CamSensor_id == OV2640_PID)
                {
                    CCstatus.ImageAeLevel = clipInt(_ImageAeLevel, 2, -2);
                }
                else
                {
                    CCstatus.ImageAeLevel = clipInt(_ImageAeLevel, 5, -5);
                }
            }
        }

        else if ((toUpper(splitted[0]) == "CAMAECVALUE") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageAecValue = std::stoi(splitted[1]);
                CCstatus.ImageAecValue = clipInt(_ImageAecValue, 1200, 0);
            }
        }

        else if ((toUpper(splitted[0]) == "CAMAGC") && (splitted.size() > 1))
        {
            CCstatus.ImageAgc = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMAGCGAIN") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageAgcGain = std::stoi(splitted[1]);
                CCstatus.ImageAgcGain = clipInt(_ImageAgcGain, 30, 0);
            }
        }

        else if ((toUpper(splitted[0]) == "CAMBPC") && (splitted.size() > 1))
        {
            CCstatus.ImageBpc = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMWPC") && (splitted.size() > 1))
        {
            CCstatus.ImageWpc = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMRAWGMA") && (splitted.size() > 1))
        {
            CCstatus.ImageRawGma = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMLENC") && (splitted.size() > 1))
        {
            CCstatus.ImageLenc = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMHMIRROR") && (splitted.size() > 1))
        {
            CCstatus.ImageHmirror = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMVFLIP") && (splitted.size() > 1))
        {
            CCstatus.ImageVflip = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMDCW") && (splitted.size() > 1))
        {
            CCstatus.ImageDcw = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMDENOISE") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageDenoiseLevel = std::stoi(splitted[1]);
                if (CCstatus.CamSensor_id == OV2640_PID)
                {
                    CCstatus.ImageDenoiseLevel = 0;
                }
                else
                {
                    CCstatus.ImageDenoiseLevel = clipInt(_ImageDenoiseLevel, 8, 0);
                }
            }
        }

        else if ((toUpper(splitted[0]) == "CAMZOOM") && (splitted.size() > 1))
        {
            CCstatus.ImageZoomEnabled = alphanumericToBoolean(splitted[1]);
        }

        else if ((toUpper(splitted[0]) == "CAMZOOMOFFSETX") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageZoomOffsetX = std::stoi(splitted[1]);
                if (CCstatus.CamSensor_id == OV2640_PID)
                {
                    CCstatus.ImageZoomOffsetX = clipInt(_ImageZoomOffsetX, 480, -480);
                }
                else if (CCstatus.CamSensor_id == OV3660_PID)
                {
                    CCstatus.ImageZoomOffsetX = clipInt(_ImageZoomOffsetX, 704, -704);
                }
                else if (CCstatus.CamSensor_id == OV5640_PID)
                {
                    CCstatus.ImageZoomOffsetX = clipInt(_ImageZoomOffsetX, 960, -960);
                }
            }
        }

        else if ((toUpper(splitted[0]) == "CAMZOOMOFFSETY") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageZoomOffsetY = std::stoi(splitted[1]);
                if (CCstatus.CamSensor_id == OV2640_PID)
                {
                    CCstatus.ImageZoomOffsetY = clipInt(_ImageZoomOffsetY, 360, -360);
                }
                else if (CCstatus.CamSensor_id == OV3660_PID)
                {
                    CCstatus.ImageZoomOffsetY = clipInt(_ImageZoomOffsetY, 528, -528);
                }
                else if (CCstatus.CamSensor_id == OV5640_PID)
                {
                    CCstatus.ImageZoomOffsetY = clipInt(_ImageZoomOffsetY, 720, -720);
                }
            }
        }

        else if ((toUpper(splitted[0]) == "CAMZOOMSIZE") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int _ImageZoomSize = std::stoi(splitted[1]);
                if (CCstatus.CamSensor_id == OV2640_PID)
                {
                    CCstatus.ImageZoomSize = clipInt(_ImageZoomSize, 29, 0);
                }
                else if (CCstatus.CamSensor_id == OV3660_PID)
                {
                    CCstatus.ImageZoomSize = clipInt(_ImageZoomSize, 43, 0);
                }
                else if (CCstatus.CamSensor_id == OV5640_PID)
                {
                    CCstatus.ImageZoomSize = clipInt(_ImageZoomSize, 59, 0);
                }
            }
        }

        else if ((toUpper(splitted[0]) == "LEDINTENSITY") && (splitted.size() > 1))
        {
            if (isStringNumeric(splitted[1]))
            {
                int ledintensity = std::stoi(splitted[1]);
                CCstatus.ImageLedIntensity = Camera.SetLEDIntensity(ledintensity);
            }
        }

        else if ((toUpper(splitted[0]) == "CAMERAPOWERDOWNIDLE") && (splitted.size() > 1))
        {
            const int mode = cameraIdleModeParse(splitted[1]); // off|light|full; true / on = full, false = off (older files)
            if (mode >= 0)
            {
                cameraPowerDownIdle = mode;
            }
            else
            {
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, "CameraPowerDownIdle = " + splitted[1] +
                                                           " not supported (off, light or full), using " +
                                                           cameraIdleModeName(CAMERA_IDLE_DEFAULT));
            }
        }

        else if ((toUpper(splitted[0]) == "CAMXCLKFREQ") && (splitted.size() > 1))
        {
            char *end = NULL;
            const long mhz = strtol(splitted[1].c_str(), &end, 10);
            if ((end != splitted[1].c_str()) && (*end == '\0') && cameraXclkMhzValid(mhz))
            {
                camXclkMHz = (int)mhz;
            }
            else
            {
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, "CamXclkFreq = " + splitted[1] + " not supported (8, 10 or 20 MHz), using " +
                                                           std::to_string(CAMERA_XCLK_MHZ_DEFAULT));
            }
        }

        else if ((toUpper(splitted[0]) == "DEMO") && (splitted.size() > 1))
        {
            // useDemoMode() clears DemoMode and sets it only when the demo files were read (list not empty, buffer
            // there): demo mode that could not start runs with the camera instead of reading from an empty list
            Camera.useDemoMode(alphanumericToBoolean(splitted[1]));
        }
    }

    Camera.SetIdlePowerDownConfig(cameraPowerDownIdle);
    Camera.SetXclkMHz(camXclkMHz, false); // a running camera at another clock is re-initialised now

    Camera.setSensorDatenFromCCstatus(); // CCstatus >>> Kamera
    Camera.SetQualityZoomSize(CCstatus.ImageQuality, CCstatus.ImageFrameSize, CCstatus.ImageZoomEnabled, CCstatus.ImageZoomOffsetX, CCstatus.ImageZoomOffsetY, CCstatus.ImageZoomSize, CCstatus.ImageVflip);

    // Idle power-down (CameraPowerDownIdle) until the first capture: setSensorDatenFromCCstatus() woke the camera
    Camera.IdlePowerDown();

    rawImage = new CImageBasis("rawImage");
    rawImage->CreateEmptyImage(CCstatus.ImageWidth, CCstatus.ImageHeight, 3);
    rawImageWidth = CCstatus.ImageWidth; // the size the buffer holds (takePictureWithFlash())
    rawImageHeight = CCstatus.ImageHeight;
    rawSizeChangeLogged = false;

    return true;
}

ClassFlowTakeImage::ClassFlowTakeImage(std::vector<ClassFlow *> *lfc) : ClassFlowImage(lfc, TAG)
{
    imagesKind = "raw";
    imagesLocation = "source";
    imagesRetention = 5;
    SetInitialParameter();
}

string ClassFlowTakeImage::getHTMLSingleStep(string host)
{
    string result;
    result = "Raw Image: <br>\n<img src=\"" + host + "/img_tmp/raw.jpg\">\n";
    return result;
}

// A round skipped before its capture for want of the shared PSRAM region (skipRoundWithoutCapture()): logged at the
// start of a streak of such rounds (or when the reason changes) and then at most once per hour while it lasts (each
// such round is also counted by ClassFlowControll::doFlow(), whose status names the reason); the rounds in between
// are counted in the next line
static const int64_t SHARED_REGION_SKIP_LOG_INTERVAL_US = 60LL * 60 * 1000 * 1000;
// The region in use for this many rounds in a row: one ERROR naming the holder (the first skip is a WARN: a /editflow
// cutref or setup page test overlapping a round is normal; a claim that is never given back is not)
static const int SHARED_IN_USE_ERROR_ROUNDS = 3;
// ... and for this long (from the first of those rounds), with more than SHARED_IN_USE_ERROR_ROUNDS rounds in a row
// (both): ERROR and a reboot (doReboot(), after the round's status),
// the only way to get a claim back that is never given back (e.g. a step that failed between its claim and its
// release). A planned reboot (MarkPlannedReboot() in task_reboot): not a camera wake failure, so the camera's wake
// reboot guard (count, fallback) does not count it (CheckWakeRebootGuard(): in fallback or probation it boots into
// probation, otherwise normally). The other reasons (region not reserved at boot, picture too large) are lasting
// states that a reboot does not change: no reboot for them.
static const int64_t SHARED_IN_USE_REBOOT_US = 60LL * 60 * 1000 * 1000;

void ClassFlowTakeImage::skipRoundWithoutCapture(esp_log_level_t level, const std::string &why,
                                                 const std::string &status, bool blank)
{
    const int64_t now_us = esp_timer_get_time();
    if ((sharedSkipLastLogUs == 0) || (why != sharedSkipLastWhy) ||
        ((now_us - sharedSkipLastLogUs) >= SHARED_REGION_SKIP_LOG_INTERVAL_US))
    {
        std::string msg = "Round skipped before the capture: " + why;
        if (sharedSkipSuppressed > 0)
        {
            if (why != sharedSkipLastWhy)
            {
                // The rounds counted since the last line were skipped for the previous reason: named with the count
                msg += " (before it, " + std::to_string(sharedSkipSuppressed) + " more rounds skipped since the last "
                       "such message: " + sharedSkipLastWhy + ")";
            }
            else
            {
                msg += " (" + std::to_string(sharedSkipSuppressed) + " more rounds skipped since the last such message)";
            }
        }
        msg += "; logged at most once per hour while it lasts";
        LogFile.WriteToFile(level, TAG, msg);
        sharedSkipLastLogUs = (now_us != 0) ? now_us : 1;
        sharedSkipLastWhy = why;
        sharedSkipSuppressed = 0;
    }
    else
    {
        sharedSkipSuppressed++;
    }
    if (blank)
    {
        blankRawImage(); // as after a capture without a picture (takePictureWithFlash())
    }
    skippedStatus = status;
    captureSkipped = true;
    Camera.FlowCaptureFailed(); // not a round with an image (FlowRoundDone()); flow task only, as doFlow()
}

void ClassFlowTakeImage::endSharedInUseStreak(void)
{
    sharedInUseRounds = 0;
    sharedInUseSinceUs = 0;
    sharedInUseErrorLogged = false;
}

// wird bei jeder Auswertrunde aufgerufen. Flow task only (ClassFlowControll::doFlow()): the setup pages' single step
// "[TakeImage]" (test_take) does not run it (ClassFlowControll::doSingleStep()), so the members it writes (the skip
// state, captureSkipped, Camera.FlowCaptureFailed()) are never touched from an httpd handler
bool ClassFlowTakeImage::doFlow(string zwtime)
{
    skippedStatus.clear();
    sharedInUseRebootDue = false;

    // The picture is decoded into the shared PSRAM region, claimed for this step. Without the claim (in use, e.g. by a
    // /editflow cutref, or not reserved at boot) the round is skipped (no capture): decoding into the PSRAM heap
    // instead would need about as much again, and a failed decode reboots (CaptureToBasisImage())
    std::string sharedUser;
    if (!psram_init_shared_memory_for_take_image_step(&sharedUser))
    {
        if (sharedUser.empty())
        {
            endSharedInUseStreak();
            skipRoundWithoutCapture(ESP_LOG_ERROR, "the shared PSRAM region was not reserved at boot",
                                    FLOW_STATUS_NO_CAMERA_IMAGE_PREFIX "shared PSRAM not reserved)", true);
            return true; // CaptureSkipped(): ClassFlowControll::doFlow() ends the round
        }

        // In use (sharedUser names the holder, e.g. "TakeImage (cutref)" or "Aligning (test_align)": internal names,
        // no paths). A setup page's alignment test works on rawImage itself (its ImageBasis) while it holds the
        // region: rawImage is left alone then (blanking it under the test would spoil the test's result); any other
        // holder does not use rawImage (a test or cutref only runs while the flow is idle, so none starts during this
        // round either)
        const int64_t now_us = esp_timer_get_time();
        if (sharedInUseRounds++ == 0)
        {
            sharedInUseSinceUs = (now_us != 0) ? now_us : 1;
        }
        if ((sharedInUseRounds > SHARED_IN_USE_ERROR_ROUNDS) && !sharedInUseErrorLogged)
        {
            sharedInUseErrorLogged = true;
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "No camera image for " + std::to_string(sharedInUseRounds) +
                                                        " rounds in a row: the shared PSRAM region is in use for '" +
                                                        sharedUser + "' (a claim not given back?); the device "
                                                        "reboots if it lasts one hour (logged once per streak)");
        }
        skipRoundWithoutCapture(ESP_LOG_WARN, "the shared PSRAM region is in use for '" + sharedUser + "'",
                                FLOW_STATUS_NO_CAMERA_IMAGE_PREFIX "shared PSRAM in use for " + sharedUser + ")",
                                sharedUser != PSRAM_SETUP_ALIGNMENT_HOLDER);
        if ((sharedInUseRounds > SHARED_IN_USE_ERROR_ROUNDS) &&
            ((now_us - sharedInUseSinceUs) >= SHARED_IN_USE_REBOOT_US))
        {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "The shared PSRAM region has been in use for '" + sharedUser +
                                                        "' for one hour (" + std::to_string(sharedInUseRounds) +
                                                        " rounds in a row without a camera image): reboot");
            sharedInUseRebootDue = true; // ClassFlowControll::doFlow() reboots after this round's status
        }
        return true;
    }
    endSharedInUseStreak();

    // The region holds this round's picture twice, one after the other: its JPEG decode by stb (under this claim:
    // coefficient planes and the RGB output, about w * h * 6 bytes) and then the alignment's working copy (tmpImage,
    // w * h * 3). A picture whose decode does not fit (an ImageSize of SVGA and up; VGA needs 1843502 of the region's
    // 2182348 bytes) is skipped here, before the capture: its decode would fail, and a failed decode reboots
    // (CaptureToBasisImage(); a reboot loop, the size is the same after it). The size checked is the one rawImage
    // was allocated with: a picture of another size (the camera's size changed without a reboot) is refused after
    // its decode anyway (CaptureToBasisImage()), and if that decode does not fit, the reboot takes the new size
    const uint64_t needBytes = psram_take_image_region_bytes(rawImageWidth, rawImageHeight);
    const size_t regionBytes = psram_shared_region_size();
    if (needBytes > (uint64_t)regionBytes)
    {
        blankRawImage(); // under the claim: no setup page test can hold rawImage meanwhile
        psram_deinit_shared_memory_for_take_image_step();
        skipRoundWithoutCapture(ESP_LOG_ERROR, "the picture (" + std::to_string(rawImageWidth) + "x" +
                                                   std::to_string(rawImageHeight) + ") needs " +
                                                   std::to_string(needBytes) + " bytes of the shared PSRAM region "
                                                   "for its decode, which holds " + std::to_string(regionBytes) +
                                                   " bytes; choose a smaller ImageSize (VGA and below fit)",
                                FLOW_STATUS_NO_CAMERA_IMAGE_PREFIX "picture too large for the shared PSRAM)", false);
        return true;
    }
    sharedSkipLastLogUs = 0; // the region is usable again: a new streak is logged at once
    sharedSkipLastWhy.clear();
    sharedSkipSuppressed = 0;

    // Seconds to ms without int overflow, capped (WaitBeforeTakingPicture is capped where it is read already)
    int flash_duration = waitBeforePictureMs(CCstatus.WaitBeforePicture);

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("ClassFlowTakeImage::doFlow - Before takePictureWithFlash");
#endif

#ifdef WIFITURNOFF
    esp_wifi_stop(); // to save power usage and
#endif

    // wenn die Kameraeinstellungen durch Erstellen eines neuen Referenzbildes verändert wurden, müssen sie neu gesetzt werden
    if (CFstatus.changedCameraSettings)
    {
        Camera.setSensorDatenFromCCstatus(); // CCstatus >>> Kamera
        Camera.SetQualityZoomSize(CCstatus.ImageQuality, CCstatus.ImageFrameSize, CCstatus.ImageZoomEnabled, CCstatus.ImageZoomOffsetX, CCstatus.ImageZoomOffsetY, CCstatus.ImageZoomSize, CCstatus.ImageVflip);
        Camera.LedIntensity = CCstatus.ImageLedIntensity;
        CFstatus.changedCameraSettings = false;
    }

    takePictureWithFlash(flash_duration);

#ifdef WIFITURNOFF
    esp_wifi_start();
#endif

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("ClassFlowTakeImage::doFlow - After takePictureWithFlash");
#endif

    if (!captureSkipped)
    {
        LogImage("raw", NULL, NULL, zwtime, rawImage);   // "raw" image ring (no folders, no deletion)
    }

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("ClassFlowTakeImage::doFlow - After LogImage");
#endif

    psram_deinit_shared_memory_for_take_image_step();

    return true;
}

esp_err_t ClassFlowTakeImage::SendRawJPG(httpd_req_t *req)
{
    int flash_duration = waitBeforePictureMs(CCstatus.WaitBeforePicture); // as doFlow()
    time(&TimeImageTaken);
    localtime(&TimeImageTaken);

    return Camera.CaptureToHTTP(req, flash_duration);
}

time_t ClassFlowTakeImage::getTimeImageTaken(void)
{
    return TimeImageTaken;
}

ClassFlowTakeImage::~ClassFlowTakeImage(void)
{
    delete rawImage;
}
