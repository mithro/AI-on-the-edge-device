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

// Reading over HTTP (GET /fileserver/...): refused (never served or listed) and sensitive (Host check,
// no "Access-Control-Allow-Origin: *")
#define READ_REFUSED(path)                                                            \
    do {                                                                              \
        CHECK(server_path_read_refused(path));                                        \
        CHECK(server_path_read_sensitive(path));                                      \
    } while (0)
#define READ_SENSITIVE(path)                                                          \
    do {                                                                              \
        CHECK(!server_path_read_refused(path));                                       \
        CHECK(server_path_read_sensitive(path));                                      \
    } while (0)
#define READ_PLAIN(path)                                                              \
    do {                                                                              \
        CHECK(!server_path_read_refused(path));                                       \
        CHECK(!server_path_read_sensitive(path));                                     \
    } while (0)

static void test_read_rules(void)
{
    // The seed of the settings partition on the read-only card partition 1, and a stock card's config/
    READ_REFUSED("/sdcard/ro/config_seed");
    READ_REFUSED("/sdcard/ro/config_seed/");
    READ_REFUSED("/sdcard/ro/config_seed/config.ini");
    READ_REFUSED("/sdcard/ro/config_seed/certs/client.key");
    READ_REFUSED("/SDCARD/RO/CONFIG_SEED/CONFIG.INI");
    READ_REFUSED("/sdcard//ro///config_seed/config.ini");
    READ_REFUSED("/sdcard/ro/config_seed./config.ini");
    READ_REFUSED("/sdcard/ro/config_seed /config.ini");
    READ_REFUSED("/sdcard/ro/CONFIG~1/config.ini");             // FAT short name of config_seed
    READ_REFUSED("/sdcard/ro/x/../config_seed/config.ini");
    READ_REFUSED("/sdcard/ro/./config_seed/");
    READ_REFUSED("/sdcard/ro\\config_seed\\config.ini");
    READ_REFUSED("/sdcard/ro/config/config.ini");
    READ_REFUSED("/sdcard/ro/config/");
    // wlan.ini anywhere
    READ_REFUSED("/sdcard/ro/wlan.ini");
    READ_REFUSED("/sdcard/config/wlan.ini");
    READ_REFUSED("/sdcard/config/wlan.ini.bak");
    READ_REFUSED("/sdcard/wlan.ini");
    READ_REFUSED(nullptr);
    // The settings partition: readable, with the Host check
    READ_SENSITIVE("/sdcard/config/config.ini");
    READ_SENSITIVE("/sdcard/config/");
    READ_SENSITIVE("/sdcard/config");
    READ_SENSITIVE("/sdcard/CONFIG/Config.ini");
    READ_SENSITIVE("/sdcard//config/certs/client.key");
    // Everything else: as before
    READ_PLAIN("/sdcard/");
    READ_PLAIN("/sdcard/ro/");
    READ_PLAIN("/sdcard/ro/html/index.html");
    READ_PLAIN("/sdcard/ro/models/dig-cont.tflite");
    READ_PLAIN("/sdcard/ro/config_seedx/a");
    READ_PLAIN("/sdcard/ro/configs/a");
    READ_PLAIN("/sdcard/log/manifest.txt");
    READ_PLAIN("/sdcard/img/tmp/ref0.jpg");
    READ_PLAIN("/sdcard/configx/a");
    READ_PLAIN("/sdcard/x/config/config.ini");
}

// /editflow?task=copy and ?task=cutref: only the setup work folder and the markers in /config
static void test_editflow_rules(void)
{
    // Plain *.jpg directly in /sdcard/config
    CHECK(server_path_config_jpg("/sdcard/config/ref0.jpg"));
    CHECK(server_path_config_jpg("/sdcard/config/ref0_org.jpg"));
    CHECK(server_path_config_jpg("/sdcard/config/reference.jpg"));
    CHECK(server_path_config_jpg("/sdcard/config/Ref1.JPG"));
    CHECK(!server_path_config_jpg("/sdcard/config/config.ini"));
    CHECK(!server_path_config_jpg("/sdcard/config/model.tflite"));
    CHECK(!server_path_config_jpg("/sdcard/config/ref0.jpg.tmp"));
    CHECK(!server_path_config_jpg("/sdcard/config/.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/config/.x.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/config/ x.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/config/ref0.jpg."));
    CHECK(!server_path_config_jpg("/sdcard/config/ref0.jpg "));
    CHECK(!server_path_config_jpg("/sdcard/config/certs/a.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/config/../ref0.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/config//ref0.jpg"));
    CHECK(!server_path_config_jpg("/sdcard//config/ref0.jpg"));     // card partition 2, not flash
    CHECK(!server_path_config_jpg("/SDCARD/CONFIG/ref0.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/config/REF0~1.JPG"));
    CHECK(!server_path_config_jpg("/sdcard/config/ref\\0.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/config/wlan.ini.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/config/"));
    CHECK(!server_path_config_jpg("/sdcard/ref0.jpg"));
    CHECK(!server_path_config_jpg("/sdcard/img/tmp/ref0.jpg"));
    CHECK(!server_path_config_jpg(nullptr));

    // copy: the pages' alignment marker copies (img/tmp -> config), and img/tmp -> img/tmp
    // edit_reference.html stages the new reference image in img/tmp and copies it over /config/reference.jpg
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/reference.jpg", "/sdcard/config/reference.jpg") ==
          SERVER_PATH_COPY_CARD);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/ref0.jpg", "/sdcard/config/ref0.jpg") == SERVER_PATH_COPY_CARD);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/ref1_org.jpg", "/sdcard/config/ref1_org.jpg") ==
          SERVER_PATH_COPY_CARD);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/ref_zw.jpg", "/sdcard/img/tmp/x.jpg") == SERVER_PATH_COPY_CARD);
    // config.ini only from its temporary upload, flash only
    CHECK(server_path_editflow_copy(SERVER_PATH_CONFIG_INI_NEW, SERVER_PATH_CONFIG_INI) == SERVER_PATH_COPY_CONFIG_INI);
    CHECK(server_path_editflow_copy("/sdcard/config/config.ini.new", "/sdcard/config/config.ini") ==
          SERVER_PATH_COPY_CONFIG_INI);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/config.ini", "/sdcard/config/config.ini") ==
          SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/config/config.ini.new", "/sdcard/config/wlan.ini") ==
          SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/config/config.ini.new", "/sdcard/config/Config.ini") ==
          SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/config/config.ini", "/sdcard/config/config.ini.new") ==
          SERVER_PATH_COPY_REFUSED);
    // Sources other than img/tmp: refused (no page copies out of /config any more)
    CHECK(server_path_editflow_copy("/sdcard/config/ref0.jpg", "/sdcard/img/tmp/ref0.jpg") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/config/config.ini", "/sdcard/img/tmp/x.jpg") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/config/wlan.ini", "/sdcard/img/tmp/x") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/wlan.ini", "/sdcard/img/tmp/x") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/log/manifest.txt", "/sdcard/img/tmp/x") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/ro/config_seed/config.ini", "/sdcard/img/tmp/x") ==
          SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard//img/tmp/x.jpg", "/sdcard/config/ref0.jpg") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/../manifest.txt", "/sdcard/img/tmp/x") ==
          SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/", "/sdcard/config/ref0.jpg") == SERVER_PATH_COPY_REFUSED);
    // Targets other than img/tmp or a plain *.jpg in /config: refused
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/config/config.ini") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/config/wlan.ini") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/config/model.tflite") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/img/tmp/wlan.ini") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/img/tmp/ALIGNPAD.SYS") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/img/manifest.txt") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/log/x.jpg") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/x.jpg") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard//img/tmp/x.jpg") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/ro/html/index.html") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", "/sdcard/config/../wlan.ini.jpg") ==
          SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy(nullptr, "/sdcard/img/tmp/x") == SERVER_PATH_COPY_REFUSED);
    CHECK(server_path_editflow_copy("/sdcard/img/tmp/x", nullptr) == SERVER_PATH_COPY_REFUSED);

    // cutref: the page cuts the markers out of /config/reference.jpg into img/tmp
    CHECK(server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/img/tmp/ref0.jpg",
                                      "/sdcard/img/tmp/ref0_org.jpg"));
    CHECK(server_path_editflow_cutref("/sdcard/img/tmp/reference.jpg", "/sdcard/img/tmp/ref1.jpg",
                                      "/sdcard/img/tmp/ref1_org.jpg"));
    // never into /config (the page copies the markers there with the copy task)
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/config/ref0.jpg",
                                       "/sdcard/config/ref0_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/img/tmp/ref0.jpg",
                                       "/sdcard/config/ref0_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/config/ref0.jpg",
                                       "/sdcard/img/tmp/ref0_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/img/tmp/reference.jpg", "/sdcard/config/reference.jpg",
                                       "/sdcard/config/reference_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard//img/tmp/ref0.jpg",
                                       "/sdcard//img/tmp/ref0_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/img/tmp/ref0.jpg", nullptr));
    CHECK(!server_path_editflow_cutref("/sdcard/config/config.ini", "/sdcard/img/tmp/ref0.jpg",
                                       "/sdcard/img/tmp/ref0_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/log/x.jpg", "/sdcard/img/tmp/ref0.jpg", "/sdcard/img/tmp/ref0_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/config/config.ini",
                                       "/sdcard/config/config_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/img/tmp/ref0.jpg",
                                       "/sdcard/log/ref0_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/img/tmp/wlan.ini",
                                       "/sdcard/img/tmp/wlan_org.jpg"));
    CHECK(!server_path_editflow_cutref("/sdcard/config/reference.jpg", "/sdcard/img/x.jpg", "/sdcard/img/x_org.jpg"));
    CHECK(!server_path_editflow_cutref(nullptr, "/sdcard/img/tmp/a.jpg", "/sdcard/img/tmp/a_org.jpg"));
}

// Folder removal (delete handler, rmdir of an empty folder): mount roots and needed folders refused
static void test_rmdir_rules(void)
{
    // Mount roots
    CHECK(server_path_rmdir_refused("/sdcard"));
    CHECK(server_path_rmdir_refused("/sdcard/"));
    CHECK(server_path_rmdir_refused("/sdcard/ro"));
    CHECK(server_path_rmdir_refused("/sdcard/img"));
    CHECK(server_path_rmdir_refused("/sdcard/config"));
    CHECK(server_path_rmdir_refused("/sdcard/config/"));
    CHECK(server_path_rmdir_refused("/SDCARD/Config"));
    CHECK(server_path_rmdir_refused("/sdcard//config"));
    CHECK(server_path_rmdir_refused("/sdcard/config."));
    CHECK(server_path_rmdir_refused("/sdcard/config. ."));
    CHECK(server_path_rmdir_refused(" /sdcard/ config"));
    // The settings folder itself is writable (its files may be deleted), its mount root is not removable
    CHECK(!server_path_protected("/sdcard/config"));
    // Needed folders the protection rules leave writable
    CHECK(!server_path_protected("/sdcard/img/tmp"));
    CHECK(server_path_rmdir_refused("/sdcard/img/tmp"));
    CHECK(server_path_rmdir_refused("/sdcard/IMG/TMP/"));
    CHECK(server_path_rmdir_refused("/sdcard/img/tmp.."));
    CHECK(!server_path_protected("/sdcard/firmware"));
    CHECK(server_path_rmdir_refused("/sdcard/firmware"));
    CHECK(server_path_rmdir_refused("/sdcard/FIRMWARE "));
    CHECK(server_path_rmdir_refused("/sdcard/config/certs"));
    CHECK(server_path_rmdir_refused("/sdcard/config/Certs/"));
    // Slot folders and the read-only partition (server_path_protected)
    CHECK(server_path_rmdir_refused("/sdcard/log"));
    CHECK(server_path_rmdir_refused("/sdcard/log/message"));
    CHECK(server_path_rmdir_refused("/sdcard/log/data/000"));
    CHECK(server_path_rmdir_refused("/sdcard/img/raw"));
    CHECK(server_path_rmdir_refused("/sdcard/img/raw/000"));
    CHECK(server_path_rmdir_refused("/sdcard/ro/html"));
    CHECK(server_path_rmdir_refused("/sdcard/ro/config_seed"));
    // Ambiguous names and NULL
    CHECK(server_path_rmdir_refused("/sdcard/CONFIG~1"));
    CHECK(server_path_rmdir_refused("/sdcard/x/.."));
    CHECK(server_path_rmdir_refused("/sdcard/img/tmp/../../config"));
    CHECK(server_path_rmdir_refused("/sdcard\\config"));
    CHECK(server_path_rmdir_refused("/sdcard/\x81"));
    CHECK(server_path_rmdir_refused(nullptr));
    // wlan.ini (a folder of that name too)
    CHECK(server_path_rmdir_refused("/sdcard/wlan.ini"));
    // Other folders may be removed (when empty)
    CHECK(!server_path_rmdir_refused("/sdcard/backup"));
    CHECK(!server_path_rmdir_refused("/sdcard/firmware/old"));
    CHECK(!server_path_rmdir_refused("/sdcard/firmwareold"));
    CHECK(!server_path_rmdir_refused("/sdcard/config/sub"));
    CHECK(!server_path_rmdir_refused("/sdcard/config/certs/old"));
    CHECK(!server_path_rmdir_refused("/sdcard/img/tmp/sub"));
    CHECK(!server_path_rmdir_refused("/sdcard/html"));
    CHECK(!server_path_rmdir_refused("/sdcard/configx"));
}

// Names the listing may put into the Delete form action unencoded (server_path_name_safe_for_form)
static void test_name_safe_for_form(void)
{
    CHECK(server_path_name_safe_for_form("config.ini"));
    CHECK(server_path_name_safe_for_form("ref0_org.jpg"));
    CHECK(server_path_name_safe_for_form("backup"));
    CHECK(server_path_name_safe_for_form("a-b_c.d~1+x=y,z;(1)!@$"));
    CHECK(server_path_name_safe_for_form("x"));
    CHECK(!server_path_name_safe_for_form(nullptr));
    CHECK(!server_path_name_safe_for_form(""));
    CHECK(!server_path_name_safe_for_form("a#b"));
    CHECK(!server_path_name_safe_for_form("a?b"));
    CHECK(!server_path_name_safe_for_form("a%2Fb"));
    CHECK(!server_path_name_safe_for_form("a\"b"));
    CHECK(!server_path_name_safe_for_form("a&b"));
    CHECK(!server_path_name_safe_for_form("<b>"));
    CHECK(!server_path_name_safe_for_form("a>b"));
    CHECK(!server_path_name_safe_for_form("it's"));
    CHECK(!server_path_name_safe_for_form("my file.txt"));
    CHECK(!server_path_name_safe_for_form(" "));
    CHECK(!server_path_name_safe_for_form("#"));
    CHECK(!server_path_name_safe_for_form("end?"));
    // allowlist: every other character is refused too
    CHECK(server_path_name_safe_for_form("AZaz09._-+=,;()!@$~:"));
    CHECK(!server_path_name_safe_for_form("a`b"));
    CHECK(!server_path_name_safe_for_form("a{b"));
    CHECK(!server_path_name_safe_for_form("a}b"));
    CHECK(!server_path_name_safe_for_form("a^b"));
    CHECK(!server_path_name_safe_for_form("a[b"));
    CHECK(!server_path_name_safe_for_form("a]b"));
    CHECK(!server_path_name_safe_for_form("a|b"));
    CHECK(!server_path_name_safe_for_form("a\\b"));
    CHECK(!server_path_name_safe_for_form("a/b"));
    CHECK(!server_path_name_safe_for_form("a*b"));
    CHECK(!server_path_name_safe_for_form("a\tb"));
    CHECK(!server_path_name_safe_for_form("a\nb"));
    CHECK(!server_path_name_safe_for_form("a\x7f" "b"));
    CHECK(!server_path_name_safe_for_form("caf\xc3\xa9.jpg"));   // UTF-8 (non-ASCII)
    CHECK(!server_path_name_safe_for_form("\xff"));
    // exhaustive: every one-byte name 1-255 is accepted exactly when the byte is
    // an ASCII letter or digit or one of . _ - + = , ; ( ) ! @ $ ~ :
    const std::string allowed = "._-+=,;()!@$~:";
    int mismatches = 0;
    for (int b = 1; b <= 255; b++) {
        const bool expect = (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') ||
                            allowed.find((char)b) != std::string::npos;
        const char name[2] = {(char)b, '\0'};
        const bool got = server_path_name_safe_for_form(name);
        if (got != expect) {
            fprintf(stderr, "server_path_name_safe_for_form: byte 0x%02x gave %d, expected %d\n", b, got, expect);
            mismatches++;
        }
    }
    CHECK(mismatches == 0);
}

// HTML escaping of listing names (server_path_html_escape)
static void test_html_escape(void)
{
    CHECK(server_path_html_escape("") == "");
    CHECK(server_path_html_escape("config.ini") == "config.ini");
    CHECK(server_path_html_escape("a-b_c.d~1+x=y,z;(1)!@$:") == "a-b_c.d~1+x=y,z;(1)!@$:");
    CHECK(server_path_html_escape("<script>") == "&lt;script&gt;");
    CHECK(server_path_html_escape("a&b") == "a&amp;b");
    CHECK(server_path_html_escape("\"x\"") == "&quot;x&quot;");
    CHECK(server_path_html_escape("it's") == "it&#39;s");
    CHECK(server_path_html_escape("&amp;") == "&amp;amp;");
    CHECK(server_path_html_escape("my file #1?%.txt") == "my file #1?%.txt");
    CHECK(server_path_html_escape("caf\xc3\xa9") == "caf\xc3\xa9");
    CHECK(server_path_html_escape("\"><img src=x onerror=alert(1)>") ==
          "&quot;&gt;&lt;img src=x onerror=alert(1)&gt;");
}

int main()
{
    test_wlan_secret_names();
    test_percent_literal();
    test_not_secret();
    test_ambiguous_and_storage();
    test_read_rules();
    test_editflow_rules();
    test_rmdir_rules();
    test_rmdir_rules();   // again: the kept folders are normalised once, on the first call
    test_name_safe_for_form();
    test_html_escape();
    printf("server path tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
