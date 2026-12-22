#pragma once

#ifndef CIMAGEBASIS_H
#define CIMAGEBASIS_H

#include <stdint.h>
#include <string>
#include <esp_http_server.h>

#include "../../include/defines.h"

#include <math.h>

#include "../stb/stb_image.h"
#include "../stb/stb_image_write.h"
#include "../stb/stb_image_resize.h"

#include "esp_heap_caps.h"

struct ImageData
{
    uint8_t data[MAX_JPG_SIZE];
    size_t size = 0;
};



class CImageBasis
{
    protected:
        bool externalImage;
        std::string filename;
        std::string name; // Just used for diagnostics
        int memsize = 0;
        // rgb_image came from stbi_load*() (STBI_MALLOC, make_stb.cpp: the shared PSRAM region for a large image while
        // it is claimed for "TakeImage", else the PSRAM heap): freed with stbi_image_free(), which never frees the
        // shared region. Otherwise an owned rgb_image (memsize > 0) is from malloc_psram_heap(): free_psram_heap().
        bool stbiBuffer = false;
        // rgb_image is the start of the shared PSRAM region, claimed for "Aligning" by this object ("tmpImage", copy
        // constructor). Set only when that claim succeeded: only then is the region given back (never someone else's).
        bool sharedRegionOwner = false;

        // Frees rgb_image with the allocator it came from, if this object owns it (not externalImage), and sets it to
        // NULL, memsize to 0. A shared region buffer (sharedRegionOwner) gives the region back instead.
        void ReleaseOwnedBuffer();

        void memCopy(uint8_t* _source, uint8_t* _target, int _size);
        bool isInImage(int x, int y);

        bool islocked;

    public:
        uint8_t* rgb_image = NULL;
        int channels;
        int width, height, bpp; 

        // Advisory only (as in stock): nothing sets islocked to true, so RGBImageLock() neither locks nor waits; it
        // returns rgb_image (NULL only without a buffer). RGBImageRelease() clears islocked.
        uint8_t * RGBImageLock(int _waitmaxsec = 60);
        void RGBImageRelease();
        uint8_t * RGBImageGet();

        int getWidth(){return this->width;};   
        int getHeight(){return this->height;};   
        int getChannels(){return this->channels;};   
        // Bytes allocated for rgb_image by this object (0: none, or an external buffer)
        int getMemsize(){return this->memsize;};
        void drawRect(int x, int y, int dx, int dy, int r = 255, int g = 255, int b = 255, int thickness = 1);
        void drawLine(int x1, int y1, int x2, int y2, int r, int g, int b, int thickness = 1);
        void drawCircle(int x1, int y1, int rad, int r, int g, int b, int thickness = 1);
        void drawEllipse(int x1, int y1, int radx, int rady, int r, int g, int b, int thickness = 1);

        void setPixelColor(int x, int y, int r, int g, int b);
        void Negative(void);
        void Contrast(float _contrast);
        bool ImageOkay();
        bool CopyFromMemory(uint8_t* _source, int _size);

        // Takes over the buffer given to the constructor: it must be from malloc_psram_heap() (freed with
        // free_psram_heap(), so memsize is set; before, memsize stayed 0 and the buffer leaked)
        void SetIndepended(){externalImage = false; stbiBuffer = false; sharedRegionOwner = false; memsize = width * height * channels;};

        void CreateEmptyImage(int _width, int _height, int _channels);
        void EmptyImage();


        CImageBasis(std::string name);
        CImageBasis(std::string name, std::string _image);
        CImageBasis(std::string name, uint8_t* _rgb_image, int _channels, int _width, int _height, int _bpp);
        CImageBasis(std::string name, int _width, int _height, int _channels);
        // A copy of _copyfrom's image. Named "tmpImage" (ClassFlowAlignment): in the shared PSRAM region (claimed for
        // "Aligning"), else in the PSRAM heap. No buffer (ImageOkay() false) if that fails or _copyfrom has none.
        CImageBasis(std::string name, CImageBasis *_copyfrom);

        // Not copyable: an object owns its buffer (or the shared region claim) and frees it once (rule of three)
        CImageBasis(const CImageBasis &) = delete;
        CImageBasis &operator=(const CImageBasis &) = delete;

        void Resize(int _new_dx, int _new_dy);        
        void Resize(int _new_dx, int _new_dy, CImageBasis *_target);        
        void crop_image(unsigned short cropLeft, unsigned short cropRight, unsigned short cropTop, unsigned short cropBottom);

        // false: no image (size 0); reboots then unless rebootOnFailure is false (caller reboots)
        bool LoadFromMemory(stbi_uc *_buffer, int len, bool rebootOnFailure = true);

        ImageData* writeToMemoryAsJPG(const int quality = 90);
        void writeToMemoryAsJPG(ImageData* ii, const int quality = 90);
        // Encode to a JPEG in the caller's buffer (buf_len bytes); nothing is allocated. Returns
        // the JPEG length, or 0 if it would be longer than buf_len (*too_big set) or encoding
        // failed. Quality 0 means 90, as SaveToFile() uses.
        size_t writeToBufferAsJPG(uint8_t *buf, size_t buf_len, bool *too_big = nullptr,
                                  const int quality = 0);

        esp_err_t SendJPGtoHTTP(httpd_req_t *req, const int quality = 90);   

        uint8_t GetPixelColor(int x, int y, int ch);

        ~CImageBasis();

        // Writes the image as _imageout (.jpg or .bmp, by its extension). False if nothing usable was written (no
        // image, another extension, the file could not be created or a write / close failed, e.g. a full card); a
        // partial file is removed then.
        bool SaveToFile(std::string _imageout);
};

// Writes an RGB buffer as a JPEG (jpg true, quality 1..100; 0: stb's default) or BMP file, checking every write and
// the close (stb's own file writers ignore write errors). False on any failure; a partial file is removed then.
bool ImageWriteFileChecked(const std::string &path, bool jpg, int w, int h, int comp, const void *data, int quality);


#endif //CIMAGEBASIS_H

