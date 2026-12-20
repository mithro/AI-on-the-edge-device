// Append-only text logs in preallocated, zero-filled slot files. See STORAGE_DESIGN.md.
//
// Thread-safety: callers must serialize all calls on one object (WP-F wraps it in a mutex).
// The class itself is safe against re-entrancy within one thread: a call made while another
// call on the same object is still running (for example a log hook inside a BlockDevice
// error path) returns false at once, and an append made that way is counted in dropped().
#pragma once
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>
#include "block_device.h"

class PreallocTextLog {
public:
    // dir: e.g. "/sdcard/log/message"; slot files are dir + "/slot_NN.txt".
    // block_size must be a multiple of 512 (otherwise 4096 is used).
    PreallocTextLog(ExtentResolver *resolver, const std::string &dir, const std::string &kind,
                    unsigned slot_count, unsigned block_size = 4096,
                    unsigned flush_seconds = 60);
    ~PreallocTextLog();   // best-effort flush
    PreallocTextLog(const PreallocTextLog &) = delete;
    PreallocTextLog &operator=(const PreallocTextLog &) = delete;

    // Append one line (a '\n' is added if missing; embedded '\0' and '\n' become spaces).
    // Switches slot on day change. Lines with a clock before 2020-01-01 (time not set yet)
    // are refused and counted as dropped.
    bool append(time_t now, const std::string &line);
    bool flush();              // write the partly filled block now
    void tick(time_t now);     // flush if the block is older than flush_seconds
    uint32_t dropped() const;  // lines dropped because the slot was full or I/O failed

    std::string slot_path(unsigned slot) const;
    static long day_number(time_t t);   // local-time day count since 1970-01-01
    // Read a day's text (trimmed at the first NUL and then after the last '\n'), at most
    // max_bytes from the start. Includes the slot header line. Includes lines still held in
    // RAM when day is the day currently open for writing. False if the slot holds another day.
    bool read_day(long day, std::string &out, size_t max_bytes);
    // Newest complete line of the current day's slot, header excluded. Returns true and sets
    // out when there is one; returns false with out empty otherwise.
    bool last_line(time_t now, std::string &out);

    // Newest complete line of a day (header excluded) for which match() returns true,
    // searching backwards from the end. Lines longer than 1024 bytes are skipped.
    typedef bool (*LineMatch)(const char *line, size_t len, void *ctx);
    bool find_last(long day, LineMatch match, void *ctx, std::string &out);

    // Forget the open slot and every cached extent without writing anything (card removed or
    // remounted). Call flush() first to keep RAM lines.
    void reset();

private:
    struct Impl;
    Impl *impl_;
};
