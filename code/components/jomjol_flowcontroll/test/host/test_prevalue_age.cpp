// Host tests of prevalue_age.cpp (age decision for a saved prevalue: only with a set clock, untrustworthy
// saved times, and the stock rule otherwise)
#include "prevalue_age.h"

#include <cstdio>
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

int main(void)
{
    testClockUnset();
    testClockSetStockRule();
    testBadStamp();
    testText();

    if (failures) {
        std::printf("%d FAILED\n", failures);
        return 1;
    }
    std::printf("prevalue_age: all tests passed\n");
    return 0;
}
