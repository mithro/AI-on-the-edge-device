#pragma once

#ifndef CLASSFLOWIMAGE_H
#define CLASSFLOWIMAGE_H

#include "ClassFlow.h"

using namespace std;

class ClassFlowImage : public ClassFlow
{
protected:
	// Folder label of the saved images: the last part of the configured
	// RawImagesLocation / ROIImagesLocation (e.g. "digit" for "/log/digit"). It is the first
	// part of the name in the image index; images go to the preallocated ring "imagesKind"
	// on card partition 3 (STORAGE_DESIGN.md "Partition 3"), not to a folder.
	string imagesLocation;
    bool isLogImage;
    // Parsed for compatibility; the ring keeps as many images as it has slots.
    unsigned short imagesRetention;
	const char* logTag;
	const char* imagesKind;   // storage image kind: "roi" or "raw"

	// Save one image of this round to the image ring. The JPEG is encoded into a PSRAM buffer
	// kept per kind (see ClassFlowImage.cpp); a JPEG larger than a slot is skipped, logged and
	// counted (storage_image_note_too_big). name and the
	// result give the upstream file name "<result>_<name>_<time>.jpg"; the index line carries
	// "<folder label>/<file name>". Skipped when saving is off, time is empty (single step
	// from the setup pages) or the card has no image partition.
	void LogImage(string name, float *resultFloat, int *resultInt, string time, CImageBasis *_img);
	// Set imagesLocation from a configured location value ("/log/digit" -> "digit").
	void SetImagesLocation(const string &configured);
	// Log (once per boot and key) that a *ImagesRetention value no longer applies.
	static void NoteRetentionIgnored(const char *key, int value);

public:
	ClassFlowImage(const char* logTag);
	ClassFlowImage(std::vector<ClassFlow*> * lfc, const char* logTag);
	ClassFlowImage(std::vector<ClassFlow*> * lfc, ClassFlow *_prev, const char* logTag);
};

#endif //CLASSFLOWIMAGE_H
