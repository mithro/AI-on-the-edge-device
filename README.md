# Bench test binaries (spare ESP32-CAM on rpi4-esp only)

- `diag/`: storage-split at 4bed242 (camera power-down fix + reboot guard + diagnostics: /api/v1/tasks, /api/v1/diag,
  /api/v1/wifi), full USB image set. Decode backtraces with `diag/AI-on-the-edge.elf`.

Check files with `sha256sum -c SHA256SUMS`. See TEST_PLAN.md.
