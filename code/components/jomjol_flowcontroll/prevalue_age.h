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

// clockSet: getTimeIsSet(). now: the time to measure the age at (time() at flow init, preValueAgeNow() in a
// round). saved: the saved reading's time (preValueParseTime of its timestamp text). ageStartupMinutes: PreValueAgeStartup.
// With a set clock and a trustworthy saved time this is the stock rule: age in minutes > ageStartupMinutes
// means expired.
PreValueAge preValueAgeDecide(bool clockSet, time_t now, time_t saved, int ageStartupMinutes);

// Short text for the log ("ok", "expired", "saved time not trustworthy", "clock not set").
const char *preValueAgeText(PreValueAge age);

// The time a round judges a pending saved value by, and stamps its reading with. The first round after a
// power-on often uses a picture taken before NTP (image time 1970) while the clock is set by the time
// post-processing runs. imageTime: the round's image time. clockSet: getTimeIsSet() now. now: time() now.
// Returns now when the image time is from before PREVALUE_TRUSTED_EPOCH and the clock is set now (now is
// PREVALUE_TRUSTED_EPOCH or later), else imageTime unchanged (also when the clock is still not set).
time_t preValueAgeNow(time_t imageTime, bool clockSet, time_t now);

// Whether the time since the previous accepted reading is unknown in a round. lastPreValueTime: that reading's
// stamp (timeStampLastPreValue). roundTime: this round's time (after preValueAgeNow()). True only when the
// previous reading was stamped before PREVALUE_TRUSTED_EPOCH (accepted while the clock was not set) and this
// round's time is PREVALUE_TRUSTED_EPOCH or later (NTP set the clock in between): the difference would be
// decades, the rate about 0 and the RateChange max-rate check would pass any reading. The round then has no
// rate and skips that check. False when both are from before, or both from after, PREVALUE_TRUSTED_EPOCH
// (unchanged behaviour), and when only the round's time is from before it.
bool preValueRateTimeUnknown(time_t lastPreValueTime, time_t roundTime);

// Parses a saved reading's time as written with PREVALUE_TIME_FORMAT_OUTPUT ("%Y-%m-%dT%H:%M:%S%z", e.g.
// "2026-12-23T14:24:00+1030"). With an offset ("+hhmm", "-hhmm", also "+hh:mm" or "Z") the UTC time is
// computed from the date fields and the offset alone, so it does not depend on the current TimeZone and is
// exact in the repeated hour at the end of daylight saving. Without an offset (older entries, hand-written
// prevalue.ini) or with fields out of range it is mktime() of the fields in the current TimeZone with
// tm_isdst = -1 (the stock parse; -1 or a pre-2022 time for text it cannot convert).
time_t preValueParseTime(const char *text);

#endif // PREVALUE_AGE_H
