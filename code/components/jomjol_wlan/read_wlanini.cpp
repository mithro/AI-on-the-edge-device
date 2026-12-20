#include "read_wlanini.h"

#include "Helper.h"

#include "connect_wlan.h"

#include <fstream>
#include <string>
#include <vector>
#include <sstream>
#include <iostream>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include "esp_log.h"
#include "ClassLogFile.h"
#include "../../include/defines.h"

static const char *TAG = "WLANINI";


struct wlan_config wlan_config = {};
WlanConfigSource wlanConfigSource = WLAN_CONFIG_SOURCE_NONE;


std::vector<string> ZerlegeZeileWLAN(std::string input, std::string _delimiter = "")
{
	std::vector<string> Output;
	std::string delimiter = " =,";
    if (_delimiter.length() > 0){
        delimiter = _delimiter;
    }

	input = trim(input, delimiter);
	size_t pos = findDelimiterPos(input, delimiter);
	std::string token;
    if (pos != std::string::npos)           // splitted only up to first equal sign !!! Special case for WLAN.ini
    {
		token = input.substr(0, pos);
		token = trim(token, delimiter);
		Output.push_back(token);
		input.erase(0, pos + 1);
		input = trim(input, delimiter);
	}
	Output.push_back(input);

	return Output;
}


int LoadWlanFromFile(std::string fn, struct wlan_config &_cfg)
{
    struct wlan_config cfg;     // Parse into defaults; _cfg only gets updated if the file is usable
    std::string line = "";
    std::string tmp = "";
    std::vector<string> splitted;

    fn = FormatFileName(fn);
    FILE* pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to open file " + fn + " (read)");
        return -1;
    }

    ESP_LOGD(TAG, "LoadWlanFromFile: %s opened", fn.c_str());

    char zw[256];
    if (fgets(zw, sizeof(zw), pFile) == NULL) {
        line = "";
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File " + fn + " opened, but empty or content not readable");
        fclose(pFile);
        return -1;
    }
    else {
        line = std::string(zw);
    }

    while ((line.size() > 0) || !(feof(pFile)))
    {
        //ESP_LOGD(TAG, "line: %s", line.c_str());
        if (line[0] != ';') {   // Skip lines which starts with ';'

            splitted = ZerlegeZeileWLAN(line, "=");
            splitted[0] = trim(splitted[0], " ");
            
            if ((splitted.size() > 1) && (toUpper(splitted[0]) == "SSID")){
                tmp = trim(splitted[1]);
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.ssid = tmp;
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "SSID: " + cfg.ssid);
            }

            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "PASSWORD")){
                tmp = splitted[1];
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.password = tmp;
                #ifndef __HIDE_PASSWORD
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Password: " + cfg.password);
                #else
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Password: XXXXXXXX");
                #endif
            }   

            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "HOSTNAME")){
                tmp = trim(splitted[1]);
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.hostname = tmp;
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Hostname: " + cfg.hostname);
            }

            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "IP")){
                tmp = splitted[1];
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.ipaddress = tmp;
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "IP-Address: " + cfg.ipaddress);
            }

            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "GATEWAY")){
                tmp = splitted[1];
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.gateway = tmp;
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Gateway: " + cfg.gateway);
            }

            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "NETMASK")){
                tmp = splitted[1];
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.netmask = tmp;
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Netmask: " + cfg.netmask);
            }

            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "DNS")){
                tmp = splitted[1];
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.dns = tmp;
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "DNS: " + cfg.dns);
            }

            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "HTTP_USERNAME")){
                tmp = splitted[1];
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.http_username = tmp;
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "HTTP_USERNAME: " + cfg.http_username);
            }

            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "HTTP_PASSWORD")){
                tmp = splitted[1];
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.http_password = tmp;
                #ifndef __HIDE_PASSWORD
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "HTTP_PASSWORD: " + cfg.http_password);
                #else
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "HTTP_PASSWORD: XXXXXXXX");
                #endif
            }

            #if (defined WLAN_USE_ROAMING_BY_SCANNING || (defined WLAN_USE_MESH_ROAMING && defined WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES))
            else if ((splitted.size() > 1) && (toUpper(splitted[0]) == "RSSITHRESHOLD")){
                tmp = trim(splitted[1]);
                if ((tmp[0] == '"') && (tmp[tmp.length()-1] == '"')){
                    tmp = tmp.substr(1, tmp.length()-2);
                }
                cfg.rssi_threshold = atoi(tmp.c_str());
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "RSSIThreshold: " + std::to_string(cfg.rssi_threshold));
            }
            #endif
        }

        /* read next line */
        if (fgets(zw, sizeof(zw), pFile) == NULL) {
            line = "";
        }
        else {
            line = std::string(zw);
        }
    }
    fclose(pFile);

    /* Check if SSID is empty (mandatory parameter) */
    if (cfg.ssid.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "SSID empty in " + fn);
        return -2;
    }

    /* Check if password is empty (mandatory parameter) */
    /* Disabled see issue #2393
    if (cfg.password.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Password empty. Device init aborted!");
        return -2;
    }
    */

    _cfg = cfg;
    return 0;
}


int LoadWlanFromFile(std::string fn)
{
    return LoadWlanFromFile(fn, wlan_config);
}


/* Load the WiFi settings into wlan_config and set wlanConfigSource:
 * wlan.ini on the SD card first (import candidate, see ImportWlanCardFile), else the flash copy.
 * Returns 0 if loaded, -1 if no readable file, -2 if a file was found but its SSID is empty.
 * With -1/-2, wifi_init_sta() can still fall back to the settings stored by the WiFi driver. */
int LoadWlanConfig(void)
{
    int retval = -1;
    wlanConfigSource = WLAN_CONFIG_SOURCE_NONE;

    if (FileExists(WLAN_CONFIG_FILE_CARD)) {
        int status = LoadWlanFromFile(WLAN_CONFIG_FILE_CARD);
        if (status == 0) {
            wlanConfigSource = WLAN_CONFIG_SOURCE_CARD;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Using WiFi settings from SD card (" WLAN_CONFIG_FILE_CARD
                                                   "), they get imported into flash after a successful connection");
            return 0;
        }
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings on SD card (" WLAN_CONFIG_FILE_CARD ") not usable, ignoring them");
        if (status == -2)
            retval = -2;
    }

    if (FileExists(WLAN_CONFIG_FILE)) {
        int status = LoadWlanFromFile(WLAN_CONFIG_FILE);
        if (status == 0) {
            wlanConfigSource = WLAN_CONFIG_SOURCE_FLASH;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Using WiFi settings from flash (" WLAN_CONFIG_FILE ")");
            return 0;
        }
        if (status == -2)
            retval = -2;
    }

    return retval;
}


static bool ReadFileToString(const std::string &fn, std::string &content)
{
    FILE* pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL)
        return false;

    content.clear();
    char buf[128];
    size_t len;
    while ((len = fread(buf, 1, sizeof(buf), pFile)) > 0) {
        content.append(buf, len);
    }
    bool ok = (ferror(pFile) == 0);
    fclose(pFile);
    return ok;
}


/* Write a WiFi settings file without leaving a half written file behind:
 * write a temporary file, sync it, then replace fn with it */
static bool WriteWlanFileSafely(const std::string &fn, const std::string &content)
{
    std::string tmpfn = fn + ".tmp";

    FILE* pFile = fopen(tmpfn.c_str(), "w");
    if (pFile == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to open file " + tmpfn + " (write)");
        return false;
    }

    bool ok = (fwrite(content.data(), 1, content.size(), pFile) == content.size());
    ok = (fflush(pFile) == 0) && ok;
    ok = (fsync(fileno(pFile)) == 0) && ok;
    ok = (fclose(pFile) == 0) && ok;
    if (!ok) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to write file " + tmpfn);
        unlink(tmpfn.c_str());
        return false;
    }

    if (rename(tmpfn.c_str(), fn.c_str()) != 0) {
        /* FAT does not rename onto an existing file: remove the old file first */
        unlink(fn.c_str());
        if (rename(tmpfn.c_str(), fn.c_str()) != 0) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + tmpfn + " to " + fn);
            unlink(tmpfn.c_str());
            return false;
        }
    }

    return true;
}


/* Copy the WiFi settings from the SD card into flash, then rename the SD card copy.
 * Call only after the SD card settings got an IP address. */
bool ImportWlanCardFile(void)
{
    std::string content;
    if (!ReadFileToString(WLAN_CONFIG_FILE_CARD, content) || content.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: Unable to read " WLAN_CONFIG_FILE_CARD);
        return false;
    }

    if (!WriteWlanFileSafely(WLAN_CONFIG_FILE, content)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: Unable to write " WLAN_CONFIG_FILE);
        return false;
    }

    std::string check;
    if (!ReadFileToString(WLAN_CONFIG_FILE, check) || (check != content)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: " WLAN_CONFIG_FILE " differs after writing, SD card copy left as is");
        return false;
    }

    unlink(WLAN_CONFIG_FILE_IMPORTED); // Remove an older import, if any
    if (rename(WLAN_CONFIG_FILE_CARD, WLAN_CONFIG_FILE_IMPORTED) != 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: Copied into flash, but unable to rename "
                                                WLAN_CONFIG_FILE_CARD " to " WLAN_CONFIG_FILE_IMPORTED " (imported again at next boot)");
        return false;
    }

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings imported from SD card into flash (" WLAN_CONFIG_FILE "), SD card copy renamed to "
                                           WLAN_CONFIG_FILE_IMPORTED);
    return true;
}


bool ChangeHostName(std::string fn, std::string _newhostname)
{
    if (_newhostname == wlan_config.hostname)
        return false;

    std::string line = "";
    std::vector<string> splitted;
    std::vector<string> neuesfile;
    bool found = false;

    FILE* pFile = NULL;

    fn = FormatFileName(fn);
    pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ChangeHostName: Unable to open file wlan.ini (read)"); 
        return false;
    }

    ESP_LOGD(TAG, "ChangeHostName: wlan.ini opened");

    char zw[256];
    if (fgets(zw, sizeof(zw), pFile) == NULL) {
        line = "";
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ChangeHostName: File opened, but empty or content not readable");
        fclose(pFile);
        return false;
    }
    else {
        line = std::string(zw);
    }

    while ((line.size() > 0) || !(feof(pFile)))
    {
        //ESP_LOGD(TAG, "ChangeHostName: line: %s", line.c_str());
        splitted = ZerlegeZeileWLAN(line, "=");
        splitted[0] = trim(splitted[0], " ");

        if ((splitted.size() > 1) && ((toUpper(splitted[0]) == "HOSTNAME") || (toUpper(splitted[0]) == ";HOSTNAME"))){
            line = "hostname = \"" + _newhostname + "\"\n";
            found = true;
        }

        neuesfile.push_back(line);

        if (fgets(zw, sizeof(zw), pFile) == NULL)
        {
            line = "";
        }
        else
        {
            line = std::string(zw);
        }
    }

    if (!found)
    {
        line  = "\n;++++++++++++++++++++++++++++++++++\n";
        line += "; Hostname: Name of device in network\n";
        line += "; This parameter can be configured via WebUI configuration\n";
        line += "; Default: \"watermeter\", if nothing is configured\n\n";
        line = "hostname = \"" + _newhostname + "\"\n";
        neuesfile.push_back(line);        
    }
    fclose(pFile);

    std::string content;
    for (int i = 0; i < neuesfile.size(); ++i)
    {
        //ESP_LOGD(TAG, "%s", neuesfile[i].c_str());
        content += neuesfile[i];
    }

    if (!WriteWlanFileSafely(fn, content)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ChangeHostName: Unable to write file " + fn);
        return false;
    }

    ESP_LOGD(TAG, "ChangeHostName done");

    return true;
}

#if (defined WLAN_USE_ROAMING_BY_SCANNING || (defined WLAN_USE_MESH_ROAMING && defined WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES))
bool ChangeRSSIThreshold(std::string fn, int _newrssithreshold)
{
    if (wlan_config.rssi_threshold == _newrssithreshold)
        return false;

    std::string line = "";
    std::vector<string> splitted;
    std::vector<string> neuesfile;
    bool found = false;

    FILE* pFile = NULL;

    fn = FormatFileName(fn);
    pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ChangeRSSIThreshold: Unable to open file wlan.ini (read)"); 
        return false;
    }

    ESP_LOGD(TAG, "ChangeRSSIThreshold: wlan.ini opened");

    char zw[256];
    if (fgets(zw, sizeof(zw), pFile) == NULL) {
        line = "";
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ChangeRSSIThreshold: File opened, but empty or content not readable");
        fclose(pFile);
        return false;
    }
    else {
        line = std::string(zw);
    }

    while ((line.size() > 0) || !(feof(pFile)))
    {
        ESP_LOGD(TAG, "%s", line.c_str());
        splitted = ZerlegeZeileWLAN(line, "=");
        splitted[0] = trim(splitted[0], " ");

        /* Workaround to eliminate line with typo "RSSIThreashold" or "rssi" if existing */
        if (((splitted.size() > 1) && (toUpper(splitted[0]) == "RSSITHREASHOLD")) ||
            ((splitted.size() > 1) && (toUpper(splitted[0]) == ";RSSITHREASHOLD")) ||
            ((splitted.size() > 1) && (toUpper(splitted[0]) == "RSSI")) ||
            ((splitted.size() > 1) && (toUpper(splitted[0]) == ";RSSI"))) {
            if (fgets(zw, sizeof(zw), pFile) == NULL) {
                line = "";
            }
            else {
                line = std::string(zw);
            }
            continue;
        }

        if ((splitted.size() > 1) && ((toUpper(splitted[0]) == "RSSITHRESHOLD") || (toUpper(splitted[0]) == ";RSSITHRESHOLD"))) {
            line = "RSSIThreshold = " + to_string(_newrssithreshold) + "\n";
            found = true;
        }
    
        neuesfile.push_back(line);
        
        if (fgets(zw, sizeof(zw), pFile) == NULL) {
            line = "";
        }
        else {
            line = std::string(zw);
        }
    }

    if (!found)
    {
        line  = "\n;++++++++++++++++++++++++++++++++++\n";
        line += "; WIFI Roaming:\n";
        line += "; Network assisted roaming protocol is activated by default\n";
        line += "; AP / mesh system needs to support roaming protocol 802.11k/v\n";
        line += ";\n";
        line += "; Optional feature (usually not neccessary):\n";
        line += "; RSSI Threshold for client requested roaming query (RSSI < RSSIThreshold)\n";
        line += "; Note: This parameter can be configured via WebUI configuration\n";
        line += "; Default: 0 = Disable client requested roaming query\n\n";
        line += "RSSIThreshold = " + to_string(_newrssithreshold) + "\n";
        neuesfile.push_back(line);        
    }

    fclose(pFile);

    std::string content;
    for (int i = 0; i < neuesfile.size(); ++i)
    {
        //ESP_LOGD(TAG, "%s", neuesfile[i].c_str());
        content += neuesfile[i];
    }

    if (!WriteWlanFileSafely(fn, content)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ChangeRSSIThreshold: Unable to write file " + fn);
        return false;
    }

    ESP_LOGD(TAG, "ChangeRSSIThreshold done");

    return true;
}
#endif
