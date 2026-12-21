// HTTP readers for the saved round images (preallocated image rings on card partition 3).
//
// GET /api/v1/images?kind=roi|raw&day=YYYY-MM-DD&order=asc|desc&offset=N&limit=N
//   JSON list of the images saved on that day, from the "images" index:
//   {"day":"2026-12-21","kind":"roi","order":"desc","offset":0,"limit":100,
//    "images":[{"time":1766272800,"local":"2026-12-21T08:30:00+10:30","kind":"roi","slot":12,
//               "length":4567,"name":"digit/3_main_dig1_20261221-083000.jpg"}, ...],
//    "total":345,"more":true,"complete":true}
//   kind: optional, omitted = every kind. day: optional, default today (local time on the
//   device; the day open for writing while the clock is not set); "day" in the answer says which.
//   order: asc (default, oldest first) or desc (newest first; offset then counts from the newest
//   line, so offset=0 is the newest page; it reads the day's index twice). offset: default 0.
//   limit: default 100, at most 1000. The list holds the lines present when the request started
//   (lines appended meanwhile are left out). "total" counts every matching line; "complete" is
//   false if reading the index failed after part of the list was sent (asc only; before that,
//   and always with desc, a read error is a 503). A line can name a slot that a later image has
//   overwritten since (the ring wrapped): /api/v1/image then answers 404.
//   400 bad parameter, 404 day not on the card (never written or no longer retained) or unknown
//   kind, 503 no card / no image store / index read error.
//
// GET /api/v1/image?kind=roi|raw&slot=N[&time=T&length=L | &day=YYYY-MM-DD]
//   The JPEG of that slot (image/jpeg, exactly the indexed length), checked against the slot's
//   trailer (length, time, CRC-32), so a reused slot never serves the wrong image.
//   time and length (both, from /api/v1/images): the slot is read directly, without searching the
//   index (what images.html does for every thumbnail).
//   Otherwise the newest index line for (kind, slot) is searched: only that day with day=, else
//   only today and yesterday (each one backwards scan of that day's index).
//   404 if no index line names the slot or the slot no longer holds that image; 503 if the card
//   or image store failed (also when a read error is detected after it). Headers: X-Image-Time
//   (unix time it was saved), X-Image-Name (index name; only when the index was searched).
#pragma once
#include <esp_http_server.h>

// Registers both handlers (2 URI handler slots). Call before the "/*" catch-all.
void register_server_images_uri(httpd_handle_t server);
