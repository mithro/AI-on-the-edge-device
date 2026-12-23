// Age decision for a saved prevalue (fork). Pure (no ESP-IDF), host tests in test/host.
//
// The saved prevalue (NVS, or the one-time prevalue.ini import) carries the time of the last good
// reading. Stock v16.1.0 compared it with time() once, at flow init. On a power-on boot the clock
// still reads 1970 then (flow init runs before NTP), so the age came out negative, the value was
// trusted however old it was, and with MaxRateValue set every new reading was then rejected as
// "Rate too high". The fork decides the age only with a set clock: at flow init if the clock is
// already set (soft reboot, NTP kept in the RTC), else in the first round that runs with it set.
#ifndef PREVALUE_AGE_H
#define PREVALUE_AGE_H

#include <ctime>

enum PreValueAge
{
    PREVALUE_AGE_OK = 0,      // within PreValueAgeStartup: use it (PreValueOkay = true)
    PREVALUE_AGE_EXPIRED,     // older than PreValueAgeStartup: do not use it (as stock)
    PREVALUE_AGE_BAD_STAMP,   // saved time from before the clock was set (1970-era, unparsable) or in the
                              // future: its age is unknown, do not use it
    PREVALUE_AGE_CLOCK_UNSET, // the clock is not set (or "now" is 1970-era): undecided, ask again later
};

// Earliest time taken as a set clock or a trustworthy saved time: 2022-01-01T00:00:00Z. The same year
// as getTimeIsSet() (time_sntp.cpp), as a constant so that it does not depend on the time zone.
static const time_t PREVALUE_TRUSTED_EPOCH = 1640995200;

// A saved time up to this far after "now" is still taken as fresh (small clock steps). Further in the future
// counts as a bad stamp (a clock that was wrong when it was saved).
static const double PREVALUE_FUTURE_TOLERANCE_SECONDS = 300;

// clockSet: getTimeIsSet(). now: the time to measure the age at (time() at flow init, the image time in a
// round). saved: the saved reading's time (mktime of its timestamp text). ageStartupMinutes: PreValueAgeStartup.
// With a set clock and a trustworthy saved time this is the stock rule: age in minutes > ageStartupMinutes
// means expired.
PreValueAge preValueAgeDecide(bool clockSet, time_t now, time_t saved, int ageStartupMinutes);

// Short text for the log ("ok", "expired", "saved time not trustworthy", "clock not set").
const char *preValueAgeText(PreValueAge age);

#endif // PREVALUE_AGE_H
