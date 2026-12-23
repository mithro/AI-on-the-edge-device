// Age decision for a saved prevalue (fork), see prevalue_age.h. Pure (no ESP-IDF).
#include "prevalue_age.h"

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
