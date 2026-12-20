// fork (storage split): HTTP readers for the preallocated text logs on card partition 2.
//
// GET /api/v1/log?kind=message|data|images[&day=YYYY-MM-DD][&offset=N][&tail=N]
//   Streams one day of a text log as text/plain (chunked, fixed 4 KiB buffer).
//   day     default: today (or the day open for writing while the clock is not set).
//   offset  byte position in the day's slot to start at; default 512, just after the slot
//           header line ("# aiote slot day=... kind=..."); offset=0 includes the header.
//   tail    send only about the last N bytes, starting at a line boundary (the old /log view).
//   Headers: X-Log-Day (the day sent), X-Log-Next-Offset (pass it as offset to get only the
//   lines added since; the body stops there even if lines are appended meanwhile).
//   400 bad parameter, 404 the day is not on the card (never written or no longer retained),
//   503 no card, failed card, partition 2 or this log kind not available, or a read error.
//
// GET /api/v1/log/days?kind=message|data|images
//   JSON {"kind":"data","slots":32,"today":"2026-12-21","days":["2026-12-21","2026-12-20",...]},
//   days newest first (from the slot headers). 400 bad kind, 503 as above.
#pragma once

#include <climits>
#include <cstdint>
#include <esp_http_server.h>

// Registers the two handlers above (2 URI handler slots).
void register_log_api_uri(httpd_handle_t server);

// True for the kinds the API serves (message, data, images).
bool log_api_kind_ok(const char *kind);

// Streams a day of a text kind with the status codes and headers described above.
// day: LONG_MIN = today. offset: slot byte position (UINT64_MAX = default, after the header).
// tail_bytes: 0 = up to the end, otherwise only about the last tail_bytes bytes.
esp_err_t log_api_send_day(httpd_req_t *req, const char *kind, long day, uint64_t offset,
                           uint64_t tail_bytes);
