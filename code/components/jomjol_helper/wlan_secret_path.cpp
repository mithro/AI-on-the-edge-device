#include "wlan_secret_path.h"

#include <ctype.h>
#include <string.h>


/* Matches a pattern char case-insensitively. A byte >= 0x80 matches any letter: FAT (ANSI/OEM API encoding, code page 437)
 * folds some accented letters to plain upper case ASCII when it compares short names (e.g. 0x8D "i grave" -> 'I') */
static bool wlanNameCharMatches(unsigned char c, char pattern)
{
	if (c >= 0x80)
		return (pattern >= 'A') && (pattern <= 'Z');
	return toupper(c) == pattern;
}


/* One path component (len bytes, no separator) names a file holding the WiFi / HTTP passwords? */
static bool isWlanSecretName(const char* name, size_t len)
{
	while ((len > 0) && (*name == ' ')) {	// Leading spaces
		name++;
		len--;
	}

	static const char pattern[] = "WLAN.INI";	// wlan.ini, wlan.ini.tmp, wlan.ini.bak, wlan.ini.<anything>, also "wlan.ini." (FAT ignores trailing dots / spaces)
	const size_t plen = sizeof(pattern) - 1;
	if (len >= plen) {
		size_t i = 0;
		while ((i < plen) && wlanNameCharMatches((unsigned char)name[i], pattern[i]))
			i++;
		if (i == plen)
			return true;
	}

	/* FAT 8.3 short names of these files, which FAT accepts when opening a file: WLANIN~1.TMP, and after many name
	 * collisions a hashed short name that keeps only the first 3 (FatFs: WLA~1A2B.TMP) or 2 (Windows: WL1A2B~1.TMP)
	 * characters. So any name starting with "WL" that holds a '~' counts. */
	if ((len >= 2) && wlanNameCharMatches((unsigned char)name[0], 'W') && wlanNameCharMatches((unsigned char)name[1], 'L') &&
		(memchr(name, '~', len) != NULL))
		return true;

	return false;
}


/* True if path names, or may name, one of the files holding the WiFi / HTTP passwords (wlan.ini, wlan.ini.tmp, ... in any folder).
 * Checks every path component, not only the last one, because the file systems resolve more than the plain name:
 * - FAT: '\\' is a separator, a control character ends the path, trailing dots / spaces are ignored ("wlan.ini.", "wlan.ini\\"),
 *   short names (WLANIN~1.TMP) and case-insensitive names are accepted
 * - LittleFS: "." and ".." components are resolved ("wlan.ini/.", "wlan.ini/x/..")
 * The file a path opens is always named by one of its components, so checking all of them leaves no way around it. */
bool isWlanSecretFile(const char* path)
{
	if (path == NULL)
		return false;

	const char* component = path;
	for (const char* p = path; ; p++) {
		unsigned char c = (unsigned char)*p;
		bool end = (c < ' ');	// FAT stops at any control character, '\0' included
		if (end || (c == '/') || (c == '\\')) {
			if (isWlanSecretName(component, p - component))
				return true;
			if (end)
				return false;
			component = p + 1;
		}
	}
}
