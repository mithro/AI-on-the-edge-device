# Test plan: camera power-down fix for the WiFi loss (22 Dec 2026, build 4bed242)

Board: ONLY the spare ESP32-CAM, MAC a4:f0:0f:76:46:64 on rpi4-esp /dev/ttyESP32CAM. Not the meter
cameras, not Home Assistant, no writes to the SD card in it. No secrets in summaries. Stop at the first
surprise that could leave the board unreachable over USB.

Background: the last plan showed the running camera causes the loss (camera on 25-75% lost, camera off
0-1%). This build (code 4bed242, replaces 3c1a0de, same tests) powers the camera down between captures. Default idle mode "light"
(clock stopped, sensor powered down, driver kept); "full" also unloads the driver; "off" = always on as
before. Camera clock (XCLK) can be 8, 10 or 20 MHz.

Check every file with `sha256sum -c SHA256SUMS`. Keep the serial log running and save it.
Ping method, as before: from ten64 `ping -c 200 -i 0.2 -W 3 <ip>`; record loss % and min/avg/max.
Switch/burst requests: http://<ip>/api/v1/diag?... with curl --retry 5 --max-time 60; save every reply.
"During captures" = while the 200 pings run, call /api/v1/diag?burst=10 in a loop (one after the
other, no overlap) and save each reply (wake_ms, total_ms, per-frame ms and bytes).

1. Flash all four (no erase):
   `esptool.py --chip esp32 -b 460800 write_flash 0x1000 diag/bootloader.bin 0x8000 diag/partition-table.bin 0xd000 diag/ota_data_initial.bin 0x10000 diag/AI-on-the-edge.bin`
   Reset. Serial: `v16.1.0-110-g4bed242`, no crash, IP on ansells-iot.
2. Wait 60 s. Save GET /api/v1/diag (should show camera idle mode light, XCLK 20 MHz, camera asleep).
3. Light, idle: 3 runs of 200 pings.
4. Light, during captures: 2 runs of 200 pings with the burst loop. Then save /api/v1/diag and note
   light_wake_fallbacks and light_wake_regs_lost (both should stay 0).
5. GET ?camera_idle=full. Full, idle: 2 runs. Full, during captures: 1 run with the burst loop.
6. GET ?camera_idle=off (camera always on, as the old firmware). 1 run of 200 pings (control; expect loss).
7. Still camera_idle=off: GET ?xclk_mhz=10, 2 runs of 200 pings; GET ?xclk_mhz=8, 2 runs of 200 pings.
8. Image check: GET ?camera_idle=light, then for xclk_mhz=20, 10 and 8 in turn: GET ?xclk_mhz=N, then
   save 2 JPEGs from /capture (note size and time each). Attach or keep the JPEGs on ten64.
9. GET ?xclk_mhz=20 and reboot the board (/reboot or esptool reset). Leave it on WiFi.

Also save the "reboot_guard" part of /api/v1/diag at step 2 and at the end (all counters should be 0 or false).

Report a table: step, idle mode, XCLK, idle/captures, loss % and avg ms of each run; plus burst
wake_ms/frame times, the fallback counters, JPEG sizes and how the images look (exposure, noise),
and any serial warnings or errors.
