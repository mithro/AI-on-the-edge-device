#pragma once

/* Token bucket for the syslog sender: at most `rate` packets per second on average, bursts of up
 * to `burst` packets. Pure C++ with no ESP-IDF dependencies (host tested); the caller passes the
 * time and does the locking. */

#include <stdint.h>

namespace syslogfmt {

class TokenBucket {
public:
    TokenBucket(uint32_t rate_per_s, uint32_t burst)
        : rate_(rate_per_s), burst_(burst), tokens_milli_((int64_t)burst * 1000)
    {
    }

    /* Take one token at time now_us (monotonic microseconds). Returns false if none is left. */
    bool take(int64_t now_us)
    {
        refill(now_us);
        if (tokens_milli_ < 1000) {
            return false;
        }
        tokens_milli_ -= 1000;
        return true;
    }

private:
    void refill(int64_t now_us)
    {
        if (!started_) {
            started_ = true;
            last_us_ = now_us;
            return;
        }
        int64_t dt = now_us - last_us_;
        if (dt <= 0 || rate_ == 0) {
            return;
        }
        /* Add whole milli-tokens only and keep the remainder of the time, so slow refills (and
         * frequent calls) do not lose time to rounding. rate_ milli-tokens per millisecond. */
        int64_t add = dt * (int64_t)rate_ / 1000;
        int64_t cap = (int64_t)burst_ * 1000;
        if (add > 0) {
            last_us_ += add * 1000 / (int64_t)rate_;
            tokens_milli_ += add;
            if (tokens_milli_ >= cap) {
                tokens_milli_ = cap;
                last_us_ = now_us;
            }
        }
    }

    uint32_t rate_;
    uint32_t burst_;
    int64_t tokens_milli_;
    int64_t last_us_ = 0;
    bool started_ = false;
};

}  // namespace syslogfmt
