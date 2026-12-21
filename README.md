# Bench test binaries (spare ESP32-CAM on rpi4-esp only)

- `diag/`: storage-split at 3991a44 (WiFi diagnostics: GET /api/v1/wifi, ?ps=none|min|max), full USB image set.
- `baseline/`: minimal WiFi-only station (same ESP-IDF 5.3.1 and sdkconfig, no camera/card/storage code), app only, for 0x10000.

Check files with `sha256sum -c SHA256SUMS`. Decode backtraces with the matching `.elf`.
See TEST_PLAN.md.
