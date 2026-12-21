#include "ClassFlowImage.h"
#include <string>
#include <string.h>
#include <set>
#include <mutex>

#include "ClassLogFile.h"
#include "CImageBasis.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "storage_service.h"
#include "../../include/defines.h"

static const char* TAG = "FLOWIMAGE";

// TODO(integrator): storage_image_note_too_big() is being added to storage_service.h by another
// work package (it counts an image that was not saved because its JPEG is larger than a slot, in
// the "too_big" stat). Drop this declaration once storage_service.h declares it. Declared weak so
// this file still links before the definition exists: the call is then skipped.
void storage_image_note_too_big(const char *kind) __attribute__((weak));


// ---- JPEG encode buffers for saved images (STORAGE_DESIGN.md "Saved round images") ----
// One PSRAM buffer per image kind, sized to the kind's largest image
// (storage_image_max_bytes(): slot size minus the 20-byte trailer, e.g. 262,124 bytes for the
// default 256 KiB "raw" slot and 16,364 for the 16 KiB "roi" slot). It is allocated the first
// time an image of that kind is saved and then kept for the life of the firmware, so a round
// allocates nothing (no grow-and-free cycles that fragment PSRAM over days). It is only
// reallocated if a later card needs a larger one. A kind that is never saved costs nothing.
//
// Users: LogImage() is called from the flow steps' doFlow(): ClassFlowTakeImage ("raw") and
// ClassFlowCNNGeneral ("roi"), i.e. the flow task (task_autodoFlow). Single steps run from an
// HTTP handler (doSingleStep) pass an empty time, and LogImage() returns before it touches a
// buffer. The mutex still guards the buffers (encode and save), so another caller could never
// share a buffer with the flow task.
static const size_t JPEG_BUF_LIMIT = 512 * 1024;   // a bad manifest must not take all of PSRAM

struct JpegEncodeBuffer {
    const char *kind;
    uint8_t *data;
    size_t cap;
    bool alloc_failure_logged;   // log a failed allocation once, not every round
};

static std::mutex s_jpeg_buf_mutex;
static JpegEncodeBuffer s_jpeg_bufs[] = {
    { "raw", NULL, 0, false },
    { "roi", NULL, 0, false },
};

// Caller holds s_jpeg_buf_mutex. NULL if the kind is unknown or PSRAM has no block that big.
static JpegEncodeBuffer *jpeg_encode_buffer(const char *kind, size_t want)
{
    JpegEncodeBuffer *b = NULL;
    for (auto &e : s_jpeg_bufs) {
        if (strcmp(e.kind, kind) == 0) {
            b = &e;
        }
    }
    if (b == NULL || want == 0) {
        return NULL;
    }
    if (b->data != NULL && b->cap >= want) {
        return b;
    }
    heap_caps_free(b->data);   // only when a card with larger slots appeared (rare)
    b->data = (uint8_t *) heap_caps_malloc(want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    b->cap = (b->data != NULL) ? want : 0;
    if (b->data == NULL) {
        if (b->alloc_failure_logged) {
            return NULL;
        }
        b->alloc_failure_logged = true;
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Cannot allocate the " + std::to_string(want) +
                " byte JPEG buffer for '" + kind + "' images (largest free PSRAM block: " +
                std::to_string(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)) +
                " bytes); retried each round, logged once");
        return NULL;
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Allocated the " + std::to_string(want) +
            " byte JPEG buffer for '" + kind + "' images (kept until reboot)");
    return b;
}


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
    size_t buf_len = max_len < JPEG_BUF_LIMIT ? max_len : JPEG_BUF_LIMIT;

    std::lock_guard<std::mutex> lock(s_jpeg_buf_mutex);
    JpegEncodeBuffer *enc = jpeg_encode_buffer(imagesKind, buf_len);
    size_t len = 0;
    bool too_big = false;
    if (enc != NULL) {
        len = _img->writeToBufferAsJPG(enc->data, buf_len, &too_big);
    }
    if (len == 0) {
        if (too_big && storage_image_note_too_big) {
            storage_image_note_too_big(imagesKind);   // the store's "too_big" stat
        }
        static unsigned failures = 0;   // guarded by s_jpeg_buf_mutex; log the 1st, 101st, ...
        if ((failures++ % 100) == 0) {
            string why;
            if (enc == NULL) {
                why = "no JPEG buffer (out of PSRAM?)";
            } else if (too_big && buf_len < max_len) {
                why = "the JPEG is larger than the " + std::to_string(buf_len) + " byte encode buffer";
            } else if (too_big) {
                why = "the JPEG is larger than a '" + string(imagesKind) + "' slot (" +
                      std::to_string(max_len) + " bytes)";
            } else {
                why = "JPEG encoding failed";
            }
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Image " + nm + " not saved: " + why +
                    " (" + std::to_string(failures) + " such failures since boot)");
        }
        return;
    }

	ESP_LOGD(logTag, "save image %s (%u bytes) to '%s' ring", nm.c_str(), (unsigned) len, imagesKind);
    uint32_t slot = 0;
    if (!storage_image_save(imagesKind, nm, enc->data, len, &slot)) {
        ESP_LOGW(logTag, "Image %s (%u bytes) not saved to the '%s' ring", nm.c_str(), (unsigned) len, imagesKind);
    }
}
