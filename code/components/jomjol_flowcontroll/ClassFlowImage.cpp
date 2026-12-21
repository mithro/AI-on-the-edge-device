#include "ClassFlowImage.h"
#include <string>
#include <string.h>
#include <set>

#include "ClassLogFile.h"
#include "CImageBasis.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "storage_service.h"
#include "../../include/defines.h"

static const char* TAG = "FLOWIMAGE";


ClassFlowImage::ClassFlowImage(const char* logTag)
{
	this->logTag = logTag;
	isLogImage = false;
    disabled = false;
    this->imagesRetention = 5;
    imagesKind = "roi";
}

ClassFlowImage::ClassFlowImage(std::vector<ClassFlow*> * lfc, const char* logTag) : ClassFlow(lfc)
{
	this->logTag = logTag;
	isLogImage = false;
    disabled = false;
    this->imagesRetention = 5;
    imagesKind = "roi";
}

ClassFlowImage::ClassFlowImage(std::vector<ClassFlow*> * lfc, ClassFlow *_prev, const char* logTag) :  ClassFlow(lfc, _prev)
{
	this->logTag = logTag;
	isLogImage = false;
    disabled = false;
    this->imagesRetention = 5;
    imagesKind = "roi";
}


void ClassFlowImage::SetImagesLocation(const string &configured)
{
    string loc = configured;
    while (!loc.empty() && loc.back() == '/') {
        loc.pop_back();
    }
    size_t slash = loc.rfind('/');
    imagesLocation = (slash == string::npos) ? loc : loc.substr(slash + 1);
    if (imagesLocation.empty()) {
        imagesLocation = imagesKind;
    }
}


void ClassFlowImage::NoteRetentionIgnored(const char *key, int value)
{
    static std::set<string> noted;   // config reloads run in the flow task only
    if (!noted.insert(key).second) {
        return;
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, string(key) + " = " + std::to_string(value) +
            " no longer applies: saved images go to a ring of preallocated slots on the card's "
            "image partition, and the oldest image is overwritten when the ring is full");
}


void ClassFlowImage::LogImage(string name, float *resultFloat, int *resultInt, string time, CImageBasis *_img)
{
	if (!isLogImage || time.empty() || _img == NULL)
		return;

    if (!storage_image_available(imagesKind)) {
        static bool warned = false;   // flow task only
        if (!warned) {
            warned = true;
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, string("Image saving is on, but the card has no usable '") +
                    imagesKind + "' image store: images are not saved");
        }
        return;
    }

	char buf[24];

	if (resultFloat != NULL) {
        if (*resultFloat < 0)
            snprintf(buf, sizeof(buf), "N.N_");
        else
        {
            snprintf(buf, sizeof(buf), "%.1f_", *resultFloat);
            if (strcmp(buf, "10.0_") == 0)
                snprintf(buf, sizeof(buf), "0.0_");
        }
	} else if (resultInt != NULL) {
		snprintf(buf, sizeof(buf), "%d_", *resultInt);
	} else {
		buf[0] = '\0';
	}

    // Index name: "<folder label>/<upstream file name>", e.g. "digit/3_main_dig1_20261221-083000.jpg".
	string nm = imagesLocation + "/" + buf + name + "_" + time + ".jpg";

    size_t max_len = storage_image_max_bytes(imagesKind);
    size_t len = 0;
    bool too_big = false;
    uint8_t *jpg = _img->writeToPSRAMAsJPG(max_len, &len, &too_big);
    if (jpg == NULL) {
        static unsigned failures = 0;   // flow task only; log the 1st, 101st, ... failure
        if ((failures++ % 100) == 0) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Image " + nm + " not saved: " +
                    (too_big ? "the JPEG is larger than a '" + string(imagesKind) + "' slot (" +
                               std::to_string(max_len) + " bytes)"
                             : string("JPEG encoding failed (out of memory?)")) +
                    " (" + std::to_string(failures) + " such failures since boot)");
        }
        return;
    }

	ESP_LOGD(logTag, "save image %s (%u bytes) to '%s' ring", nm.c_str(), (unsigned) len, imagesKind);
    uint32_t slot = 0;
    if (!storage_image_save(imagesKind, nm, jpg, len, &slot)) {
        ESP_LOGW(logTag, "Image %s (%u bytes) not saved to the '%s' ring", nm.c_str(), (unsigned) len, imagesKind);
    }
    heap_caps_free(jpg);
}
