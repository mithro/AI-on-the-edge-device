// Path names that hold, or may resolve to, the WiFi settings (WiFi + HTTP passwords).
// No ESP-IDF dependencies: also built by the host tests (jomjol_fileserver_ota/test/host).
#pragma once

#ifndef WLAN_SECRET_PATH_H
#define WLAN_SECRET_PATH_H

// Path names or may resolve to wlan.ini or a copy (.tmp, .bak, ...) in any folder: holds the WiFi + HTTP passwords
bool isWlanSecretFile(const char* path);

#endif //WLAN_SECRET_PATH_H
