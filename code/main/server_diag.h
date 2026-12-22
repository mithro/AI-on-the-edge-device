// Bench diagnostics for the WiFi packet loss hunt (docs-fork/wifi-in-flash.md, "Bench diagnostics"):
//   GET /api/v1/tasks[?window_ms=N]   per-task CPU share, core affinity, priority, stack high-water mark
//   GET /api/v1/diag[?camera=deinit|init&sd=unmount&led=off&mdns=off&sntp=off]
//                                     what runs that could disturb WiFi, and switches to turn parts off
#pragma once

#include <esp_http_server.h>

// Registers both handlers (2 URI handler slots)
void register_server_diag_uri(httpd_handle_t server);
