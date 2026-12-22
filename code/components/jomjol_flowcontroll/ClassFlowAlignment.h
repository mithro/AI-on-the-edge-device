#pragma once

#ifndef CLASSFLOWALIGNMENT_H
#define CLASSFLOWALIGNMENT_H

#include "ClassFlow.h"
#include "Helper.h"
#include "CAlignAndCutImage.h"
#include "CFindTemplate.h"

#include <string>

using namespace std;

class ClassFlowAlignment : public ClassFlow
{
protected:
    float initialrotate;
    bool initialflip;
    bool use_antialiasing;
    RefInfo References[2];
    int anz_ref;
    string namerawimage;
    bool SaveAllFiles;
    CAlignAndCutImage *AlignAndCutImage;
    std::string FileStoreRefAlignment;
    float SAD_criteria;
    // ImageBasis was loaded from a file in the constructor (no TakeImage step: a test setup) and is this object's
    bool imageBasisFromFile = false;
    // This round's doFlow() skipped the step (see RoundSkipped()); a too large file image logged once
    bool roundSkipped = false;
    bool fileImageTooLargeLogged = false;

    void SetInitialParameter(void);
    bool LoadReferenceAlignmentValues(void);
    void SaveReferenceAlignmentValues();

public:
    CImageBasis *ImageBasis, *ImageTMP;
#ifdef ALGROI_LOAD_FROM_MEM_AS_JPG
    ImageData *AlgROI;
#endif

    ClassFlowAlignment(std::vector<ClassFlow *> *lfc);

    CAlignAndCutImage *GetAlignAndCutImage() { return AlignAndCutImage; };

    void DrawRef(CImageBasis *_zw);

    bool ReadParameter(FILE *pfile, string &aktparamgraph);
    bool doFlow(string time);
    // true: this round's doFlow() did nothing because the image from a file (no TakeImage step) does not fit the shared
    // PSRAM region as the tmpImage; ClassFlowControll::doFlow() ends the round as one without an image (not a failed
    // step: no repeat, no reboot after 5). A round with the TakeImage step checks the size before its capture
    // (ClassFlowTakeImage::doFlow()). Flow task only
    bool RoundSkipped(void) const { return roundSkipped; }
    string getHTMLSingleStep(string host);
    string name() { return "ClassFlowAlignment"; };
};

#endif // CLASSFLOWALIGNMENT_H
