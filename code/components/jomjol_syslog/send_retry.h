#pragma once

/* What the syslog sender does when sendto() fails. Pure C++ with no ESP-IDF dependencies (host
 * tested); the caller passes the send, sleep and clock functions.
 *
 * Why: lwIP answers sendto() with ENOMEM when it cannot take a packet *right now*, not only
 * when the heap is empty:
 *   - the ARP entry of the next hop is still being resolved: ESP-IDF's lwIP queues at most
 *     ARP_QUEUE_LEN (3) packets per pending entry and refuses the rest (ESP_LWIP_ARP, etharp.c);
 *   - the WiFi driver's TX buffers (CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM, 16 here) are full
 *     (wlanif.c maps ESP_ERR_NO_MEM to ERR_MEM).
 * Both clear within milliseconds, so such a packet is retried with a short backoff instead of
 * being dropped. A boot replay (up to 32 lines in one burst, right after the first packet
 * started the ARP lookup) otherwise loses all but the first 3 lines.
 *
 * An ICMP port unreachable from a closed port does not make lwIP's sendto() fail (lwIP only
 * counts ICMP destination unreachable; the sender's socket is not connect()ed either). Should a
 * stack report it (ECONNREFUSED), only that line is skipped and the replay goes on. */

#include <errno.h>
#include <stdint.h>

namespace syslogfmt {

enum class SendAction {
    kRetry,    /* transient (lwIP / WiFi queue full, ARP pending): retry the same packet soon */
    kOffline,  /* no route / socket unusable: stop, keep the line for the next replay */
    kSkip,     /* this packet cannot be sent (refused, too big, ...): count it, go on */
};

inline SendAction classify_send_errno(int err)
{
    switch (err) {
        case ENOMEM:       /* lwIP ERR_MEM: ARP queue full, WiFi TX buffers full, no pbuf */
        case ENOBUFS:      /* lwIP ERR_BUF */
        case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:  /* lwIP ERR_WOULDBLOCK / ERR_TIMEOUT */
#endif
        case EINTR:
        case EINPROGRESS:
        case EALREADY:
            return SendAction::kRetry;
        case EHOSTUNREACH: /* lwIP ERR_RTE: no route (WiFi down) */
        case ENETUNREACH:
        case ENETDOWN:
        case ENOTCONN:
        case EBADF:
        case ENOTSOCK:
        case EPIPE:
            return SendAction::kOffline;
        case ECONNREFUSED: /* ICMP port unreachable on stacks that report it: this line only */
        default:           /* EMSGSIZE, EINVAL, EIO (lwIP ERR_ARG), ... */
            /* lwIP maps a low-level netif error (ERR_IF) to errno -1: transient too. */
            return err <= 0 ? SendAction::kRetry : SendAction::kSkip;
    }
}

struct RetryPolicy {
    int64_t first_us = 10000;    /* first wait (one FreeRTOS tick at 100 Hz) */
    int64_t max_us = 160000;     /* waits double up to this */
    int64_t budget_us = 2000000; /* give up on the packet (stall) after this long */
};

enum class SendOutcome {
    kSent,
    kSkipped,  /* not sendable: count as a send error, go on with the next line */
    kStalled,  /* retries used up or no route: keep the line unsent, go offline */
};

/* Send one packet. send(int *err) returns true on success, else stores errno in *err and returns
 * false. sleep_us(d) waits d microseconds; now_us() is a monotonic clock. *retries is incremented
 * for each retry; *last_err (may be null) gets the last errno seen. */
template <typename SendFn, typename SleepFn, typename NowFn>
SendOutcome send_with_retry(SendFn send, SleepFn sleep_us, NowFn now_us, const RetryPolicy &p,
                            uint32_t *retries, int *last_err)
{
    int64_t start = -1;
    int64_t delay = p.first_us > 0 ? p.first_us : 1;
    for (;;) {
        int err = 0;
        if (send(&err)) {
            return SendOutcome::kSent;
        }
        if (last_err != nullptr) {
            *last_err = err;
        }
        SendAction a = classify_send_errno(err);
        if (a == SendAction::kSkip) {
            return SendOutcome::kSkipped;
        }
        if (a == SendAction::kOffline) {
            return SendOutcome::kStalled;
        }
        int64_t t = now_us();
        if (start < 0) {
            start = t;
        }
        if (t - start + delay > p.budget_us) {
            return SendOutcome::kStalled;
        }
        ++*retries;
        sleep_us(delay);
        delay = delay * 2 > p.max_us ? p.max_us : delay * 2;
    }
}

/* Makes sure one line cannot stall the sender for ever: the line that stalled it max_stalls
 * times in a row (with no packet sent in between) is given up. */
class StallGuard {
public:
    explicit StallGuard(uint32_t max_stalls) : max_(max_stalls == 0 ? 1 : max_stalls) {}

    /* Line seq stalled the sender. Returns true if it should be given up (skipped) instead. */
    bool stalled(uint32_t seq)
    {
        if (have_ && seq == seq_) {
            count_++;
        }
        else {
            have_ = true;
            seq_ = seq;
            count_ = 1;
        }
        if (count_ >= max_) {
            have_ = false;
            return true;
        }
        return false;
    }

    /* A packet went out: the network works, forget the stalls (and warn again on the next). */
    void sent()
    {
        have_ = false;
        warned_ = false;
    }

    /* The config changed (another host, port, ...): start counting afresh. */
    void reset()
    {
        have_ = false;
        warned_ = false;
    }

    /* True the first time it is asked after construction, reset() or sent(): the sender logs
     * "Send stalled" once per run of stalls, not once a second while the network is down. */
    bool take_warn()
    {
        if (warned_) {
            return false;
        }
        warned_ = true;
        return true;
    }

private:
    uint32_t max_;
    uint32_t seq_ = 0;
    uint32_t count_ = 0;
    bool have_ = false;
    bool warned_ = false;
};

/* What the sender does with one line after send_with_retry(). */
enum class LineAction {
    kSent,    /* went out: count it, go on */
    kStall,   /* keep this line (and the ones after it) unsent, go offline, replay later */
    kGiveUp,  /* not sendable, or it stalled the sender max_stalls times in a row: count it as a
                 send error, go on with the next line */
};

struct LineDecision {
    LineAction action;
    bool warn;  /* kStall only: log "Send stalled" (first stall of a run, see take_warn()) */
};

/* The sender's per-line decision (syslog.cpp sender_task and the host tests use this one). */
inline LineDecision decide_line(SendOutcome out, uint32_t seq, StallGuard *guard)
{
    if (out == SendOutcome::kSent) {
        guard->sent();
        return {LineAction::kSent, false};
    }
    if (out == SendOutcome::kStalled && !guard->stalled(seq)) {
        return {LineAction::kStall, guard->take_warn()};
    }
    return {LineAction::kGiveUp, false};
}

/* Paces a burst: after every `every` packets sent, the caller pauses briefly so the WiFi TX
 * buffers (16) and lwIP's queues drain. Independent of the rate limit (TokenBucket). */
class Pacer {
public:
    explicit Pacer(uint32_t every) : every_(every == 0 ? 1 : every) {}

    /* Call after each packet sent; true means pause now. */
    bool after_send()
    {
        if (++n_ >= every_) {
            n_ = 0;
            return true;
        }
        return false;
    }

    void reset() { n_ = 0; }

private:
    uint32_t every_;
    uint32_t n_ = 0;
};

}  // namespace syslogfmt
