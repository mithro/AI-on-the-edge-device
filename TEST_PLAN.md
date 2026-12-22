# Test plan: short repeat on the final build (22 Dec 2026, build 7c5e843, final storage-split head)

Board: ONLY the spare ESP32-CAM, MAC a4:f0:0f:76:46:64 on rpi4-esp /dev/ttyESP32CAM. Not the meter
cameras, not Home Assistant, no writes to the SD card in it. No secrets in summaries. Stop at the first
surprise that could leave the board unreachable over USB. Do not press the flash LED endpoints.

Background: builds 4477586 and cf0d61a passed (194 of 194 pictures complete, 0-1% ping loss on defaults). This build
(code 7c5e843, the final storage-split head) adds review fixes on top (logging, status, demo mode, flash wait cap, MQTT error topic for
skipped rounds). Same defaults: CamXclkFreq 10 MHz, CameraPowerDownIdle full. The spare has no config.ini.

Same methods as the last plan: check `sha256sum -c SHA256SUMS`; pings from ten64
`ping -c 200 -i 0.2 -W 3 <ip>`; "download loop" = /capture one after the other with curl during the pings,
checking each picture is complete (HTTP 200, FFD8...FFD9, decodes). Keep the serial log.

1. Flash all four (no erase):
   `esptool.py --chip esp32 -b 460800 write_flash 0x1000 diag/bootloader.bin 0x8000 diag/partition-table.bin 0xd000 diag/ota_data_initial.bin 0x10000 diag/AI-on-the-edge.bin`
   Reset. Serial: `v16.1.0-120-g7c5e843`, no crash, IP on ansells-iot.
2. Wait 60 s. Save GET /api/v1/diag (expect idle full, xclk_mhz 10, reboot_guard all 0/false).
   Also save GET /statusflow and GET /value?full (no config.ini, so expect an init/no-flow message,
   not a crash).
3. Defaults, idle: 2 runs of 200 pings.
4. Defaults, download loop: 2 runs of 200 pings with the download loop. All pictures must be complete.
5. Save GET /api/v1/diag again (wake counters, reboot_guard), then reboot (/reboot). Leave it on WiFi.

Report a table like the last one (loss %, avg ms, pictures, complete, seconds median/max, sizes), the
wake counters and reboot_guard values, and any serial warnings or errors.
