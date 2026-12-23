// Host tests of prevalue_age.cpp (age decision for a saved prevalue: only with a set clock, untrustworthy
// saved times, and the stock rule otherwise; the round's time when the picture predates the clock; parsing
// of the saved time with its offset)
#include "prevalue_age.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static int failures = 0;

#define EXPECT(cond)                                                                                                 \
    do                                                                                                               \
    {                                                                                                                \
        if (!(cond))                                                                                                 \
        {                                                                                                            \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                              \
            failures++;                                                                                              \
        }                                                                                                            \
    } while (0)

static const time_t NOW = 1797984000;    // 2026-12-23T00:00:00Z
static const int AGE = 720;              // PreValueAgeStartup default (minutes)

// The stock v16.1.0 rule (ApplyLoadedPreValue / LoadPreValue): okay unless age in minutes > PreValueAgeStartup
static bool stockOkay(time_t now, time_t saved, int ageMinutes)
{
    double difference = difftime(now, saved) / 60;
    return !(difference > ageMinutes);
}

static void testClockUnset(void)
{
    // The bug: power-on boot, flow init ~5 s after start, clock still 1970. Stock took a weeks-old value as fresh.
    time_t bootNow = 5;
    time_t weeksOld = NOW - 21 * 24 * 3600;
    EXPECT(stockOkay(bootNow, weeksOld, AGE));   // documents the stock bug
    EXPECT(preValueAgeDecide(false, bootNow, weeksOld, AGE) == PREVALUE_AGE_CLOCK_UNSET);
    // Also a fresh value is not decided without a clock
    EXPECT(preValueAgeDecide(false, bootNow, NOW, AGE) == PREVALUE_AGE_CLOCK_UNSET);
    // getTimeIsSet() says set but the time to judge by (the image time) is from before the clock was set
    EXPECT(preValueAgeDecide(true, 3600, weeksOld, AGE) == PREVALUE_AGE_CLOCK_UNSET);
    EXPECT(preValueAgeDecide(true, PREVALUE_TRUSTED_EPOCH - 1, weeksOld, AGE) == PREVALUE_AGE_CLOCK_UNSET);
    // Clock flag unset wins even with a plausible now
    EXPECT(preValueAgeDecide(false, NOW, NOW - 60, AGE) == PREVALUE_AGE_CLOCK_UNSET);
}

static void testClockSetStockRule(void)
{
    // Identical to stock with a set clock and a trustworthy saved time
    const time_t ages[] = {0, 1, 59, 60, 61, 719 * 60, 720 * 60, 720 * 60 + 1, 720 * 60 + 59, 721 * 60,
                           24 * 3600, 21 * 24 * 3600};
    for (time_t a : ages) {
        PreValueAge age = preValueAgeDecide(true, NOW, NOW - a, AGE);
        EXPECT(age == PREVALUE_AGE_OK || age == PREVALUE_AGE_EXPIRED);
        EXPECT((age == PREVALUE_AGE_OK) == stockOkay(NOW, NOW - a, AGE));
    }
    // Boundaries: exactly 720 minutes is still okay (strictly greater expires), one second more is expired
    EXPECT(preValueAgeDecide(true, NOW, NOW - 720 * 60, AGE) == PREVALUE_AGE_OK);
    EXPECT(preValueAgeDecide(true, NOW, NOW - 720 * 60 - 1, AGE) == PREVALUE_AGE_EXPIRED);
    // Other PreValueAgeStartup values
    EXPECT(preValueAgeDecide(true, NOW, NOW - 30 * 60, 30) == PREVALUE_AGE_OK);
    EXPECT(preValueAgeDecide(true, NOW, NOW - 31 * 60, 30) == PREVALUE_AGE_EXPIRED);
    EXPECT(preValueAgeDecide(true, NOW, NOW - 1, 0) == PREVALUE_AGE_EXPIRED);
    EXPECT(preValueAgeDecide(true, NOW, NOW, 0) == PREVALUE_AGE_OK);
    // A negative setting expires every value in the past (as stock)
    EXPECT(preValueAgeDecide(true, NOW, NOW - 1, -5) == PREVALUE_AGE_EXPIRED);
}

static void testBadStamp(void)
{
    // Saved before NTP (1970-era), as stock wrote it after a round with the clock unset
    EXPECT(preValueAgeDecide(true, NOW, 3600, AGE) == PREVALUE_AGE_BAD_STAMP);
    EXPECT(preValueAgeDecide(true, NOW, 0, AGE) == PREVALUE_AGE_BAD_STAMP);
    // mktime() failure
    EXPECT(preValueAgeDecide(true, NOW, (time_t)-1, AGE) == PREVALUE_AGE_BAD_STAMP);
    // Just before / at the trusted epoch
    EXPECT(preValueAgeDecide(true, NOW, PREVALUE_TRUSTED_EPOCH - 1, 1000000000) == PREVALUE_AGE_BAD_STAMP);
    EXPECT(preValueAgeDecide(true, NOW, PREVALUE_TRUSTED_EPOCH, 1000000000) == PREVALUE_AGE_OK);
    // In the future beyond the tolerance (stock trusted it: negative age)
    EXPECT(stockOkay(NOW, NOW + 3600, AGE));
    EXPECT(preValueAgeDecide(true, NOW, NOW + 3600, AGE) == PREVALUE_AGE_BAD_STAMP);
    EXPECT(preValueAgeDecide(true, NOW, NOW + 365 * 24 * 3600, AGE) == PREVALUE_AGE_BAD_STAMP);
    EXPECT(preValueAgeDecide(true, NOW, NOW + (time_t)PREVALUE_FUTURE_TOLERANCE_SECONDS + 1, AGE) ==
           PREVALUE_AGE_BAD_STAMP);
    // Within the tolerance: taken as fresh
    EXPECT(preValueAgeDecide(true, NOW, NOW + 1, AGE) == PREVALUE_AGE_OK);
    EXPECT(preValueAgeDecide(true, NOW, NOW + (time_t)PREVALUE_FUTURE_TOLERANCE_SECONDS, AGE) == PREVALUE_AGE_OK);
    // Bad stamp is reported only with a set clock (without one nothing is decided)
    EXPECT(preValueAgeDecide(false, 5, 3600, AGE) == PREVALUE_AGE_CLOCK_UNSET);
}

static void testText(void)
{
    EXPECT(std::strcmp(preValueAgeText(PREVALUE_AGE_OK), "ok") == 0);
    EXPECT(std::strcmp(preValueAgeText(PREVALUE_AGE_EXPIRED), "expired") == 0);
    EXPECT(std::strcmp(preValueAgeText(PREVALUE_AGE_BAD_STAMP), "saved time not trustworthy") == 0);
    EXPECT(std::strcmp(preValueAgeText(PREVALUE_AGE_CLOCK_UNSET), "clock not set") == 0);
}

static void testAgeNow(void)
{
    // Round 1 after a power-on: picture taken at 5 s uptime (1970), clock set by post-processing time
    EXPECT(preValueAgeNow(5, true, NOW) == NOW);
    EXPECT(preValueAgeNow(0, true, NOW) == NOW);
    EXPECT(preValueAgeNow(PREVALUE_TRUSTED_EPOCH - 1, true, NOW) == NOW);
    // Picture taken with the clock set: its own time is kept (even a few seconds before "now")
    EXPECT(preValueAgeNow(NOW - 20, true, NOW) == NOW - 20);
    EXPECT(preValueAgeNow(PREVALUE_TRUSTED_EPOCH, true, NOW) == PREVALUE_TRUSTED_EPOCH);
    // Clock still not set: unchanged (current behaviour)
    EXPECT(preValueAgeNow(5, false, 30) == 5);
    EXPECT(preValueAgeNow(5, false, NOW) == 5);
    // getTimeIsSet() true but time() still before the trusted epoch: unchanged
    EXPECT(preValueAgeNow(5, true, PREVALUE_TRUSTED_EPOCH - 1) == 5);
    EXPECT(preValueAgeNow(5, true, PREVALUE_TRUSTED_EPOCH) == PREVALUE_TRUSTED_EPOCH);

    // The review case: a pending saved value (60 s old) was judged CLOCK_UNSET with the 1970 image time and the
    // reading taken as read; with the round's time it is decided by the stock rule
    time_t saved = NOW - 60;
    EXPECT(preValueAgeDecide(true, 5, saved, AGE) == PREVALUE_AGE_CLOCK_UNSET);
    EXPECT(preValueAgeDecide(true, preValueAgeNow(5, true, NOW), saved, AGE) == PREVALUE_AGE_OK);
    EXPECT(preValueAgeDecide(true, preValueAgeNow(5, true, NOW), NOW - 721 * 60, AGE) == PREVALUE_AGE_EXPIRED);
    // The round's time is what the accepted reading is stamped with and saved: never pre-2022 with a set clock
    EXPECT(preValueAgeNow(5, true, NOW) >= PREVALUE_TRUSTED_EPOCH);
    // Clock still not set: still undecided
    EXPECT(preValueAgeDecide(false, preValueAgeNow(5, false, 30), saved, AGE) == PREVALUE_AGE_CLOCK_UNSET);
}

static void testRateTimeUnknown(void)
{
    // Round 1 after a power-on accepted a reading with the clock unset (stamp 1970), NTP then set the clock:
    // round 2's elapsed time is unknown (by its own image time, or by preValueAgeNow() of a 1970 picture)
    EXPECT(preValueRateTimeUnknown(5, NOW));
    EXPECT(preValueRateTimeUnknown(0, NOW));
    EXPECT(preValueRateTimeUnknown(PREVALUE_TRUSTED_EPOCH - 1, PREVALUE_TRUSTED_EPOCH));
    EXPECT(preValueRateTimeUnknown(5, preValueAgeNow(65, true, NOW)));
    // mktime() failure stamp (-1)
    EXPECT(preValueRateTimeUnknown((time_t)-1, NOW));
    // Both stamps 2022 or later: unchanged (the rate is computed and checked)
    EXPECT(!preValueRateTimeUnknown(NOW - 600, NOW));
    EXPECT(!preValueRateTimeUnknown(PREVALUE_TRUSTED_EPOCH, PREVALUE_TRUSTED_EPOCH));
    EXPECT(!preValueRateTimeUnknown(NOW, NOW));
    // Both before 2022 (clock never set this boot): unchanged, as stock
    EXPECT(!preValueRateTimeUnknown(5, 65));
    EXPECT(!preValueRateTimeUnknown(0, PREVALUE_TRUSTED_EPOCH - 1));
    EXPECT(!preValueRateTimeUnknown(5, preValueAgeNow(65, false, 70)));
    // Only the round's time from before 2022: not this case, unchanged
    EXPECT(!preValueRateTimeUnknown(NOW, 65));
}

static void setTz(const char *tz)
{
    setenv("TZ", tz, 1);
    tzset();
}

// Firmware TimeZone strings (POSIX)
static const char *TZ_ADELAIDE = "ACST-9:30ACDT,M10.1.0,M4.1.0/3";
static const char *TZ_BRISBANE = "AEST-10";

static void testParseOffset(void)
{
    setTz(TZ_ADELAIDE);
    // 2026-12-23T14:24:00 ACDT (+10:30) = 2026-12-23T03:54:00Z
    EXPECT(preValueParseTime("2026-12-23T14:24:00+1030") == NOW + 3 * 3600 + 54 * 60);
    EXPECT(preValueParseTime("2026-12-23T14:24:00+10:30") == NOW + 3 * 3600 + 54 * 60);
    EXPECT(preValueParseTime("2026-12-23T00:00:00Z") == NOW);
    EXPECT(preValueParseTime("2026-12-23T00:00:00+0000") == NOW);
    EXPECT(preValueParseTime("2026-12-22T19:00:00-0500") == NOW);
    EXPECT(preValueParseTime("2026-12-22T14:30:00-0930") == NOW);
    // Leap day and the trusted epoch itself
    EXPECT(preValueParseTime("2024-02-29T12:00:00+0000") == 1709208000);
    EXPECT(preValueParseTime("2022-01-01T00:00:00+0000") == PREVALUE_TRUSTED_EPOCH);
    EXPECT(preValueParseTime("2022-01-01T10:30:00+1030") == PREVALUE_TRUSTED_EPOCH);
    // A 1970 stamp (saved by a round without a set clock) stays a 1970 time
    EXPECT(preValueParseTime("1970-01-01T09:30:05+0930") == 5);

    // Adelaide DST end 2027-04-04: 03:00 ACDT -> 02:00 ACST, so 02:00-02:59 local happens twice. The offset
    // tells the two apart; mktime(tm_isdst = -1) cannot.
    const time_t first = 1806768000;   // 2027-04-03T16:00:00Z = 02:30 ACDT
    EXPECT(preValueParseTime("2027-04-04T02:30:00+1030") == first);
    EXPECT(preValueParseTime("2027-04-04T02:30:00+0930") == first + 3600);
    time_t noOffset = preValueParseTime("2027-04-04T02:30:00");
    EXPECT(noOffset == first || noOffset == first + 3600);   // the stock parse picks one of them

    // TimeZone changed after the save (Adelaide -> Brisbane -> UTC): the saved instant stays the same
    const char *saved = "2026-12-23T14:24:00+1030";
    time_t inAdelaide = preValueParseTime(saved);
    setTz(TZ_BRISBANE);
    EXPECT(preValueParseTime(saved) == inAdelaide);
    setTz("UTC0");
    EXPECT(preValueParseTime(saved) == inAdelaide);
    // ... whereas without an offset the text is read in the current TimeZone (stock)
    setTz(TZ_ADELAIDE);
    time_t a = preValueParseTime("2026-12-23T14:24:00");
    setTz(TZ_BRISBANE);
    time_t b = preValueParseTime("2026-12-23T14:24:00");
    EXPECT(a == inAdelaide);
    EXPECT(b - a == 1800);
    setTz("UTC0");
    EXPECT(preValueParseTime("2026-12-23T00:00:00") == NOW);
}

static void testParseRoundTrip(void)
{
    // What SavePreValue writes (localtime + "%Y-%m-%dT%H:%M:%S%z") parses back to the same instant, every
    // 10 minutes through both Adelaide DST changes of 2027 (incl. the repeated hour) and in other zones
    const char *zones[] = {TZ_ADELAIDE, TZ_BRISBANE, "UTC0", "EST5EDT,M3.2.0,M11.1.0", "NPT-5:45"};
    const time_t starts[] = {1806768000 - 6 * 3600, 1822492800 - 6 * 3600};   // around 4 Apr 2027, 3 Oct 2027
    int checked = 0;

    for (const char *tz : zones) {
        setTz(tz);
        for (time_t start : starts) {
            for (time_t t = start; t < start + 12 * 3600; t += 600) {
                char buffer[80];
                struct tm tmv;
                localtime_r(&t, &tmv);
                strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S%z", &tmv);
                if (preValueParseTime(buffer) != t) {
                    std::printf("round trip %s in %s: got %lld want %lld\n", buffer, tz,
                                (long long)preValueParseTime(buffer), (long long)t);
                    failures++;
                }
                checked++;
            }
        }
    }
    EXPECT(checked == 5 * 2 * 72);
}

static void testParseFallback(void)
{
    setTz("UTC0");
    // Offsets that are not usable: parsed as stock (local time, offset ignored)
    EXPECT(preValueParseTime("2026-12-23T00:00:00+2500") == NOW);
    EXPECT(preValueParseTime("2026-12-23T00:00:00+1060") == NOW);
    EXPECT(preValueParseTime("2026-12-23T00:00:00+10") == NOW);
    EXPECT(preValueParseTime("2026-12-23T00:00:00+10300") == NOW);
    EXPECT(preValueParseTime("2026-12-23T00:00:00 junk") == NOW);
    // Fields out of range with an offset: stock mktime normalisation (13th month = January next year)
    EXPECT(preValueParseTime("2026-13-01T00:00:00+0000") == preValueParseTime("2027-01-01T00:00:00+0000"));
    // Text it cannot convert stays untrustworthy (as stock)
    EXPECT(preValueParseTime("") < PREVALUE_TRUSTED_EPOCH);
    EXPECT(preValueParseTime("garbage") < PREVALUE_TRUSTED_EPOCH);
    EXPECT(preValueParseTime("0-0-0T0:0:0+0000") < PREVALUE_TRUSTED_EPOCH);
}

int main(void)
{
    testClockUnset();
    testClockSetStockRule();
    testBadStamp();
    testText();
    testAgeNow();
    testRateTimeUnknown();
    testParseOffset();
    testParseRoundTrip();
    testParseFallback();

    if (failures) {
        std::printf("%d FAILED\n", failures);
        return 1;
    }
    std::printf("prevalue_age: all tests passed\n");
    return 0;
}
