// Append-only text logs in preallocated, zero-filled slot files. See STORAGE_DESIGN.md.
#pragma once
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>
#include "block_device.h"

class PreallocTextLog {
public:
    // dir: e.g. "/sdcard/log/message"; slot files are dir + "/slot_NN.txt".
    PreallocTextLog(ExtentResolver *resolver, const std::string &dir, const std::string &kind,
                    unsigned slot_count, unsigned block_size = 4096,
                    unsigned flush_seconds = 60);
    ~PreallocTextLog();

    // Append one line (a '\n' is added if missing). Switches slot on day change.
    bool append(time_t now, const std::string &line);
    bool flush();              // write the partly filled block now
    void tick(time_t now);     // flush if the block is older than flush_seconds
    uint32_t dropped() const;  // lines dropped because the slot was full or I/O failed

    std::string slot_path(unsigned slot) const;
    static long day_number(time_t t);   // local-time day count since 1970-01-01
    // Read a day's text (trimmed at the first NUL), at most max_bytes from the start.
    bool read_day(long day, std::string &out, size_t max_bytes);
    // Newest complete line of the current day's slot (empty if none).
    bool last_line(time_t now, std::string &out);

private:
    struct Impl;
    Impl *impl_;
};
