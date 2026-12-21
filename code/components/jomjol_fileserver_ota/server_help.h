#pragma once

#ifndef SERVERHELP_H
#define SERVERHELP_H

#include <string>
//#include <sys/param.h>
#include "esp_http_server.h"


const char* get_path_from_uri(char *dest, const char *base_path, const char *uri, size_t destsize);

esp_err_t send_file(httpd_req_t *req, std::string filename);

esp_err_t set_content_type_from_file(httpd_req_t *req, const char *filename);

// server_path_protected(), server_path_in_img_tmp(): see server_path.h
#include "server_path.h"

// Built-in page (in flash) served instead of the web pages when card partitions are
// missing. Names the missing partitions and links to the API endpoints. HTTP 503.
esp_err_t send_storage_unavailable_page(httpd_req_t *req);

#endif //SERVERHELP_H