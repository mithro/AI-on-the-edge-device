#pragma once

#ifndef WLAN_CONFIRM_H
#define WLAN_CONFIRM_H

/* Unconfirmed WiFi settings in the flash copy of wlan.ini (fork, docs-fork/wifi-in-flash.md).
 *
 * WiFi settings that reach flash without a trial connection (the setup access point form, a wlan.ini copied from the
 * card's read-only partition) carry a marker block at the end of the flash wlan.ini:
 *
 *   ; [device] ...comment...
 *   unconfirmed = "setup"            (or "card")
 *   readonly_card_tried = "1a2b3c4d" (optional: hash of the read-only card wlan.ini already copied over unconfirmed settings)
 *
 * The marker lives in the file it describes, so it is written and removed atomically with the settings (temporary file
 * + rename) and can never get out of step with them: a power cut, an NVS erase, an erased settings partition or settings
 * replaced by the card import all leave the right state. The wlan.ini parser ignores both keys. The device removes the
 * block after the first IP address with these settings (they are confirmed then).
 *
 * Pure functions only (no ESP-IDF, no file access): host tested in test/host. */

#include <string>
#include <stdint.h>

#define WLAN_MARKER_COMMENT_PREFIX  "; [device] "
#define WLAN_KEY_UNCONFIRMED        "unconfirmed"
#define WLAN_KEY_READONLY_TRIED     "readonly_card_tried"
#define WLAN_UNCONFIRMED_SETUP      "setup"     // Written by the setup access point form, not tried yet
#define WLAN_UNCONFIRMED_SETUP_TRIED "setup-tried"  // Setup form settings that got no IP within the time limit of a boot
#define WLAN_UNCONFIRMED_CARD       "card"      // Copied from the card's read-only partition (config_seed/ or a stock card)

/* Value of the last uncommented line with this key (case-insensitive), spaces and quotes stripped. found: key present */
std::string WlanContentValue(const std::string &content, const char *key, bool *found = nullptr);

/* The content has the unconfirmed marker (a non-empty value other than "0") */
bool WlanContentUnconfirmed(const std::string &content);

/* The content without the marker block (its comment line and both keys); everything else byte for byte */
std::string WlanContentStripMarkers(const std::string &content);

/* The content (old markers removed, a final '\n' added if missing) with a new marker block for origin.
 * readonlyTried: "" for none */
std::string WlanContentMarkUnconfirmed(const std::string &content, const std::string &origin, const std::string &readonlyTried);

/* 8 hex digits (FNV-1a) of the content without its marker block: identifies a read-only card wlan.ini */
std::string WlanContentHash(const std::string &content);

/* May a wlan.ini from the card's read-only partition (hash readonlyHash) be copied into flash?
 * Yes if there is no flash copy, or the flash copy is unconfirmed, has had its try and this read-only file was not copied
 * over unconfirmed settings before (flashReadonlyTried differs). flashOrigin: the flash copy's unconfirmed value.
 * Settings typed into the setup form (WLAN_UNCONFIRMED_SETUP) have not had their try yet (no boot with them reached the
 * time limit): never replaced before they had it (WlanContentMarkTried() then makes them WLAN_UNCONFIRMED_SETUP_TRIED).
 * The readonlyTried rule keeps settings entered in the setup access point after a read-only card wlan.ini failed: the same
 * card does not overwrite them again at every boot. */
bool WlanReadOnlyImportAllowed(bool flashCopyExists, bool flashUnconfirmed, const std::string &flashOrigin,
                               const std::string &flashReadonlyTried, const std::string &readonlyHash);

/* The flash content after its unconfirmed settings got no IP address within the time limit of a boot: setup form settings
 * (WLAN_UNCONFIRMED_SETUP) become WLAN_UNCONFIRMED_SETUP_TRIED (readonly_card_tried kept). Any other content is returned
 * unchanged (nothing to write). */
std::string WlanContentMarkTried(const std::string &content);

/* What to do about unconfirmed WiFi settings in flash, decided after each wait */
enum WlanUnconfirmedStep {
    WLAN_UNCONFIRMED_WAIT,      // No IP yet, time left: wait (up to WlanUnconfirmedWaitMs)
    WLAN_UNCONFIRMED_CONFIRM,   // Got an IP with the flash settings: remove the marker
    WLAN_UNCONFIRMED_DONE,      // Nothing (left) to do: confirmed, or another source (SD card, WiFi driver) got the IP
    WLAN_UNCONFIRMED_START_AP   // No IP within the time limit: start the setup access point again
};

/* flashUnconfirmed: the flash copy (still) has the marker. gotIP: the station got an IP address this boot.
 * ipWithFlashSettings: the settings that got it are the flash copy's. msSinceBoot / timeoutMs: time since boot and the limit */
WlanUnconfirmedStep WlanUnconfirmedDecide(bool flashUnconfirmed, bool gotIP, bool ipWithFlashSettings, int64_t msSinceBoot,
                                          int64_t timeoutMs);

/* Time to wait for an IP before deciding again (0 when the limit is reached) */
int64_t WlanUnconfirmedWaitMs(int64_t msSinceBoot, int64_t timeoutMs);

#endif // WLAN_CONFIRM_H
