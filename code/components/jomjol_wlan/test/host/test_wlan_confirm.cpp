// Host tests for wlan_confirm.cpp: the unconfirmed WiFi settings marker in the flash wlan.ini and its decisions.
#include <stdio.h>
#include <string.h>

#include <string>

#include "wlan_confirm.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_failures++;                                                        \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

#define CHECK_STR(a, b)                                                                  \
    do {                                                                                 \
        g_checks++;                                                                      \
        std::string _a = (a), _b = (b);                                                  \
        if (_a != _b) {                                                                  \
            g_failures++;                                                                \
            fprintf(stderr, "%s:%d: expected\n  [%s]\ngot\n  [%s]\n", __FILE__, __LINE__, \
                    _b.c_str(), _a.c_str());                                             \
        }                                                                                \
    } while (0)

static const std::string kForm =
    ";++++++++++++++++++++++++++++++++++\n"
    "; AI on the edge - WLAN configuration\n"
    "ssid = \"MyNet\"\n"
    "password = \"secret123\"\n"
    ";hostname = \"watermeter\"\n"
    "RSSIThreshold = 0\n";

static void test_value(void)
{
    bool found = false;
    CHECK_STR(WlanContentValue(kForm, "ssid", &found), "MyNet");
    CHECK(found);
    CHECK_STR(WlanContentValue(kForm, "SSID"), "MyNet");
    CHECK_STR(WlanContentValue(kForm, "hostname", &found), "");     // Commented out
    CHECK(!found);
    CHECK_STR(WlanContentValue(kForm, "RSSIThreshold"), "0");
    CHECK_STR(WlanContentValue("a = 1\na = \"2\"\n", "a"), "2");     // Last one wins
    CHECK_STR(WlanContentValue("  Key  =  \"v w\"  \r\n", "key"), "v w");
    CHECK_STR(WlanContentValue("key=\"\"", "key", &found), "");
    CHECK(found);
    CHECK_STR(WlanContentValue("", "key", &found), "");
    CHECK(!found);
    CHECK_STR(WlanContentValue("no equals sign\n", "no equals sign"), "");
}

static void test_unconfirmed(void)
{
    CHECK(!WlanContentUnconfirmed(kForm));
    CHECK(WlanContentUnconfirmed(kForm + "unconfirmed = \"setup\"\n"));
    CHECK(WlanContentUnconfirmed(kForm + "UNCONFIRMED=card"));
    CHECK(!WlanContentUnconfirmed(kForm + "unconfirmed = \"0\"\n"));
    CHECK(!WlanContentUnconfirmed(kForm + "unconfirmed = \"\"\n"));
    CHECK(!WlanContentUnconfirmed(kForm + ";unconfirmed = \"setup\"\n"));      // Commented out
    CHECK(!WlanContentUnconfirmed(kForm + "; [device] unconfirmed setup\n"));  // Comment without '='
}

static void test_mark_strip(void)
{
    std::string marked = WlanContentMarkUnconfirmed(kForm, WLAN_UNCONFIRMED_SETUP, "");
    CHECK(WlanContentUnconfirmed(marked));
    CHECK_STR(WlanContentValue(marked, WLAN_KEY_UNCONFIRMED), "setup");
    bool found = true;
    WlanContentValue(marked, WLAN_KEY_READONLY_TRIED, &found);
    CHECK(!found);
    CHECK(marked.compare(0, kForm.length(), kForm) == 0);    // Appended, the settings unchanged
    CHECK_STR(WlanContentStripMarkers(marked), kForm);       // Round trip, byte for byte
    CHECK_STR(WlanContentValue(marked, "ssid"), "MyNet");    // The settings still parse the same
    CHECK_STR(WlanContentValue(marked, "password"), "secret123");

    // Marking again replaces the old block (no second block, no growing file)
    std::string again = WlanContentMarkUnconfirmed(marked, WLAN_UNCONFIRMED_CARD, "0123abcd");
    CHECK_STR(WlanContentStripMarkers(again), kForm);
    CHECK_STR(WlanContentValue(again, WLAN_KEY_UNCONFIRMED), "card");
    CHECK_STR(WlanContentValue(again, WLAN_KEY_READONLY_TRIED), "0123abcd");
    size_t first = again.find(WLAN_MARKER_COMMENT_PREFIX);
    CHECK(first != std::string::npos);
    CHECK(again.find(WLAN_MARKER_COMMENT_PREFIX, first + 1) == std::string::npos);
    CHECK_STR(WlanContentMarkUnconfirmed(again, WLAN_UNCONFIRMED_CARD, "0123abcd"), again);

    // No final newline: one is added before the block
    std::string noNl = "ssid = \"x\"";
    std::string m = WlanContentMarkUnconfirmed(noNl, WLAN_UNCONFIRMED_SETUP, "");
    CHECK_STR(WlanContentStripMarkers(m), noNl + "\n");
    CHECK_STR(WlanContentValue(m, "ssid"), "x");

    // Empty content
    std::string e = WlanContentMarkUnconfirmed("", WLAN_UNCONFIRMED_SETUP, "");
    CHECK(WlanContentUnconfirmed(e));
    CHECK_STR(WlanContentStripMarkers(e), "");

    // CRLF files (written on a PC): other lines kept as they are
    std::string crlf = "ssid = \"A\"\r\npassword = \"B\"\r\n";
    std::string mc = WlanContentMarkUnconfirmed(crlf + "Unconfirmed = setup\r\n", WLAN_UNCONFIRMED_CARD, "");
    CHECK_STR(WlanContentStripMarkers(mc), crlf);
    CHECK_STR(WlanContentValue(mc, WLAN_KEY_UNCONFIRMED), "card");

    // Strip leaves commented-out keys and other comments alone
    std::string other = ";unconfirmed = 1\n; device notes\nssid=a\n";
    CHECK_STR(WlanContentStripMarkers(other), other);
}

static void test_hash(void)
{
    std::string h = WlanContentHash(kForm);
    CHECK(h.length() == 8);
    CHECK(h.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK_STR(WlanContentHash(kForm), h);
    CHECK(WlanContentHash(kForm + "x") != h);
    CHECK_STR(WlanContentHash(WlanContentMarkUnconfirmed(kForm, WLAN_UNCONFIRMED_CARD, "deadbeef")), h);  // Markers ignored
    CHECK_STR(WlanContentHash(""), "811c9dc5");    // FNV-1a offset basis
}

static void test_readonly_import(void)
{
    // No flash copy: always
    CHECK(WlanReadOnlyImportAllowed(false, false, "", "", "11111111"));
    // Confirmed flash copy: never (a stock card in the slot never replaces proven settings)
    CHECK(!WlanReadOnlyImportAllowed(true, false, "", "", "11111111"));
    CHECK(!WlanReadOnlyImportAllowed(true, false, "", "22222222", "11111111"));
    // Unconfirmed: once per read-only file
    CHECK(WlanReadOnlyImportAllowed(true, true, WLAN_UNCONFIRMED_CARD, "", "11111111"));
    CHECK(WlanReadOnlyImportAllowed(true, true, WLAN_UNCONFIRMED_CARD, "22222222", "11111111"));
    CHECK(!WlanReadOnlyImportAllowed(true, true, WLAN_UNCONFIRMED_CARD, "11111111", "11111111"));
    CHECK(WlanReadOnlyImportAllowed(true, true, WLAN_UNCONFIRMED_SETUP_TRIED, "", "11111111"));
    CHECK(!WlanReadOnlyImportAllowed(true, true, WLAN_UNCONFIRMED_SETUP_TRIED, "11111111", "11111111"));
    CHECK(WlanReadOnlyImportAllowed(true, true, "1", "", "11111111"));     // Unknown origin (hand edited): as before
    // Typed into the setup form and not tried yet: never, whatever the read-only file
    CHECK(!WlanReadOnlyImportAllowed(true, true, WLAN_UNCONFIRMED_SETUP, "", "11111111"));
    CHECK(!WlanReadOnlyImportAllowed(true, true, WLAN_UNCONFIRMED_SETUP, "22222222", "11111111"));
}

static void test_mark_tried(void)
{
    // Setup form settings: "setup" -> "setup-tried", settings and readonly_card_tried kept
    std::string setup = WlanContentMarkUnconfirmed(kForm, WLAN_UNCONFIRMED_SETUP, "abcdef01");
    std::string tried = WlanContentMarkTried(setup);
    CHECK(tried != setup);
    CHECK(WlanContentUnconfirmed(tried));
    CHECK_STR(WlanContentValue(tried, WLAN_KEY_UNCONFIRMED), WLAN_UNCONFIRMED_SETUP_TRIED);
    CHECK_STR(WlanContentValue(tried, WLAN_KEY_READONLY_TRIED), "abcdef01");
    CHECK_STR(WlanContentStripMarkers(tried), kForm);
    CHECK_STR(WlanContentHash(tried), WlanContentHash(kForm));
    // Once only: already tried, a read-only card copy, confirmed settings: unchanged (nothing to write)
    CHECK_STR(WlanContentMarkTried(tried), tried);
    std::string card = WlanContentMarkUnconfirmed(kForm, WLAN_UNCONFIRMED_CARD, "abcdef01");
    CHECK_STR(WlanContentMarkTried(card), card);
    CHECK_STR(WlanContentMarkTried(kForm), kForm);
    CHECK_STR(WlanContentMarkTried(""), "");
    // Without readonly_card_tried
    std::string t2 = WlanContentMarkTried(WlanContentMarkUnconfirmed(kForm, WLAN_UNCONFIRMED_SETUP, ""));
    bool found = true;
    WlanContentValue(t2, WLAN_KEY_READONLY_TRIED, &found);
    CHECK(!found);
    CHECK_STR(WlanContentValue(t2, WLAN_KEY_UNCONFIRMED), WLAN_UNCONFIRMED_SETUP_TRIED);
}

static void test_decide(void)
{
    const int64_t T = 10 * 60 * 1000;
    // Confirmed settings: never the access point, whatever the time and the router (outage)
    CHECK(WlanUnconfirmedDecide(false, false, false, 0, T) == WLAN_UNCONFIRMED_DONE);
    CHECK(WlanUnconfirmedDecide(false, false, true, 5 * T, T) == WLAN_UNCONFIRMED_DONE);
    CHECK(WlanUnconfirmedDecide(false, true, true, 5 * T, T) == WLAN_UNCONFIRMED_DONE);
    // Unconfirmed, IP with the flash settings: confirm (also late)
    CHECK(WlanUnconfirmedDecide(true, true, true, 1000, T) == WLAN_UNCONFIRMED_CONFIRM);
    CHECK(WlanUnconfirmedDecide(true, true, true, T + 1, T) == WLAN_UNCONFIRMED_CONFIRM);
    // Unconfirmed, IP with other settings (SD card copy, WiFi driver): neither confirm nor access point
    CHECK(WlanUnconfirmedDecide(true, true, false, 1000, T) == WLAN_UNCONFIRMED_DONE);
    CHECK(WlanUnconfirmedDecide(true, true, false, 2 * T, T) == WLAN_UNCONFIRMED_DONE);
    // Unconfirmed, no IP: wait until the limit, then the access point
    CHECK(WlanUnconfirmedDecide(true, false, false, 0, T) == WLAN_UNCONFIRMED_WAIT);
    CHECK(WlanUnconfirmedDecide(true, false, true, T - 1, T) == WLAN_UNCONFIRMED_WAIT);
    CHECK(WlanUnconfirmedDecide(true, false, true, T, T) == WLAN_UNCONFIRMED_START_AP);
    CHECK(WlanUnconfirmedDecide(true, false, false, 3 * T, T) == WLAN_UNCONFIRMED_START_AP);

    CHECK(WlanUnconfirmedWaitMs(0, T) == T);
    CHECK(WlanUnconfirmedWaitMs(T - 5, T) == 5);
    CHECK(WlanUnconfirmedWaitMs(T, T) == 0);
    CHECK(WlanUnconfirmedWaitMs(T + 100, T) == 0);
}

/* The flash wlan.ini through the paths that write it (read_wlanini.cpp), as content transformations */
static void test_scenario(void)
{
    const std::string card = "ssid = \"CardNet\"\npassword = \"cardpass1\"\n";
    const std::string hCard = WlanContentHash(card);

    // 1. Setup form writes wrong settings (no flash copy before): unconfirmed
    std::string flash = WlanContentMarkUnconfirmed(kForm, WLAN_UNCONFIRMED_SETUP, "");
    CHECK(WlanContentUnconfirmed(flash));

    // 2. A stock card with a wlan.ini is put in before they had their try: it does not replace them yet
    CHECK(!WlanReadOnlyImportAllowed(true, WlanContentUnconfirmed(flash), WlanContentValue(flash, WLAN_KEY_UNCONFIRMED),
                                     WlanContentValue(flash, WLAN_KEY_READONLY_TRIED), hCard));
    // ... they get no IP within the limit: marked as tried, and from the next boot on the card replaces them once
    flash = WlanContentMarkTried(flash);
    CHECK(WlanReadOnlyImportAllowed(true, WlanContentUnconfirmed(flash), WlanContentValue(flash, WLAN_KEY_UNCONFIRMED),
                                    WlanContentValue(flash, WLAN_KEY_READONLY_TRIED), hCard));
    flash = WlanContentMarkUnconfirmed(card, WLAN_UNCONFIRMED_CARD, hCard);
    CHECK(WlanContentUnconfirmed(flash));

    // 3. The card settings fail too: access point again, the form writes new settings and keeps the tried hash
    std::string tried = WlanContentValue(flash, WLAN_KEY_READONLY_TRIED);
    flash = WlanContentMarkUnconfirmed(kForm, WLAN_UNCONFIRMED_SETUP, tried);
    CHECK_STR(WlanContentValue(flash, WLAN_KEY_READONLY_TRIED), hCard);
    // ... so the same card (still in the slot) does not overwrite them at the next boot
    CHECK(!WlanReadOnlyImportAllowed(true, WlanContentUnconfirmed(flash), WlanContentValue(flash, WLAN_KEY_UNCONFIRMED),
                                     WlanContentValue(flash, WLAN_KEY_READONLY_TRIED), hCard));
    // ... another card file neither, until the new form settings had their try
    const std::string hOther = WlanContentHash(card + "\n");
    CHECK(!WlanReadOnlyImportAllowed(true, true, WlanContentValue(flash, WLAN_KEY_UNCONFIRMED),
                                     WlanContentValue(flash, WLAN_KEY_READONLY_TRIED), hOther));
    std::string triedFlash = WlanContentMarkTried(flash);
    CHECK(WlanReadOnlyImportAllowed(true, true, WlanContentValue(triedFlash, WLAN_KEY_UNCONFIRMED),
                                    WlanContentValue(triedFlash, WLAN_KEY_READONLY_TRIED), hOther));
    CHECK(!WlanReadOnlyImportAllowed(true, true, WlanContentValue(triedFlash, WLAN_KEY_UNCONFIRMED),
                                     WlanContentValue(triedFlash, WLAN_KEY_READONLY_TRIED), hCard));

    // 4. They get an IP: confirmed, and no read-only file replaces them any more
    flash = WlanContentStripMarkers(flash);
    CHECK_STR(flash, kForm);
    CHECK(!WlanContentUnconfirmed(flash));
    CHECK(!WlanReadOnlyImportAllowed(true, false, "", WlanContentValue(flash, WLAN_KEY_READONLY_TRIED), hCard));
    CHECK(WlanUnconfirmedDecide(WlanContentUnconfirmed(flash), false, false, 100 * 60 * 1000, 10 * 60 * 1000) == WLAN_UNCONFIRMED_DONE);

    // 5. A card copy on partition 2 that carries a marker (copied from an unconfirmed flash file) is imported confirmed
    std::string p2 = WlanContentMarkUnconfirmed(card, WLAN_UNCONFIRMED_SETUP, "");
    CHECK(!WlanContentUnconfirmed(WlanContentStripMarkers(p2)));
}

int main()
{
    test_value();
    test_unconfirmed();
    test_mark_strip();
    test_hash();
    test_readonly_import();
    test_mark_tried();
    test_decide();
    test_scenario();

    if (g_failures) {
        fprintf(stderr, "%d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("All %d checks passed\n", g_checks);
    return 0;
}
