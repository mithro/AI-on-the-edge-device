// Paths the web must not write, truncate or delete (storage split).
// No ESP-IDF dependencies: also built by the host tests (test/host).
#pragma once

#ifndef SERVER_PATH_H
#define SERVER_PATH_H

#include <string>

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
// True if the folder vfs_path must not be removed (delete handler, rmdir() of an empty folder):
// every server_path_protected() path, plus the folders the firmware needs that the rules above
// leave writable: the settings partition's mount root /sdcard/config (LittleFS in flash; on the
// card, if it is not mounted), the setup work folder /sdcard/img/tmp itself, and the folders
// created only at boot: /sdcard/firmware (/ota staging) and /sdcard/config/certs. The other mount
// roots (/sdcard, /sdcard/ro, /sdcard/img) and the preallocated slot folders (/sdcard/log/**,
// /sdcard/img/** except tmp) are protected already. Same matching rules (case-insensitive,
// separators collapsed, trailing dots / spaces ignored, ambiguous names refused).
// Case-insensitive also on case-sensitive LittleFS, so a user folder such as
// /sdcard/config/Certs is refused too (deliberately safe).
bool server_path_rmdir_refused(const char *vfs_path);
// True if a listing entry's name may go as is into the file server listing's link (href) and
// Delete form action: not NULL or empty, and only ASCII letters, digits and . _ - + = , ; ( ) ! @
// $ ~ : (an allowlist). None of these changes or breaks the URL path (the server does not
// URL-decode paths, get_path_from_uri() in server_help.cpp, and browsers keep them as they are in
// a path) or the quoted HTML attribute. The listing shows any other name as plain (escaped) text,
// with no link and no Delete button.
bool server_path_name_safe_for_form(const char *name);
// s HTML-escaped for an element's text or a quoted attribute value: & < > " ' as character
// references, every other byte as is.
std::string server_path_html_escape(const std::string &s);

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

// ---- /editflow?task=copy and ?task=cutref (MainFlowControl.cpp): which card / flash files they may use ----
// The pages copy the alignment markers between the setup work folder /sdcard/img/tmp (card) and the
// settings partition /sdcard/config (flash), and save config.ini through a temporary upload. Nothing else:
// any other path is refused with 403, so these tasks cannot read or overwrite other card or flash files.
// The paths are checked as written (vfs_path as the handler opens it), more strictly than the rules
// above: a path must start with the exact folder ("/sdcard/img/tmp/", "/sdcard/config/") and hold no
// "//", so that it cannot reach another mount point (e.g. "/sdcard//img/tmp/x" is card partition 2).

// A plain "<name>.jpg" directly in /sdcard/config/ (reference image, alignment markers): exact
// "/sdcard/config/" prefix, no further '/', name not starting with '.' or ' ', ending in ".jpg" (any case)
// with no trailing dot / space, not ambiguous and not protected (see server_path_protected).
bool server_path_config_jpg(const char *vfs_path);

// The temporary upload of config.ini that SaveConfigToServer() (readconfigcommon.js) copies over config.ini.
#define SERVER_PATH_CONFIG_INI     "/sdcard/config/config.ini"
#define SERVER_PATH_CONFIG_INI_NEW "/sdcard/config/config.ini.new"

enum server_path_copy_kind {
    SERVER_PATH_COPY_REFUSED = 0,   // 403
    SERVER_PATH_COPY_CARD,          // in: a file in /sdcard/img/tmp; out: a file in /sdcard/img/tmp or
                                    // server_path_config_jpg(); needs the card (partition 3)
    SERVER_PATH_COPY_CONFIG_INI,    // exactly SERVER_PATH_CONFIG_INI_NEW -> SERVER_PATH_CONFIG_INI (flash only)
};
// /editflow?task=copy&in=..&out=..: which copy this is, or SERVER_PATH_COPY_REFUSED. A protected out
// (server_path_protected: wlan.ini, slot files, ...) is always refused.
server_path_copy_kind server_path_editflow_copy(const char *in, const char *out);

// /editflow?task=cutref: in is a file in /sdcard/img/tmp or server_path_config_jpg() (the page cuts the
// markers out of /config/reference.jpg); out and out2 (the "_org.jpg" copy) each a file in /sdcard/img/tmp,
// not protected. Never into /sdcard/config: the page copies the markers there with the copy task.
bool server_path_editflow_cutref(const char *in, const char *out, const char *out2);

#endif //SERVER_PATH_H
