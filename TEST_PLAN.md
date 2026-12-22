# Test plan: which part of the fork causes the WiFi loss (22 Dec 2026)

Board: ONLY the spare ESP32-CAM, MAC a4:f0:0f:76:46:64 on rpi4-esp /dev/ttyESP32CAM. Not the meter
cameras, not Home Assistant, no writes to the SD card in it. No secrets in summaries. Stop at the first
surprise that could leave the board unreachable over USB.

Background: the bare WiFi build lost 0/450 pings on this board; the fork (3991a44) lost 58-95%. This
build (storage-split 4546578) can switch parts off at runtime so one flash shows which part it is.

Check every file with `sha256sum -c SHA256SUMS`. Keep the serial log running (pause it only while
esptool needs the port); save it.

Ping method for every measurement, so runs compare: from ten64, `ping -c 200 -i 0.2 -W 3 <ip>`;
record loss % and min/avg/max. The switches are GET requests to http://<ip>/api/v1/diag?...; they may
need retries over the lossy link (use curl --retry 5 --max-time 30); save every JSON reply.
Don't poll the board with other HTTP requests during a ping run.

1. Flash all four (no erase):
   `esptool.py --chip esp32 -b 460800 write_flash 0x1000 diag/bootloader.bin 0x8000 diag/partition-table.bin 0xd000 diag/ota_data_initial.bin 0x10000 diag/AI-on-the-edge.bin`
   Reset. Serial: firmware `v16.1.0-100-g4546578`, no crash, IP on ansells-iot.
2. Wait 60 s. Save GET /api/v1/diag (state only) and GET /api/v1/tasks?window_ms=5000.
   Then 2 runs of 200 pings = "all on".
3. GET /api/v1/diag?camera=deinit. Save the reply and /api/v1/tasks?window_ms=5000.
   3 runs of 200 pings = "camera off".
4. GET /api/v1/diag?camera=init. 1 run of 200 pings = "camera back on".
5. GET /api/v1/diag?sd=unmount. 2 runs of 200 pings = "SD off, camera on".
6. GET /api/v1/diag?camera=deinit. 2 runs of 200 pings = "SD off, camera off".
7. GET /api/v1/diag?led=off, then mdns=off, then sntp=off (one request each), then
   2 runs of 200 pings = "everything off". Save /api/v1/tasks?window_ms=5000 and /api/v1/wifi.
8. Reset the board (esptool or /reboot) so it is back to normal, and leave it on WiFi.

Report a table: step, what is off, loss % and avg ms of each run. Add the /api/v1/tasks outputs
(top 5 tasks by CPU per core) and any serial errors. If a switch call fails, say which and go on.
