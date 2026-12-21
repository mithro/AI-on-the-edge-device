// Paths the web must not write, truncate or delete (storage split).
// No ESP-IDF dependencies: also built by the host tests (test/host).
#pragma once

#ifndef SERVER_PATH_H
#define SERVER_PATH_H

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

// ---- Paths the web must not read or list (GET /fileserver/...) ----
// True if vfs_path must never be served or listed:
//   wlan.ini and its copies        (isWlanSecretFile, any folder)
//   /sdcard/ro/config_seed/**      the seed of the settings partition on the read-only card partition 1:
//                                  it may hold an old config.ini (MQTT password, InfluxDB token) and
//                                  certificate keys that can never be deleted from there
//   /sdcard/ro/config/**           the same for a stock (unprepared) card mounted as partition 1
//   an ambiguous path              ("." / ".." names, '~' FAT short names such as CONFIG~1, '\\',
//                                  control characters, bytes >= 0x80): it may resolve to one of the above
// Same matching rules as server_path_protected() (case-insensitive, separators collapsed, trailing
// dots / spaces ignored).
bool server_path_read_refused(const char *vfs_path);
// True if reading vfs_path needs the Host header check (basic_auth_host_ok(), DNS rebinding) and must
// not be sent with "Access-Control-Allow-Origin: *": the settings partition /sdcard/config/** (config.ini
// with MQTT / InfluxDB passwords, certificate keys) and every path server_path_read_refused() refuses.
bool server_path_read_sensitive(const char *vfs_path);

#endif //SERVER_PATH_H
