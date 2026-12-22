// Decimal text of 64-bit integers without printf.
//
// The firmware links the ROM printf family (CONFIG_NEWLIB_NANO_FORMAT=y: newlib "nano" formatted
// I/O), which has no 64-bit conversions: "%lld", "%llu" and PRId64 / PRIu64 print "ld" / "lu"
// instead of the number, and the arguments after it may be read wrong. %d, %u, %x, %s and the
// 32-bit %ld / %lu work. Format a 64-bit value with these helpers and print it with "%s".
// Header only (also used by the host tests, which use glibc's printf).
#pragma once

#include <cstddef>
#include <cstdint>

// Buffer size for any 64-bit value: "-9223372036854775808" plus the terminating NUL.
constexpr size_t FMT_INT64_LEN = 21;

// Writes v in decimal to buf (at least FMT_INT64_LEN bytes) and returns buf.
inline char *fmt_u64(char *buf, uint64_t v)
{
    char rev[FMT_INT64_LEN];
    size_t n = 0;
    do {
        rev[n++] = (char)('0' + (unsigned)(v % 10u));
        v /= 10u;
    } while (v != 0 && n < sizeof(rev) - 1);
    for (size_t i = 0; i < n; i++) {
        buf[i] = rev[n - 1 - i];
    }
    buf[n] = '\0';
    return buf;
}

// Writes v in decimal (with a leading '-' if negative) to buf (at least FMT_INT64_LEN bytes) and
// returns buf.
inline char *fmt_i64(char *buf, int64_t v)
{
    if (v < 0) {
        buf[0] = '-';
        fmt_u64(buf + 1, (uint64_t)0 - (uint64_t)v);   // also right for INT64_MIN
        return buf;
    }
    return fmt_u64(buf, (uint64_t)v);
}
