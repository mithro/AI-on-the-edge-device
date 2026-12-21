#include "wlan_confirm.h"

#include <ctype.h>
#include <stdio.h>
#include <vector>


/* Split into lines, each with its '\n' (the last one may have none) */
static std::vector<std::string> SplitLines(const std::string &content)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < content.length()) {
        size_t end = content.find('\n', start);
        if (end == std::string::npos) {
            lines.push_back(content.substr(start));
            break;
        }
        lines.push_back(content.substr(start, end - start + 1));
        start = end + 1;
    }
    return lines;
}


static std::string Trim(const std::string &s)
{
    size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return "";
    size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}


static std::string Upper(std::string s)
{
    for (size_t i = 0; i < s.length(); ++i)
        s[i] = (char)toupper((unsigned char)s[i]);
    return s;
}


/* Key of a line in upper case ("" without '='). A leading ';' (comment) stays part of the key, like WlanLineKey() */
static std::string LineKey(const std::string &line)
{
    size_t pos = line.find('=');
    if (pos == std::string::npos)
        return "";
    return Upper(Trim(line.substr(0, pos)));
}


static bool IsMarkerLine(const std::string &line)
{
    if (line.compare(0, sizeof(WLAN_MARKER_COMMENT_PREFIX) - 1, WLAN_MARKER_COMMENT_PREFIX) == 0)
        return true;
    std::string key = LineKey(line);
    return (key == Upper(WLAN_KEY_UNCONFIRMED)) || (key == Upper(WLAN_KEY_READONLY_TRIED));
}


std::string WlanContentValue(const std::string &content, const char *key, bool *found)
{
    std::string wanted = Upper(key);
    std::string value;
    bool present = false;
    std::vector<std::string> lines = SplitLines(content);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (LineKey(lines[i]) != wanted)
            continue;
        std::string v = Trim(lines[i].substr(lines[i].find('=') + 1));
        if ((v.length() >= 2) && (v[0] == '"') && (v[v.length() - 1] == '"'))
            v = v.substr(1, v.length() - 2);
        value = v;
        present = true;
    }
    if (found != nullptr)
        *found = present;
    return value;
}


bool WlanContentUnconfirmed(const std::string &content)
{
    std::string value = WlanContentValue(content, WLAN_KEY_UNCONFIRMED);
    return !value.empty() && (value != "0");
}


std::string WlanContentStripMarkers(const std::string &content)
{
    std::string result;
    std::vector<std::string> lines = SplitLines(content);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!IsMarkerLine(lines[i]))
            result += lines[i];
    }
    return result;
}


std::string WlanContentMarkUnconfirmed(const std::string &content, const std::string &origin, const std::string &readonlyTried)
{
    std::string result = WlanContentStripMarkers(content);
    if (!result.empty() && (result[result.length() - 1] != '\n'))
        result += "\n";
    result += WLAN_MARKER_COMMENT_PREFIX "Not confirmed yet: removed by the device after the first connection (IP address) "
              "with these settings. Without one within 10 minutes of a boot the setup access point starts again.\n";
    result += WLAN_KEY_UNCONFIRMED " = \"" + origin + "\"\n";
    if (!readonlyTried.empty())
        result += WLAN_KEY_READONLY_TRIED " = \"" + readonlyTried + "\"\n";
    return result;
}


std::string WlanContentHash(const std::string &content)
{
    std::string stripped = WlanContentStripMarkers(content);
    uint32_t hash = 2166136261u;    // FNV-1a
    for (size_t i = 0; i < stripped.length(); ++i) {
        hash ^= (uint8_t)stripped[i];
        hash *= 16777619u;
    }
    char buf[9];
    snprintf(buf, sizeof(buf), "%08lx", (unsigned long)hash);
    return std::string(buf);
}


bool WlanReadOnlyImportAllowed(bool flashCopyExists, bool flashUnconfirmed, const std::string &flashOrigin,
                               const std::string &flashReadonlyTried, const std::string &readonlyHash)
{
    if (!flashCopyExists)
        return true;
    if (!flashUnconfirmed)
        return false;   // Confirmed settings are never replaced from the read-only partition
    if (flashOrigin == WLAN_UNCONFIRMED_SETUP)
        return false;   // Typed into the setup form and not tried yet: they get their try first
    return flashReadonlyTried != readonlyHash;
}


std::string WlanContentMarkTried(const std::string &content)
{
    if (!WlanContentUnconfirmed(content) || (WlanContentValue(content, WLAN_KEY_UNCONFIRMED) != WLAN_UNCONFIRMED_SETUP))
        return content;
    return WlanContentMarkUnconfirmed(content, WLAN_UNCONFIRMED_SETUP_TRIED, WlanContentValue(content, WLAN_KEY_READONLY_TRIED));
}


WlanUnconfirmedStep WlanUnconfirmedDecide(bool flashUnconfirmed, bool gotIP, bool ipWithFlashSettings, int64_t msSinceBoot,
                                          int64_t timeoutMs)
{
    if (!flashUnconfirmed)
        return WLAN_UNCONFIRMED_DONE;
    if (gotIP)
        return ipWithFlashSettings ? WLAN_UNCONFIRMED_CONFIRM : WLAN_UNCONFIRMED_DONE;
    if (msSinceBoot >= timeoutMs)
        return WLAN_UNCONFIRMED_START_AP;
    return WLAN_UNCONFIRMED_WAIT;
}


int64_t WlanUnconfirmedWaitMs(int64_t msSinceBoot, int64_t timeoutMs)
{
    return (msSinceBoot >= timeoutMs) ? 0 : (timeoutMs - msSinceBoot);
}
