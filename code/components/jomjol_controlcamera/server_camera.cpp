#include "server_camera.h"

#include <string>
#include "string.h"

#include "esp_camera.h"
#include "ClassControllCamera.h"
#include "MainFlowControl.h"

#include "ClassLogFile.h"
#include "esp_log.h"

#include "basic_auth.h"
#include "Helper.h"
#include "server_help.h"      // server_path_in_img_tmp()
#include "img_tmp.h"          // storage_img_tmp_prepare_for()
#include "sd_partitions.h"

#include <sys/stat.h>
#include <unistd.h>

#include "../../include/defines.h"

static const char *TAG = "server_cam";

// /capture_with_flashlight: longest flash wait before the grab (query `delay`, ms). CaptureToHTTP() waits it with the
// camera lock held, so a larger value would hold up the flow round and every other camera user for that long.
#define CAPTURE_FLASH_DELAY_MAX_MS 10000

void PowerResetCamera()
{
#if CAM_PIN_PWDN == GPIO_NUM_NC // Use reset only if pin is available
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "No power down pin availbale to reset camera");
#else
    ESP_LOGD(TAG, "Resetting camera by power down line");
    gpio_config_t conf;
    conf.intr_type = GPIO_INTR_DISABLE;
    conf.pin_bit_mask = 1LL << CAM_PIN_PWDN;
    conf.mode = GPIO_MODE_OUTPUT;
    conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    conf.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_config(&conf);

    // carefull, logic is inverted compared to reset pin
    gpio_set_level(CAM_PIN_PWDN, 1);
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    gpio_set_level(CAM_PIN_PWDN, 0);
    vTaskDelay(1000 / portTICK_PERIOD_MS);
#endif
}

esp_err_t handler_lightOn(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("handler_lightOn - Start");
    ESP_LOGD(TAG, "handler_lightOn uri: %s", req->uri);
#endif

    if (Camera.getCameraInitSuccessful())
    {
        Camera.LightOnOff(true);
        const char *resp_str = (const char *)req->user_ctx;
        httpd_resp_send(req, resp_str, strlen(resp_str));
    }
    else
    {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Camera not initialized: REST API /lighton not available!");
        return ESP_ERR_NOT_FOUND;
    }

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("handler_lightOn - Done");
#endif

    return ESP_OK;
}

esp_err_t handler_lightOff(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("handler_lightOff - Start");
    ESP_LOGD(TAG, "handler_lightOff uri: %s", req->uri);
#endif

    if (Camera.getCameraInitSuccessful())
    {
        Camera.LightOnOff(false);
        const char *resp_str = (const char *)req->user_ctx;
        httpd_resp_send(req, resp_str, strlen(resp_str));
    }
    else
    {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Camera not initialized: REST API /lightoff not available!");
        return ESP_ERR_NOT_FOUND;
    }

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("handler_lightOff - Done");
#endif

    return ESP_OK;
}

esp_err_t handler_capture(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("handler_capture - Start");
#endif

    if (Camera.getCameraInitSuccessful())
    {
        // If the camera settings were changed by creating a new reference image, they must be reset
        if (CFstatus.changedCameraSettings)
        {
            Camera.setSensorDatenFromCCstatus(); // CCstatus >>> Kamera
            Camera.SetQualityZoomSize(CCstatus.ImageQuality, CCstatus.ImageFrameSize, CCstatus.ImageZoomEnabled, CCstatus.ImageZoomOffsetX, CCstatus.ImageZoomOffsetY, CCstatus.ImageZoomSize, CCstatus.ImageVflip);
            Camera.LedIntensity = CCstatus.ImageLedIntensity;
            CFstatus.changedCameraSettings = false;
        }

#ifdef DEBUG_DETAIL_ON
        ESP_LOGD(TAG, "Size: %d, Quality: %d", CCstatus.ImageFrameSize, CCstatus.ImageQuality);
#endif        

        esp_err_t result;
        result = Camera.CaptureToHTTP(req);

#ifdef DEBUG_DETAIL_ON
        LogFile.WriteHeapInfo("handler_capture - Done");
#endif

        return result;
    }
    else
    {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Camera not initialized: REST API /capture not available!");
        return ESP_ERR_NOT_FOUND;
    }
}

esp_err_t handler_capture_with_light(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("handler_capture_with_light - Start");
#endif

    if (Camera.getCameraInitSuccessful())
    {
        char _query[100];
        char _delay[10];
        int delay = 2500;

        if (httpd_req_get_url_query_str(req, _query, 100) == ESP_OK)
        {
            ESP_LOGD(TAG, "Query: %s", _query);

            if (httpd_query_key_value(_query, "delay", _delay, 10) == ESP_OK)
            {
#ifdef DEBUG_DETAIL_ON
                ESP_LOGD(TAG, "Delay: %s", _delay);
#endif
                delay = atoi(_delay);

                if (delay < 0)
                {
                    delay = 0;
                }
                // The flash wait runs with the camera lock held (CaptureToHTTP()): every other camera user (flow
                // round, stream, settings) waits for it, so it is capped (a longer query value gives the cap)
                if (delay > CAPTURE_FLASH_DELAY_MAX_MS)
                {
                    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "handler_capture_with_light: delay " +
                                                               std::to_string(delay) + " ms capped to " +
                                                               std::to_string(CAPTURE_FLASH_DELAY_MAX_MS) + " ms");
                    delay = CAPTURE_FLASH_DELAY_MAX_MS;
                }
            }
        }

        // If the camera settings were changed by creating a new reference image, they must be reset
        if (CFstatus.changedCameraSettings)
        {
            Camera.setSensorDatenFromCCstatus(); // CCstatus >>> Kamera
            Camera.SetQualityZoomSize(CCstatus.ImageQuality, CCstatus.ImageFrameSize, CCstatus.ImageZoomEnabled, CCstatus.ImageZoomOffsetX, CCstatus.ImageZoomOffsetY, CCstatus.ImageZoomSize, CCstatus.ImageVflip);
            Camera.LedIntensity = CCstatus.ImageLedIntensity;
            CFstatus.changedCameraSettings = false;
        }

#ifdef DEBUG_DETAIL_ON
        ESP_LOGD(TAG, "Size: %d, Quality: %d", CCstatus.ImageFrameSize, CCstatus.ImageQuality);
#endif        

        // CaptureToHTTP() owns the flash LED: on under the camera lock after the wake, delay ms before the grab, off
        // right after it (before the send, also on errors). delay=0 in the query: 1 ms, i.e. flash on with no wait
        // of its own (the settle wait after a wake still applies)
        esp_err_t result = Camera.CaptureToHTTP(req, (delay > 0) ? delay : 1);

#ifdef DEBUG_DETAIL_ON
        LogFile.WriteHeapInfo("handler_capture_with_light - Done");
#endif

        return result;
    }
    else
    {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Camera not initialized: REST API /capture_with_flashlight not available!");
        return ESP_ERR_NOT_FOUND;
    }
}

// GET /save?filename=img/tmp/<name>.jpg|.bmp[&delay=ms]: capture into a work file on the card.
// fork (storage split): only below /sdcard/img/tmp (setup work files, normal FatFS files on card
// partition 3). Anywhere else a "wb" open would truncate or replace files the firmware writes
// directly (preallocated slots: card corruption), the settings in flash or the read-only
// partition: 403. Needs a usable card (no SDCARD_MISSING / SDCARD_CHECK_BAD, partition 3
// mounted, card not failed): 503 otherwise. Answers 200 with the path only once the file exists.
esp_err_t handler_capture_save_to_file(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("handler_capture_save_to_file - Start");
#endif

    if (!Camera.getCameraInitSuccessful())
    {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Camera not initialized: REST API /save not available!");
        return ESP_ERR_NOT_FOUND;
    }

    if (isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING) || isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_CHECK_BAD) ||
        sd_partitions_card_failed() || !sd_partitions_is_mounted(STORAGE_PART_IMG))
    {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "No usable SD card: /save needs card partition 3 (use /capture to get the image)");
        return ESP_OK;
    }

    char _query[100];
    char _delay[10];
    int delay = 0;
    char filename[100];
    std::string fn = "/sdcard/";

    if (httpd_req_get_url_query_str(req, _query, sizeof(_query)) == ESP_OK)
    {
        ESP_LOGD(TAG, "Query: %s", _query);

        if (httpd_query_key_value(_query, "filename", filename, sizeof(filename)) == ESP_OK)
        {
            fn.append(filename);
#ifdef DEBUG_DETAIL_ON
            ESP_LOGD(TAG, "Filename: %s", fn.c_str());
#endif
        }
        else
        {
            fn.append("img/tmp/noname.jpg");
        }

        if (httpd_query_key_value(_query, "delay", _delay, sizeof(_delay)) == ESP_OK)
        {
#ifdef DEBUG_DETAIL_ON
            ESP_LOGD(TAG, "Delay: %s", _delay);
#endif
            delay = atoi(_delay);

            if (delay < 0)
            {
                delay = 0;
            }
        }
    }
    else
    {
        fn.append("img/tmp/noname.jpg");
    }

    // wlan.ini, slot folders, manifests, settings in flash, partition 1, "..": all outside img/tmp
    if (!server_path_in_img_tmp(fn.c_str()))
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "/save: refused path " + fn);
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "/save only writes below /sdcard/img/tmp/ (filename=img/tmp/<name>.jpg)");
        return ESP_FAIL;
    }

    std::string ftype = toUpper(getFileType(fn));
    if ((ftype != "JPG") && (ftype != "BMP"))
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File name must end in .jpg or .bmp");
        return ESP_FAIL;
    }

    if (!storage_img_tmp_prepare_for(fn))
    {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "Cannot create /sdcard/img/tmp");
        return ESP_OK;
    }

    // If the camera settings were changed by creating a new reference image, they must be reset
    if (CFstatus.changedCameraSettings)
    {
        Camera.setSensorDatenFromCCstatus(); // CCstatus >>> Kamera
        Camera.SetQualityZoomSize(CCstatus.ImageQuality, CCstatus.ImageFrameSize, CCstatus.ImageZoomEnabled, CCstatus.ImageZoomOffsetX, CCstatus.ImageZoomOffsetY, CCstatus.ImageZoomSize, CCstatus.ImageVflip);
        Camera.LedIntensity = CCstatus.ImageLedIntensity;
        CFstatus.changedCameraSettings = false;
    }

#ifdef DEBUG_DETAIL_ON
    ESP_LOGD(TAG, "Size: %d, Quality: %d", CCstatus.ImageFrameSize, CCstatus.ImageQuality);
#endif

    // CaptureToFile() does not report a failed open/write: remove an older file of that name
    // first, so its existence afterwards shows that this capture was written.
    unlink(fn.c_str());
    esp_err_t result = Camera.CaptureToFile(fn, delay);

    struct stat st;
    if ((result != ESP_OK) || (stat(fn.c_str(), &st) != 0) || (st.st_size <= 0))
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Capture or file write failed");
        return ESP_FAIL;
    }

    const char *resp_str = (const char *)fn.c_str();
    httpd_resp_send(req, resp_str, strlen(resp_str));

#ifdef DEBUG_DETAIL_ON
    LogFile.WriteHeapInfo("handler_capture_save_to_file - Done");
#endif

    return ESP_OK;
}

void register_server_camera_uri(httpd_handle_t server)
{
#ifdef DEBUG_DETAIL_ON
    ESP_LOGI(TAG, "server_part_camera - Registering URI handlers");
#endif

    httpd_uri_t camuri = {};
    camuri.method = HTTP_GET;

    camuri.uri = "/lighton";
    camuri.handler = APPLY_HOST_CHECK_AND_BASIC_AUTH_FILTER(handler_lightOn);
    camuri.user_ctx = (void *)"Light On";
    httpd_register_uri_handler(server, &camuri);

    camuri.uri = "/lightoff";
    camuri.handler = APPLY_HOST_CHECK_AND_BASIC_AUTH_FILTER(handler_lightOff);
    camuri.user_ctx = (void *)"Light Off";
    httpd_register_uri_handler(server, &camuri);

    camuri.uri = "/capture";
    camuri.handler = APPLY_BASIC_AUTH_FILTER(handler_capture);
    camuri.user_ctx = NULL;
    httpd_register_uri_handler(server, &camuri);

    camuri.uri = "/capture_with_flashlight";
    camuri.handler = APPLY_BASIC_AUTH_FILTER(handler_capture_with_light);
    camuri.user_ctx = NULL;
    httpd_register_uri_handler(server, &camuri);

    camuri.uri = "/save";
    camuri.handler = APPLY_HOST_CHECK_AND_BASIC_AUTH_FILTER(handler_capture_save_to_file);
    camuri.user_ctx = NULL;
    httpd_register_uri_handler(server, &camuri);
}
