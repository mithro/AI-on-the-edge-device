// Host tests for isWlanSecretFile() (jomjol_helper/wlan_secret_path.cpp) and
// server_path_protected() / server_path_in_img_tmp() (server_path.cpp): the paths the web
// server must never serve (wlan.ini, its copies and every name FAT or LittleFS may resolve to
// one of them) and must never write or delete.
#include <cstdio>
#include <string>

#include "server_path.h"
#include "wlan_secret_path.h"

static int g_checks = 0, g_failures = 0;
#define CHECK(cond)                                                                   \
    do {                                                                              \
        g_checks++;                                                                   \
        if (!(cond)) {                                                                \
            g_failures++;                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                             \
    } while (0)

// Secret: never served, never written, never deleted
#define SECRET(path)                                                                  \
    do {                                                                              \
        CHECK(isWlanSecretFile(path));                                                \
        CHECK(server_path_protected(path));                                           \
        CHECK(!server_path_in_img_tmp(path));                                         \
    } while (0)

static void test_wlan_secret_names(void)
{
    // Plain names, both copies, in any folder
    SECRET("/sdcard/wlan.ini");
    SECRET("/sdcard/config/wlan.ini");
    SECRET("/sdcard/img/tmp/wlan.ini");
    SECRET("wlan.ini");
    // Temporary / backup files of WriteWlanFileSafely() and any other suffix
    SECRET("/sdcard/wlan.ini.tmp");
    SECRET("/sdcard/wlan.ini.bak");
    SECRET("/sdcard/config/wlan.ini.tmp");
    SECRET("/sdcard/config/wlan.ini.bak");
    SECRET("/sdcard/wlan.ini.anything");
    // Case: FAT and the check ignore it
    SECRET("/sdcard/WLAN.INI");
    SECRET("/sdcard/Wlan.Ini");
    SECRET("/SDCARD/CONFIG/WLAN.INI.BAK");
    // Double and trailing separators
    SECRET("/sdcard//wlan.ini");
    SECRET("//sdcard///config//wlan.ini");
    SECRET("/sdcard/wlan.ini/");
    SECRET("/sdcard/config//wlan.ini.tmp");
    // Trailing dots / spaces (FAT ignores them), leading spaces
    SECRET("/sdcard/wlan.ini.");
    SECRET("/sdcard/wlan.ini...");
    SECRET("/sdcard/wlan.ini ");
    SECRET("/sdcard/wlan.ini . ");
    SECRET("/sdcard/ wlan.ini");
    SECRET("/sdcard/config/wlan.ini. ");
    // '..' and '.' components: the file is named by one of the components
    SECRET("/sdcard/wlan.ini/..");
    SECRET("/sdcard/wlan.ini/.");
    SECRET("/sdcard/x/../wlan.ini");
    SECRET("/sdcard/config/../wlan.ini");
    SECRET("/sdcard/wlan.ini/x/..");
    // FAT separators and terminators other than '/'
    SECRET("/sdcard\\wlan.ini");
    SECRET("/sdcard/config\\wlan.ini.bak");
    SECRET("/sdcard/wlan.ini\\");
    SECRET("/sdcard/wlan.ini\x01x");
    SECRET("/sdcard/wlan.ini\t");
    // FAT 8.3 short names: numbered, and hashed after many collisions (FatFs keeps 3, Windows 2 characters)
    SECRET("/sdcard/WLANIN~1.INI");
    SECRET("/sdcard/wlanin~1.ini");
    SECRET("/sdcard/WLANIN~2.TMP");
    SECRET("/sdcard/config/WLANIN~1.BAK");
    SECRET("/sdcard/WLA~1A2B.TMP");
    SECRET("/sdcard/WL1A2B~1.BAK");
    SECRET("/sdcard/WLANIN~1.INI.");
    // A byte >= 0x80 matches any letter (FAT code page case folding)
    SECRET("/sdcard/wl\x8D" "n.ini");
    SECRET("/sdcard/w\xC4" "an.ini");
    // A folder named like the file: the path may resolve to it
    SECRET("/sdcard/wlan.ini/config.ini");
}

static void test_percent_literal(void)
{
    // The handlers URL-decode before they check: what reaches the file system is checked. A literal
    // "%2F" left in a path is part of a name on FAT and LittleFS, not a separator.
    SECRET("/sdcard/wlan.ini%2Fx");          // the component still starts with wlan.ini
    SECRET("/sdcard/x/wlan.ini%00");
    CHECK(!isWlanSecretFile("/sdcard/img/tmp/x%2Fwlan.ini"));   // one name "x%2Fwlan.ini": another file
    CHECK(!server_path_protected("/sdcard/img/tmp/x%2Fwlan.ini"));
    // Decoded, the same request names the file
    SECRET("/sdcard/x/wlan.ini");
}

static void test_not_secret(void)
{
    // Other files stay readable / writable where the storage rules allow it
    CHECK(!isWlanSecretFile("/sdcard/config/config.ini"));
    CHECK(!isWlanSecretFile("/sdcard/firmware/firmware.bin"));
    CHECK(!isWlanSecretFile("/sdcard/wlan.in"));
    CHECK(!isWlanSecretFile("/sdcard/mywlan.ini"));
    CHECK(!isWlanSecretFile("/sdcard/wlan_ini"));
    CHECK(!isWlanSecretFile("/sdcard/w.ini"));
    CHECK(!isWlanSecretFile(""));
    CHECK(!isWlanSecretFile(nullptr));
    CHECK(server_path_protected(nullptr));
    CHECK(!server_path_protected("/sdcard/config/config.ini"));
    CHECK(!server_path_protected("/sdcard/firmware/firmware.bin"));
    CHECK(server_path_in_img_tmp("/sdcard/img/tmp/ref0.jpg"));
}

static void test_ambiguous_and_storage(void)
{
    // Names that may resolve to another file than they read are protected (not secret)
    CHECK(server_path_protected("/sdcard/log/../config/config.ini"));
    CHECK(server_path_protected("/sdcard/img/tmp/./x.jpg"));
    CHECK(server_path_protected("/sdcard/MANIFE~1.TXT"));
    CHECK(server_path_protected("/sdcard/img/tmp\\x.jpg"));
    CHECK(server_path_protected("/sdcard/img/tmp/\x81.jpg"));
    // Storage rules (storage_path_protected) on the normalised path
    CHECK(server_path_protected("/sdcard"));
    CHECK(server_path_protected("/sdcard/"));
    CHECK(server_path_protected("/SDCARD//LOG/manifest.txt"));
    CHECK(server_path_protected("/sdcard/log./message"));
    CHECK(server_path_protected("/sdcard/ro/html/index.html"));
    CHECK(server_path_protected("/sdcard/img/manifest.txt"));
    CHECK(server_path_protected("/sdcard/img/tmp/ALIGNPAD.SYS"));
    CHECK(server_path_protected("/sdcard/ALIGNPAD.SYS. "));
    CHECK(!server_path_protected("/sdcard/img/tmp/x.jpg"));
    CHECK(!server_path_in_img_tmp("/sdcard/img/tmp"));
    CHECK(!server_path_in_img_tmp("/sdcard/img/x.jpg"));
}

int main()
{
    test_wlan_secret_names();
    test_percent_literal();
    test_not_secret();
    test_ambiguous_and_storage();
    printf("server path tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
