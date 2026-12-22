#pragma once

#ifndef CLASSFFLOWTAKEIMAGE_H
#define CLASSFFLOWTAKEIMAGE_H

#include "ClassFlowImage.h"
#include "ClassControllCamera.h"
#include "../../include/defines.h"

#include <stdint.h>
#include <string>

#include "esp_log.h"

// WaitBeforeTakingPicture (seconds) as stored (CCstatus / CFstatus): text parsed without exceptions (a number
// too large for a long saturates instead of throwing), then limited to 0 .. WAIT_BEFORE_PICTURE_MAX_S (10 s: the flash
// wait holds the camera lock) with one ERROR naming the setting, the value and the cap (source: where it came from).
// zeroValue: what 0 stands for (config.ini: 2 s, as stock; setup page: 0). Only call with text isStringNumeric()
// accepted.
int WaitBeforePictureFromText(const std::string &text, int zeroValue, const char *source);

class ClassFlowTakeImage : public ClassFlowImage
{
protected:
    time_t TimeImageTaken;
    bool captureSkipped = false; // the last round's capture gave no picture (see CaptureSkipped())
    int rawImageWidth = 0;       // the size rawImage's buffer was allocated with (ReadParameter())
    int rawImageHeight = 0;
    bool rawSizeChangeLogged = false; // the camera's size differs from it: logged once until it matches again
    int64_t sharedSkipLastLogUs = 0;  // skipRoundWithoutCapture(): last line logged (0: none in this streak)
    std::string sharedSkipLastWhy;    // the reason in that line
    int sharedSkipSuppressed = 0;     // rounds skipped since without a line

    void takePictureWithFlash(int flash_duration);
    // The round is skipped without a capture (captureSkipped, as a capture without a picture) for want of the shared
    // PSRAM region: why is logged at level, rate-limited (once at the start of a streak, then at most once per hour)
    void skipRoundWithoutCapture(esp_log_level_t level, const std::string &why);

    void SetInitialParameter(void);

public:
    CImageBasis *rawImage;

    ClassFlowTakeImage(std::vector<ClassFlow *> *lfc);

    bool ReadParameter(FILE *pfile, string &aktparamgraph);
    bool doFlow(string time);
    string getHTMLSingleStep(string host);
    time_t getTimeImageTaken(void);
    // true: this round's capture gave no picture (CaptureToBasisImage() not ESP_OK: e.g. the camera wake failed for
    // the first time in a row, the camera is off or busy, or the picture's size differs from rawImage's);
    // ClassFlowControll::doFlow() then ends the round without processing an empty image
    bool CaptureSkipped(void) { return captureSkipped; }
    string name() { return "ClassFlowTakeImage"; };

    esp_err_t SendRawJPG(httpd_req_t *req);

    ~ClassFlowTakeImage(void);
};

#endif // CLASSFFLOWTAKEIMAGE_H