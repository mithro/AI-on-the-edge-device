#pragma once

#ifndef CLASSCONTROLLCAMERA_H
#define CLASSCONTROLLCAMERA_H

#include <string>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "esp_camera.h"
#include <string>
#include <esp_http_server.h>
#include "CImageBasis.h"
#include "../../include/defines.h"

typedef struct
{
    uint16_t CamSensor_id;

    framesize_t ImageFrameSize = FRAMESIZE_VGA; // 0 - 10
    gainceiling_t ImageGainceiling;             // Image gain (GAINCEILING_x2, x4, x8, x16, x32, x64 or x128)

    int ImageQuality;    // 0 - 63
    int ImageBrightness; // (-2 to 2) - set brightness
    int ImageContrast;   //-2 - 2
    int ImageSaturation; //-2 - 2
    int ImageSharpness;  //-2 - 2
    bool ImageAutoSharpness;
    int ImageSpecialEffect; // 0 - 6
    int ImageWbMode;        // 0 to 4 - if awb_gain enabled (0 - Auto, 1 - Sunny, 2 - Cloudy, 3 - Office, 4 - Home)
    int ImageAwb;           // white balance enable (0 or 1)
    int ImageAwbGain;       // Auto White Balance enable (0 or 1)
    int ImageAec;           // auto exposure off (1 or 0)
    int ImageAec2;          // automatic exposure sensor  (0 or 1)
    int ImageAeLevel;       // auto exposure levels (-2 to 2)
    int ImageAecValue;      // set exposure manually  (0-1200)
    int ImageAgc;           // auto gain off (1 or 0)
    int ImageAgcGain;       // set gain manually (0 - 30)
    int ImageBpc;           // black pixel correction
    int ImageWpc;           // white pixel correction
    int ImageRawGma;        // (1 or 0)
    int ImageLenc;          // lens correction (1 or 0)
    int ImageHmirror;       // (0 or 1) flip horizontally
    int ImageVflip;         // Invert image (0 or 1)
    int ImageDcw;           // downsize enable (1 or 0)

    int ImageDenoiseLevel; // The OV2640 does not support it, OV3660 and OV5640 (0 to 8)

    int ImageWidth;
    int ImageHeight;

    int ImageLedIntensity;

    bool ImageZoomEnabled;
    int ImageZoomOffsetX;
    int ImageZoomOffsetY;
    int ImageZoomSize;

    int WaitBeforePicture;
    bool isImageSize;

    bool CameraInitSuccessful;
    bool changedCameraSettings;
    bool DemoMode;
    bool SaveAllFiles;
} camera_controll_config_temp_t;

extern camera_controll_config_temp_t CCstatus;

class CCamera
{
protected:
    void ledc_init(void);
    bool loadNextDemoImage(camera_fb_t *fb);
    long GetFileSize(std::string filename);
    void SetCamWindow(sensor_t *s, int frameSizeX, int frameSizeY, int xOffset, int yOffset, int xTotal, int yTotal, int xOutput, int yOutput, int imageVflip);
    void SetImageWidthHeightFromResolution(framesize_t resol);
    void SanitizeZoomParams(int imageSize, int frameSizeX, int frameSizeY, int &imageWidth, int &imageHeight, int &zoomOffsetX, int &zoomOffsetY);

public:
    int LedIntensity = 4096;

    CCamera(void);
    esp_err_t InitCam(void);
    // Bench diagnostics (GET /api/v1/diag?camera=deinit): esp_camera_deinit() (stops the I2S DMA, frees the frame
    // buffers, stops the XCLK LEDC channel) and also pauses the XCLK LEDC timer. Marks the camera not initialised
    // and switched off on purpose: until InitCam() succeeds again every capture (CaptureTo*(), testCamera()) returns
    // ESP_FAIL with one log line, without a reboot. Waits for a running capture (camera lock, CAMERA_LOCK_WAIT_MS);
    // ESP_ERR_TIMEOUT if it does not end, nothing changed then. *timer_pause_err: result of ledc_timer_pause()
    // (ESP_ERR_TIMEOUT if not run). InitCam() starts both again.
    esp_err_t DeinitCam(esp_err_t *timer_pause_err);
    // true: DeinitCam() switched the camera off and no InitCam() has succeeded since
    bool isDeinitialisedOnPurpose(void);

    // Camera lock (a recursive mutex). Held around every esp_camera_fb_get() / esp_camera_fb_return() pair, every
    // esp_camera_sensor_get() use and esp_camera_init() / esp_camera_deinit(), so that /api/v1/diag?camera=deinit|init
    // (httpd task) cannot free the driver's queues, frame buffers or sensor while the flow task uses them.
    // Lock(): false if not taken within wait ticks.
    bool Lock(TickType_t wait);
    void Unlock(void);
    // The esp_camera_init() settings this class uses (XCLK frequency, LEDC timer / channel, pins, frame buffers)
    const camera_config_t *GetCameraConfig(void);

    void LightOnOff(bool status);
    // Bench diagnostics (GET /api/v1/diag?led=off): from now until reboot LightOnOff() does nothing, so the flow,
    // captures and the light handlers do not switch the flash LED on again. Call before stopping the LED.
    void SetFlashLightDiagOff(void);
    bool isFlashLightDiagOff(void);
    void LEDOnOff(bool status);

    esp_err_t setSensorDatenFromCCstatus(void);
    esp_err_t getSensorDatenToCCstatus(void);

    int SetCamGainceiling(sensor_t *s, gainceiling_t gainceilingLevel);
    void SetCamSharpness(bool autoSharpnessEnabled, int sharpnessLevel);
    void SetCamSpecialEffect(sensor_t *s, int specialEffect);
    void SetCamContrastBrightness(sensor_t *s, int _contrast, int _brightness);

    esp_err_t CaptureToHTTP(httpd_req_t *req, int delay = 0);
    esp_err_t CaptureToStream(httpd_req_t *req, bool FlashlightOn);

    void SetQualityZoomSize(int qual, framesize_t resol, bool zoomEnabled, int zoomOffsetX, int zoomOffsetY, int imageSize, int imageVflip);
    void SetZoomSize(bool zoomEnabled, int zoomOffsetX, int zoomOffsetY, int imageSize, int imageVflip);

    int SetLEDIntensity(int _intrel);
    bool testCamera(void);
    bool getCameraInitSuccessful(void);
    void useDemoMode(void);

    framesize_t TextToFramesize(const char *text);

    esp_err_t CaptureToFile(std::string nm, int delay = 0);
    esp_err_t CaptureToBasisImage(CImageBasis *_Image, int delay = 0);
};

extern CCamera Camera;

// How long camera users wait for the camera lock (longest holder: a capture with two 4 s esp_camera_fb_get()
// timeouts and the HTTP send of the frame)
#define CAMERA_LOCK_WAIT_MS 20000

// Takes Camera.Lock() for its scope; check locked()
class CameraLockGuard
{
public:
    explicit CameraLockGuard(TickType_t wait = pdMS_TO_TICKS(CAMERA_LOCK_WAIT_MS)) : locked_(Camera.Lock(wait)) {}
    ~CameraLockGuard()
    {
        if (locked_)
        {
            Camera.Unlock();
        }
    }
    CameraLockGuard(const CameraLockGuard &) = delete;
    CameraLockGuard &operator=(const CameraLockGuard &) = delete;
    bool locked(void) const { return locked_; }
    // Gives the lock back before the end of the scope
    void unlock(void)
    {
        if (locked_)
        {
            Camera.Unlock();
            locked_ = false;
        }
    }

private:
    bool locked_;
};
#endif