// HTTP readers for the saved round images (preallocated image rings on card partition 3).
//
// GET /api/v1/images?kind=roi|raw&day=YYYY-MM-DD&offset=N&limit=N
//   JSON list of the images saved on that day, from the "images" index, oldest first:
//   {"day":"2026-12-21","kind":"roi","offset":0,"limit":100,
//    "images":[{"time":1766272800,"local":"2026-12-21T08:30:00+10:30","kind":"roi","slot":12,
//               "length":4567,"name":"digit/3_main_dig1_20261221-083000.jpg"}, ...],
//    "total":345,"more":true,"complete":true}
//   kind: optional, omitted = every kind. day: optional, default today (local time).
//   offset: default 0. limit: default 100, at most 1000. "total" counts every matching line of
//   the day; "complete" is false if reading the index failed part-way. A line can name a slot
//   that a later image has overwritten since (the ring wrapped): /api/v1/image then answers 404.
//   400 bad parameter, 404 day not retained / no index, 503 no card or no image store.
//
// GET /api/v1/image?kind=roi|raw&slot=N[&day=YYYY-MM-DD]
//   The JPEG of that slot (image/jpeg, exactly the indexed length), found through the newest
//   index line for (kind, slot) and checked against the slot's trailer (length, time, CRC-32).
//   Pass day (from /api/v1/images) to search only that day's index; without it every retained
//   day is searched, newest first. 404 if no index line names the slot or the slot no longer
//   holds that image. Header X-Image-Time: unix time it was saved; X-Image-Name: index name.
#pragma once
#include <esp_http_server.h>

// Registers both handlers (2 URI handler slots). Call before the "/*" catch-all.
void register_server_images_uri(httpd_handle_t server);
