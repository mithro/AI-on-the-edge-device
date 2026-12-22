#pragma once

#ifndef CLASSFFLOWTAKEIMAGE_H
#define CLASSFFLOWTAKEIMAGE_H

#include "ClassFlowImage.h"
#include "ClassControllCamera.h"
#include "../../include/defines.h"

#include <stdint.h>
#include <atomic>
#include <string>

#include "esp_log.h"

// WaitBeforeTakingPicture (seconds) as stored (CCstatus / CFstatus): text parsed without exceptions (a number
// too large for a long saturates instead of throwing), then limited to 0 .. WAIT_BEFORE_PICTURE_MAX_S (10 s: the flash
// wait holds the camera lock) with one ERROR naming the setting, the value and the cap (source: where it came from).
// zeroValue: what 0 stands for (config.ini: 2 s, as stock; setup page: 0). Only call with text isStringNumeric()
// accepted.
int WaitBeforePictureFromText(const std::string &text, int zeroValue, const char *source);

// Start of every status (aktstatus, MQTT .../status and error topics) after a round whose capture gave no picture:
// "No camera image (round skipped)" (FLOW_STATUS_NO_CAMERA_IMAGE) or a reason of ClassFlowTakeImage's, e.g.
// "No camera image (shared PSRAM in use for TakeImage (cutref))". All of them count as idle (isIdleStatus())
#define FLOW_STATUS_NO_CAMERA_IMAGE_PREFIX "No camera image ("

class ClassFlowTakeImage : public ClassFlowImage
{
protected:
    time_t TimeImageTaken;
    // The last round's capture gave no picture (see CaptureSkipped()). Written by doFlow() (flow task only: the setup
    // pages' single step "[TakeImage]" does not run doFlow(), ClassFlowControll::doSingleStep()); atomic so that a
    // read from another task is no data race
    std::atomic<bool> captureSkipped{false};
    int rawImageWidth = 0;       // the size rawImage's buffer was allocated with (ReadParameter())
    int rawImageHeight = 0;
    bool rawSizeChangeLogged = false; // the camera's size differs from it: logged once until it matches again
    // Rounds skipped for want of the shared PSRAM region (skipRoundWithoutCapture()). Flow task only (doFlow()), as
    // the members below
    int64_t sharedSkipLastLogUs = 0;  // last line logged (0: none in this streak)
    std::string sharedSkipLastWhy;    // the reason in that line
    int sharedSkipSuppressed = 0;     // rounds skipped since without a line
    int sharedInUseRounds = 0;        // rounds in a row skipped because the region was in use (any holder)
    int64_t sharedInUseSinceUs = 0;   // the first of them (esp_timer)
    bool sharedInUseErrorLogged = false; // the ERROR after SHARED_IN_USE_ERROR_ROUNDS of them was logged
    bool sharedInUseRebootDue = false;   // in use for SHARED_IN_USE_REBOOT_US and more than SHARED_IN_USE_ERROR_ROUNDS
                                         // rounds: reboot after this round's status
    std::string skippedStatus;        // the status of the last skipped round ("" = FLOW_STATUS_NO_CAMERA_IMAGE)

    void takePictureWithFlash(int flash_duration);
    // rawImage (the alignment's ImageBasis) blanked at the size its buffer was allocated with, after a round without
    // a picture (/img_tmp/alg.jpg shows black instead of the last round's image); no buffer: nothing
    void blankRawImage(void);
    // The round is skipped without a capture (captureSkipped, as a capture without a picture) for want of the shared
    // PSRAM region: why is logged at level, rate-limited (once at the start of a streak or when the reason changes,
    // then at most once per hour); status: this round's status text (FLOW_STATUS_NO_CAMERA_IMAGE_PREFIX ...);
    // blank: rawImage is blanked (blankRawImage())
    void skipRoundWithoutCapture(esp_log_level_t level, const std::string &why, const std::string &status, bool blank);
    // The region could be claimed (or another reason than "in use"): the in-use streak ends
    void endSharedInUseStreak(void);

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
    bool CaptureSkipped(void) { return captureSkipped.load(); }
    // The status after this round when CaptureSkipped(): a reason of this step's (no shared PSRAM region, see
    // doFlow()), else "" (the generic FLOW_STATUS_NO_CAMERA_IMAGE). Flow task only
    const std::string &CaptureSkippedStatus(void) const { return skippedStatus; }
    // true once the shared PSRAM region was in use for one hour of rounds in a row (a claim never given back):
    // ClassFlowControll::doFlow() reboots (doReboot(), a planned reboot) after this round's status is published.
    // Flow task only
    bool SharedRegionRebootDue(void) const { return sharedInUseRebootDue; }
    string name() { return "ClassFlowTakeImage"; };

    esp_err_t SendRawJPG(httpd_req_t *req);

    ~ClassFlowTakeImage(void);
};

#endif // CLASSFFLOWTAKEIMAGE_H