# Test plan: final meter-camera build (23 Dec 2026, build 5b624ea)

> **Build under test:** branch storage-split of github.com/mithro/AI-on-the-edge-device, version
> `v16.1.0-152-g5b624ea` (the build in bench-test-bins `diag/`; check the exact string with
> `strings -n 8 diag/AI-on-the-edge.bin | grep -m1 v16.1.0-`). About 35 min.

Changes since the last bench run (1b0a702, 29 of 29 passed 23 Dec 2026 01:29 +10:30):
- the WiFi bench diagnostics are removed: GET `/api/v1/tasks` and `/api/v1/diag` are gone, and the FreeRTOS
  run-time stats are off; the camera power-down fix is unchanged (defaults full sleep, 10 MHz);
- a saved reading's age is decided only once the clock is set (no flow runs on this bench, see "Not testable").

Same board and limits as TEST_PLAN-syslog-1b0a702.md: ONLY the spare ESP32-CAM (MAC a4:f0:0f:76:46:64,
rpi4-esp /dev/ttyESP32CAM, 10.1.90.44). Not the meter cameras, not Home Assistant, no power cycling. Nothing
writes to the SD card in the spare (its image + wipe is ON HOLD). No secrets in summaries. Do not change
ten64's firewall. No flash LED endpoints, never `?force=1`, no `/GPIO`, `/doinit`, `/flow_start`,
`/setPreValue`. Stop at the first surprise that could leave the board unreachable over USB.

Setup on ten64 as in TEST_PLAN-syslog-1b0a702.md (`$B`, `$W=~/local/espcam/bench-5b624ea`, `$T64`, `$IF`,
`g()`), reusing `~/local/espcam/bench-d172c0c/config-e.ini` (check its Syslog values as before).

## 0. Flash and baseline (8 min)
- `sha256sum -c SHA256SUMS` in bench-test-bins; flash `diag/` over USB as before (four images; settings
  partition untouched). Serial log the whole time.
- After boot: WiFi up; `g "/info?type=GitRevision" rev-0.txt` names 5b624ea; serial boot line shows the version;
  no panic, no reset loop. `g /fileserver/config/ cfg-list-0.html`: `certs`, no config.ini.
- Diagnostics gone: `curl -sS -o /dev/null -w '%{http_code}\n' $B/api/v1/tasks` and `.../api/v1/diag` →
  not 200 (404 or similar). `g /api/v1/wifi wifi-0.json` → 200, still works.

## 1. WiFi with the camera running (10 min)
`ping -c 400 -i 0.2 -W 3 10.1.90.44` while downloading `/capture` 20 times (JPEG check each: 200, image/jpeg,
FF D8 ... FF D9, decodes). Expect 0-1 % loss and 20 of 20 complete pictures (1b0a702: 0 % loss, 10 of 10).

## 2. API without a usable card (5 min)
Repeat the A1 gate rows from TEST_PLAN-rest-d172c0c.md for `/json`, `/value` only (both must give 503 with
the "SD card failed the card check" reason; call no other flow endpoint). `g /api/v1/log/stats` → 200.

## 3. Syslog boot lines (12 min)
As step 1 of TEST_PLAN-syslog-1b0a702.md, one boot only: config-e.ini into flash by the safe path (first
delete of config.ini.new → 404), background read-only capture `sudo -n timeout 300 tcpdump -p -U -ni "$IF"
-w $W/syslog-1.pcap udp port 5514 and host 10.1.90.44`, `/reboot`, then stats when the capture ends: expect
`live` true, `send_errors` 0, `socket_errors` 0, `sent` = packets in the pcap (± late lines), first lines
"(replayed) ", PRI only 131/132/134, no password text.

## 4. Restore (3 min)
Delete config.ini (200), `/reboot`; stats `enabled` false; `/fileserver/config/` as at step 0. Leave the spare
on 5b624ea, on WiFi.

## Not testable on this bench
The saved-reading change runs only inside a flow round, which needs a prepared card (the card test is on
hold). Its logic is covered by host tests only. Do not try to start the flow.

## Report
Per step pass/fail with numbers (version, HTTP codes, ping loss, pictures complete, every stats field).
Keep evidence in `$W`. Stop and report at the first surprise.
