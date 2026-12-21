# Test plan: WiFi packet loss, baseline vs fork (22 Dec 2026)

Board: ONLY the spare ESP32-CAM, MAC a4:f0:0f:76:46:64 on rpi4-esp /dev/ttyESP32CAM. Not the meter
cameras, not Home Assistant, no writes to the SD card in it. No secrets in summaries. Stop at the first
surprise that could leave the board unreachable over USB.

Check every file with `sha256sum -c SHA256SUMS` first. Keep the serial log running between flashes
(pause it only while esptool needs the port) and save it per step.

Ping method for every measurement, so runs compare: from ten64, `ping -c 200 -i 0.2 -W 3 <ip>`,
three runs back to back; record loss % and min/avg/max for each run. Also 10 timed GETs
(`curl -s -o /dev/null -w '%{time_total}'`) of the URL given. Note the time (+10:30) of each run.

## Step A: minimal baseline (no fork code)
1. Flash the app only: `esptool.py --chip esp32 -b 460800 write_flash 0x10000 baseline/wifibaseline.bin`
   (do not erase anything; the settings partition with wlan.ini must stay). Reset.
2. From the serial log: it mounts the settings partition read-only, reads wlan.ini (it never prints the
   password), joins ansells-iot, logs RSSI/channel/heap every 30 s. Note its IP (hostname wifibaseline).
   If it doesn't boot (e.g. otadata points at ota_1), say so and write diag/ota_data_initial.bin at 0xd000.
3. Wait 60 s, then: 3x200 pings; 10 GETs of http://<ip>/ping.
4. GET http://<ip>/ps?mode=none, then 3x200 pings again. Then /ps?mode=min to restore.
5. Copy three of its 30 s log lines (RSSI, channel, power save, heap).

## Step B: cold start (only if the rpi4 can be power cycled remotely, e.g. its smart plug)
Shut the rpi4 down cleanly, cut power for 10 s, power it on, restart the serial logger. The ESP32-CAM
powers off and on with it. Repeat Step A.3 once. If no remote power cycle exists, skip and say so.

## Step C: fork diagnostic build (storage-split 3991a44)
1. Flash all four: `esptool.py --chip esp32 -b 460800 write_flash 0x1000 diag/bootloader.bin
   0x8000 diag/partition-table.bin 0xd000 diag/ota_data_initial.bin 0x10000 diag/AI-on-the-edge.bin`
   (no erase). Reset.
2. Serial log: firmware `v16.1.0-97-g3991a44`, no crash, IP on ansells-iot, the "... bytes never used"
   lines, and the one-off WiFi diagnostics line about 60 s after the IP.
3. Wait 60 s, then: GET http://<ip>/api/v1/wifi (save the JSON); 3x200 pings; 10 GETs of /api/v1/wifi.
4. GET /api/v1/wifi?ps=none (save JSON), 3x200 pings, 10 GETs.
5. GET /api/v1/wifi?ps=max, 1x200 pings. Then ?ps=min to restore. GET /api/v1/wifi again and save it.
6. If loss differs a lot between A and C, also note /heap output and whether the SD card is mounted.

## Report
A table: step, firmware, power save, the three loss %/avg ms results, GET times (median/max).
Then the /api/v1/wifi JSONs and the 30 s/60 s log lines. Leave the board on the diag build, on WiFi.
