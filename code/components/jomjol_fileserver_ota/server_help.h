#pragma once

#ifndef SERVERHELP_H
#define SERVERHELP_H

#include <string>
//#include <sys/param.h>
#include "esp_http_server.h"


const char* get_path_from_uri(char *dest, const char *base_path, const char *uri, size_t destsize);

esp_err_t send_file(httpd_req_t *req, std::string filename);

esp_err_t set_content_type_from_file(httpd_req_t *req, const char *filename);

// ---- Paths the web must not write, truncate or delete (storage split) ----
// The preallocated slot files are written raw, by sector, into the clusters FatFS gave them when
// the card was prepared. Deleting, truncating or replacing one through FatFS frees those clusters
// while the writers keep writing there: the card's FAT is then corrupted. So the file server
// (delete, "DELETE ALL!", upload), the setup access point's upload and /save refuse these paths with 403:
//   /sdcard/log/**                 card partition 2: text slots and log/manifest.txt
//   /sdcard/img/**                 card partition 3: image slots and img/manifest.txt,
//                                  except /sdcard/img/tmp/** (setup work files, normal files)
//   /sdcard/ro/**                  card partition 1 (read only anyway)
//   ALIGNPAD.SYS in any folder     owns the alignment gaps of partitions 2 and 3
//   /sdcard itself                 the card root folder ("DELETE ALL!"); its files are judged
//                                  one by one
//   wlan.ini and its copies        WiFi + HTTP passwords (isWlanSecretFile, any folder)
// Matching is done on the path as the file systems resolve it: case-insensitive, separators
// collapsed, trailing dots / spaces of a name ignored (FAT). A path that may resolve to another
// file than it reads ("." or ".." names, a '~' FAT short name, '\\', a control character or a
// byte >= 0x80, which FAT may case-fold to ASCII) counts as protected.
// Reading (download, listing) stays allowed, except wlan.ini, which is never served.
// The slot / read-only rules above (log, img except img/tmp, ro, ALIGNPAD.SYS, the card root
// folder itself) come from storage_path_protected() in storage_service, the one source of them;
// this function adds the HTTP checks (wlan.ini, ambiguous names) and normalises the path first.
bool server_path_protected(const char *vfs_path);
// True if vfs_path names a file inside STORAGE_IMG_TMP_DIR (/sdcard/img/tmp/<name>, at any depth),
// by the same matching rules, and is not protected (no wlan.ini, no ALIGNPAD.SYS).
bool server_path_in_img_tmp(const char *vfs_path);

// Built-in page (in flash) served instead of the web pages when card partitions are
// missing. Names the missing partitions and links to the API endpoints. HTTP 503.
esp_err_t send_storage_unavailable_page(httpd_req_t *req);

#endif //SERVERHELP_H