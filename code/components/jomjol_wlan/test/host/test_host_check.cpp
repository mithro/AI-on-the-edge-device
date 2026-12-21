// Host tests for host_header_allowed() / host_check_parse_list() (host_check.cpp): which Host
// header values the DNS rebinding check of basic_auth_host_ok() accepts.
#include <cstdio>
#include <string>
#include <vector>

#include "host_check.h"

static int g_checks = 0, g_failures = 0;
#define CHECK(cond)                                                                   \
    do {                                                                              \
        g_checks++;                                                                   \
        if (!(cond)) {                                                                \
            g_failures++;                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                             \
    } while (0)

static const std::vector<std::string> kNone;
static const std::vector<std::string> kAllowed = {"cam.example.net", "proxy.lan"};

#define OK(h)  CHECK(host_header_allowed(h, "watermeter", kAllowed))
#define BAD(h) CHECK(!host_header_allowed(h, "watermeter", kAllowed))

static void test_names(void)
{
    OK("watermeter");
    OK("WaterMeter");
    OK("watermeter.local");
    OK("WATERMETER.LOCAL");
    OK("watermeter.");              // fully qualified form
    OK("watermeter.local.");
    OK("watermeter:80");
    OK("watermeter.local:8080");
    // hostname.<anything else>: an attacker's domain can be named like that
    BAD("watermeter.evil.com");
    BAD("watermeter.evil.example");
    BAD("watermeter.lan");          // only through AllowedHosts (no DHCP domain known)
    BAD("watermeter.local.evil.com");
    BAD("evil.com");
    BAD("watermeterx");
    BAD("xwatermeter");
    BAD("watermeter..");
    BAD("watermeter ");
    BAD(" watermeter");
    BAD("watermeter:");             // empty port
    BAD("watermeter:abc");
    BAD("watermeter:123456");
    BAD("watermeter:65536");
    BAD("watermeter:80:80");
    BAD("");
    BAD(".");
    BAD(":80");
    CHECK(!host_header_allowed(nullptr, "watermeter", kAllowed));
    // No hostname known: only literals and AllowedHosts
    CHECK(!host_header_allowed("watermeter", nullptr, kNone));
    CHECK(!host_header_allowed("watermeter", "", kNone));
    CHECK(!host_header_allowed(".local", "", kNone));
    CHECK(host_header_allowed("192.168.1.5", nullptr, kNone));
}

static void test_allowed_hosts(void)
{
    OK("cam.example.net");
    OK("CAM.Example.NET:443");
    OK("cam.example.net.");
    OK("proxy.lan");
    BAD("example.net");
    BAD("x.cam.example.net");
    BAD("cam.example.net.evil.com");
    BAD("proxy.lan.evil.com");
    CHECK(!host_header_allowed("cam.example.net", "watermeter", kNone));
}

static void test_ipv4(void)
{
    OK("1.2.3.4");
    OK("192.168.1.50");
    OK("0.0.0.0");
    OK("255.255.255.255");
    OK("192.168.1.50:80");
    OK("10.0.0.1:65535");
    OK("1.2.3.4.");
    BAD("1.2.3");
    BAD("1.2.3.4.5");
    BAD("0x7f.1");
    BAD("0x7f.0.0.1");
    BAD("127.1");
    BAD("2130706433");              // 127.0.0.1 as one number
    BAD("1.2.3.4 ");
    BAD(" 1.2.3.4");
    BAD("1.2.3.04");                // leading zero (octal in some parsers)
    BAD("01.2.3.4");
    BAD("1.2.3.256");
    BAD("1.2.3.999");
    BAD("1..2.3");
    BAD("1.2.3.4:");
    BAD("1.2.3.4:x");
    BAD("1.2.3.4:99999");
    BAD("1.2.3.-4");
    CHECK(host_is_ipv4_literal("10.0.0.1"));
    CHECK(!host_is_ipv4_literal("10.0.0.1:80"));
    CHECK(!host_is_ipv4_literal(""));
}

static void test_ipv6(void)
{
    OK("[fe80::1]");
    OK("[fe80::1]:80");
    OK("[::1]");
    OK("[2001:db8::a:b:c]:8080");
    OK("[::ffff:192.168.1.5]");
    BAD("[fe80::1");                // no closing bracket
    BAD("[fe80::1]x");
    BAD("[fe80::1]:");
    BAD("[fe80::1]:abc");
    BAD("[]");
    BAD("[:]");
    BAD("[evil.com]");
    BAD("[fe80::1%25eth0]");        // zone id: browsers never send one
    BAD("fe80::1");                 // must be in brackets
    BAD("[watermeter]");
}

static void test_parse_list(void)
{
    std::string rejected;
    std::vector<std::string> l = host_check_parse_list("Cam.Example.NET, proxy.lan  other-name.\tlast_one", &rejected);
    CHECK(l.size() == 4);
    CHECK(l.size() == 4 && l[0] == "cam.example.net");
    CHECK(l.size() == 4 && l[1] == "proxy.lan");
    CHECK(l.size() == 4 && l[2] == "other-name");
    CHECK(l.size() == 4 && l[3] == "last_one");
    CHECK(rejected.empty());

    rejected.clear();
    l = host_check_parse_list(",,a.b,,", &rejected);
    CHECK(l.size() == 1 && l[0] == "a.b");
    CHECK(rejected.empty());

    rejected.clear();
    l = host_check_parse_list("", &rejected);
    CHECK(l.empty() && rejected.empty());

    // Invalid names are skipped and reported; a valid IPv4 literal is skipped silently (always allowed)
    rejected.clear();
    l = host_check_parse_list("good.example 1.2.3 a..b http://x.y x:80 * 10.0.0.1 .", &rejected);
    CHECK(l.size() == 1 && l[0] == "good.example");
    CHECK(rejected == "1.2.3,a..b,http://x.y,x:80,*,.");

    std::string longname(254, 'a');
    rejected.clear();
    l = host_check_parse_list(longname, &rejected);
    CHECK(l.empty() && rejected == longname);
    l = host_check_parse_list(std::string(64, 'a') + ".b", nullptr);   // label over 63 characters
    CHECK(l.empty());
    l = host_check_parse_list(std::string(63, 'a') + ".b", nullptr);
    CHECK(l.size() == 1);

    // A parsed list matches as host_header_allowed() expects
    l = host_check_parse_list("Cam.Example.NET.", nullptr);
    CHECK(host_header_allowed("cam.example.net:80", "watermeter", l));
    CHECK(!host_header_allowed("watermeter.example.net", "watermeter", l));
}

int main()
{
    test_names();
    test_allowed_hosts();
    test_ipv4();
    test_ipv6();
    test_parse_list();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
