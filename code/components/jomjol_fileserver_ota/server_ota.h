#pragma once

#ifndef SERVEROTA_H
#define SERVEROTA_H

#include <esp_log.h>

#include <esp_http_server.h>

#include <string>


void register_server_ota_sdcard_uri(httpd_handle_t server);
void CheckOTAUpdate();
void doReboot();
void doRebootOTA();
void hard_restart();
void CheckUpdate();

/* Tell the firmware confirm (app rollback, server_ota.cpp) that the flow start has settled: first flow round
 * finished, flow autostart off, or app_main's start path without a flow finished. Cheap; call it any number of times. */
void OtaConfirmFlowSettled(const char *why);

#endif //SERVEROTA_H