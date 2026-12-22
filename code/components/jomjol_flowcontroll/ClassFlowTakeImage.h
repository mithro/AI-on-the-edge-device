#pragma once

#ifndef CLASSFFLOWTAKEIMAGE_H
#define CLASSFFLOWTAKEIMAGE_H

#include "ClassFlowImage.h"
#include "ClassControllCamera.h"
#include "../../include/defines.h"

#include <string>

class ClassFlowTakeImage : public ClassFlowImage
{
protected:
    time_t TimeImageTaken;
    bool captureSkipped = false; // the last round's capture was skipped (camera wake failed once, see doFlow())

    void takePictureWithFlash(int flash_duration);

    void SetInitialParameter(void);

public:
    CImageBasis *rawImage;

    ClassFlowTakeImage(std::vector<ClassFlow *> *lfc);

    bool ReadParameter(FILE *pfile, string &aktparamgraph);
    bool doFlow(string time);
    string getHTMLSingleStep(string host);
    time_t getTimeImageTaken(void);
    // true: this round's capture was skipped (CaptureToBasisImage() ESP_ERR_NOT_FINISHED: the camera wake failed for
    // the first time in a row); ClassFlowControll::doFlow() then ends the round without processing an empty image
    bool CaptureSkipped(void) { return captureSkipped; }
    string name() { return "ClassFlowTakeImage"; };

    ImageData *SendRawImage(void);
    esp_err_t SendRawJPG(httpd_req_t *req);

    ~ClassFlowTakeImage(void);
};

#endif // CLASSFFLOWTAKEIMAGE_H