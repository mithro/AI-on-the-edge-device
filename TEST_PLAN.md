# Test plan: picture downloads with the camera off during the send (22 Dec 2026, build 4477586)

Board: ONLY the spare ESP32-CAM, MAC a4:f0:0f:76:46:64 on rpi4-esp /dev/ttyESP32CAM. Not the meter
cameras, not Home Assistant, no writes to the SD card in it. No secrets in summaries. Stop at the first
surprise that could leave the board unreachable over USB.

Background: build 4bed242 lost 0 pings with the camera powered down, but /capture pictures at 20 MHz were
cut off (the camera stayed awake during the HTTP send), and light sleep never worked. This build (code
4477586): defaults are now CamXclkFreq 10 MHz and CameraPowerDownIdle full; /capture copies the JPEG,
powers the camera down and only then sends it; the reboot-guard safe mode runs the camera at 10 MHz.
The spare's card has no config.ini, so the defaults apply. Do not press the flash LED endpoints.

Check every file with `sha256sum -c SHA256SUMS`. Keep the serial log running and save it.
Pings, as before: from ten64 `ping -c 200 -i 0.2 -W 3 <ip>`; record loss % and min/avg/max.
Diag switches: http://<ip>/api/v1/diag?... with curl --retry 5 --max-time 60; save every reply.
"Download loop" = while the 200 pings run, fetch http://<ip>/capture one after the other (no overlap)
with `curl -s -o capN.jpg -w '%{http_code} %{size_download} %{time_total}\n' --max-time 60`; for each
picture record HTTP code, bytes, seconds, and whether it is a complete JPEG (starts FFD8, ends FFD9,
and `python3 -c "from PIL import Image; Image.open('capN.jpg').load()"` or `djpeg capN.jpg > /dev/null`
succeeds, whichever is installed). Keep the pictures on ten64.

1. Flash all four (no erase):
   `esptool.py --chip esp32 -b 460800 write_flash 0x1000 diag/bootloader.bin 0x8000 diag/partition-table.bin 0xd000 diag/ota_data_initial.bin 0x10000 diag/AI-on-the-edge.bin`
   Reset. Serial: `v16.1.0-113-g4477586`, no crash, IP on ansells-iot.
2. Wait 60 s. Save GET /api/v1/diag. Expect camera idle mode full, xclk_mhz 10, camera asleep,
   reboot_guard all 0/false with fallback_xclk_mhz 10.
3. Defaults, idle: 2 runs of 200 pings.
4. Defaults, download loop: 2 runs of 200 pings, each with the download loop (expect about 15-20
   pictures per run). All pictures must be complete.
5. GET ?xclk_mhz=20 (idle mode still full). 1 run of 200 pings with the download loop. All pictures
   complete? (4bed242 cut them off at 20 MHz with the camera awake during the send.)
6. GET ?xclk_mhz=10&camera_idle=off (camera always on at 10 MHz, like the safe mode). 1 run of 200 pings
   idle, then 1 run with the download loop.
7. 20 pictures back to back with no pings (download loop alone), defaults restored first with
   GET ?xclk_mhz=10&camera_idle=full. Record each time and size.
8. Save GET /api/v1/diag (reboot_guard and the light/full wake counters), then reboot the board
   (/reboot or esptool reset). Leave it on WiFi.

Report a table: step, idle mode, XCLK, idle/downloads, loss % and avg ms of each run, pictures fetched,
complete vs cut off, median and max seconds per picture, picture sizes; plus how one picture looks,
the reboot_guard values, and any serial warnings or errors.
