// Age decision for a saved prevalue (fork), see prevalue_age.h. Pure (no ESP-IDF).
#include "prevalue_age.h"

#include <cstdint>
#include <cstdio>

PreValueAge preValueAgeDecide(bool clockSet, time_t now, time_t saved, int ageStartupMinutes)
{
    if (!clockSet || now < PREVALUE_TRUSTED_EPOCH) {
        return PREVALUE_AGE_CLOCK_UNSET;
    }

    // mktime() gives -1 for a text it cannot convert, and a stamp written before NTP reads 1970
    if (saved < PREVALUE_TRUSTED_EPOCH) {
        return PREVALUE_AGE_BAD_STAMP;
    }

    double difference = difftime(now, saved);   // seconds

    if (difference < -PREVALUE_FUTURE_TOLERANCE_SECONDS) {
        return PREVALUE_AGE_BAD_STAMP;
    }

    // Stock rule (ClassFlowPostProcessing::LoadPreValue in v16.1.0): minutes, strictly greater is expired
    if (difference / 60 > ageStartupMinutes) {
        return PREVALUE_AGE_EXPIRED;
    }

    return PREVALUE_AGE_OK;
}

const char *preValueAgeText(PreValueAge age)
{
    switch (age) {
        case PREVALUE_AGE_OK:
            return "ok";
        case PREVALUE_AGE_EXPIRED:
            return "expired";
        case PREVALUE_AGE_BAD_STAMP:
            return "saved time not trustworthy";
        case PREVALUE_AGE_CLOCK_UNSET:
            return "clock not set";
    }
    return "?";
}

time_t preValueAgeNow(time_t imageTime, bool clockSet, time_t now)
{
    if (imageTime < PREVALUE_TRUSTED_EPOCH && clockSet && now >= PREVALUE_TRUSTED_EPOCH) {
        return now;
    }
    return imageTime;
}

bool preValueRateTimeUnknown(time_t lastPreValueTime, time_t roundTime)
{
    return lastPreValueTime < PREVALUE_TRUSTED_EPOCH && roundTime >= PREVALUE_TRUSTED_EPOCH;
}

// Days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant's days_from_civil), month 1..12
static int64_t daysFromCivil(int64_t y, int m, int d)
{
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;                                    // [0, 399]
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;   // [0, 365]
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;            // [0, 146096]
    return era * 146097 + doe - 719468;
}

// Parses the offset after the seconds: "+hhmm", "-hhmm", "+hh:mm" or "Z", nothing after it. Seconds east of UTC.
static bool parseOffset(const char *p, long *offsetSeconds)
{
    if (p[0] == 'Z' && p[1] == '\0') {
        *offsetSeconds = 0;
        return true;
    }

    if (p[0] != '+' && p[0] != '-') {
        return false;
    }

    int sign = (p[0] == '-') ? -1 : 1;
    const char *q = p + 1;
    int digits[4];

    for (int i = 0; i < 4; i++) {
        if (i == 2 && *q == ':') {
            q++;
        }
        if (*q < '0' || *q > '9') {
            return false;
        }
        digits[i] = *q++ - '0';
    }

    if (*q != '\0') {
        return false;
    }

    int hours = digits[0] * 10 + digits[1];
    int minutes = digits[2] * 10 + digits[3];

    if (hours > 14 || minutes > 59) {
        return false;
    }

    *offsetSeconds = sign * (hours * 3600L + minutes * 60L);
    return true;
}

time_t preValueParseTime(const char *text)
{
    int yy = 0, month = 0, dd = 0, hh = 0, mm = 0, ss = 0, used = 0;
    int fields = sscanf(text, "%d-%d-%dT%d:%d:%d%n", &yy, &month, &dd, &hh, &mm, &ss, &used);
    long offset = 0;

    if (fields == 6 && used > 0 && parseOffset(text + used, &offset) && yy >= 1970 && yy <= 9999 &&
        month >= 1 && month <= 12 && dd >= 1 && dd <= 31 && hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59 &&
        ss >= 0 && ss <= 60) {
        int64_t t = daysFromCivil(yy, month, dd) * 86400 + hh * 3600 + mm * 60 + ss - offset;
        return (time_t)t;
    }

    // No offset (or not usable): the stock parse, local time in the current TimeZone
    struct tm whenStart = {};
    whenStart.tm_year = yy - 1900;
    whenStart.tm_mon = month - 1;
    whenStart.tm_mday = dd;
    whenStart.tm_hour = hh;
    whenStart.tm_min = mm;
    whenStart.tm_sec = ss;
    whenStart.tm_isdst = -1;
    return mktime(&whenStart);
}
