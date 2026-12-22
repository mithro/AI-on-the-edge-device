# Test plan: syslog boot lines and file delete answers (23 Dec 2026, build 1b0a702, branch storage-split)

> **Build under test:** commit `1b0a702`, version `v16.1.0-138-g1b0a702`, branch storage-split of
> github.com/mithro/AI-on-the-edge-device (the build in bench-test-bins `diag/`). About 40 min.

Board: ONLY the spare ESP32-CAM, MAC a4:f0:0f:76:46:64 on rpi4-esp /dev/ttyESP32CAM, WiFi ansells-iot,
10.1.90.44. Not the meter cameras, not Home Assistant (no power cycling). Nothing here writes to the SD
card in the spare (the unrelated 8 GB card; its image + wipe is ON HOLD, Tim said "Not yet"): every upload
and delete goes to the settings partition in flash (`/config/...`). No secrets in summaries. Do NOT change
ten64's firewall. Same limits as TEST_PLAN-rest-d172c0c.md (no flash LED endpoints, never `?force=1`, no
`/GPIO`, no `/doinit`, `/flow_start`, `/setPreValue`, no `/editflow` other than the copy in step 1).
Stop at the first surprise that could leave the board unreachable over USB.

What changed since d172c0c (`git diff d172c0c 1b0a702`):
- syslog: a send the network stack cannot take yet (lwIP ARP queue full right after WiFi comes up gives
  ENOMEM, or ENOBUFS/EAGAIN) is retried with a short backoff instead of dropped; one 10 ms pause after
  every 8 packets; new stats `send_retries`, `send_stalls`, `socket_errors`. Last bench: sent 12,
  send_errors 28, replayed 3 at boot.
- file delete: a missing file answers 404 "File does not exist" (d172c0c: 303 See Other, or 200 for the
  no-redirect names); an empty folder can be deleted (rmdir); folders the firmware needs answer 403
  "Protected folder: mount point or needed by the firmware"; a non-empty folder 409. The folder list
  escapes names and shows no link or Delete for names outside letters, digits and . _ - + = , ; ( ) ! @ $ ~ :
- web page changes (cookie encoding) are on card partition 1 and cannot be tested with this unprepared card.

## Setup on ten64

```
CAM=10.1.90.44; B=http://$CAM; BINS=<your bench-test-bins checkout>
W=~/local/espcam/bench-1b0a702; mkdir -p $W; cd $W
T64=$(ip -4 route get $CAM | sed -n 's/.* src \([0-9.]*\).*/\1/p')
IF=$(ip -o route get $CAM | sed -n 's/.* dev \([^ ]*\).*/\1/p'); echo "T64=$T64 IF=$IF"
```

plus the `g()` function exactly as in TEST_PLAN-rest-d172c0c.md "Setup on ten64" (with this new `$W`). If
the shell keeps no state between commands, put this in `$W/env.sh` and start every command with
`. $W/env.sh`. Do not reuse the old env.sh unchanged (its `hp` helper expected 303).

## 0. Flash and baseline (8 min)

- In the bench-test-bins checkout: `sha256sum -c SHA256SUMS` (all OK);
  `strings -n 8 $BINS/diag/AI-on-the-edge.bin | grep -m1 v16.1.0-138-g1b0a702`; `stat -c %s` of the app
  < 1835008. Flash `diag/` over USB on rpi4-esp as before (bootloader 0x1000, partition table 0x8000,
  ota_data_initial 0xd000, app 0x10000). The settings partition (0x390000) is not written.
- Serial log the whole time. After boot: WiFi up at 10.1.90.44; `g /sysinfo sysinfo-0.json;
  g "/info?type=GitRevision" rev-0.txt` → 200; sysinfo `firmware` is `v16.1.0-138-g1b0a702` and the git
  revision is 1b0a702. `g /api/v1/log/stats logstats-0.json` → `enabled` false.
- `g /fileserver/config/ cfg-list-0.html`: expect `certs` (created at every boot) and no `config.ini`,
  `config.ini.new` or `config.ini.tmp`. If certs is missing or a config.ini is listed, stop and report.

## 1. Syslog boot lines (18 min)

The listener on ten64 port 5514 gets nothing (ten64's firewall drops UDP 5514 from br-iot, last bench), so
delivery is checked with a read-only capture on the camera-side interface instead.

- `cp ~/local/espcam/bench-d172c0c/config-e.ini $W/` and check
  `grep -nE '^(Enabled|Host|Port|Level|Format|Facility)' $W/config-e.ini` shows Enabled = true,
  Host = the same address as `$T64` now (a literal address), Port = 5514, Level = 3, Format = 3164,
  Facility = 16. If anything differs, fix that line only.
- Put it in flash by the safe path:
  `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini.new` → **404** "File does not exist"
  (no leftover; this build answers 404 for a missing file);
  `curl -sS -w ' %{http_code}\n' -H 'Content-Type: application/octet-stream' --data-binary @$W/config-e.ini $B/upload/config/config.ini.new`
  → 200; `g "/editflow?task=copy&in=/config/config.ini.new&out=/config/config.ini" copy-1.txt` → 200
  "Copy Done"; `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini.new` → 200.
  Then `g /fileserver/config/config.ini config-1.read; sha256sum $W/config-e.ini $W/config-1.read` → equal.
- Immediately before the reboot, in the background (run_in_background, or `nohup ... &`):
  `sudo -n timeout 300 tcpdump -p -U -ni "$IF" -w $W/syslog-1.pcap udp port 5514 and host 10.1.90.44`
  (read only, no promiscuous mode, no firewall change, ends by itself after 300 s; if it cannot write to
  `$W`, use `-w /tmp/syslog-1.pcap` and copy it afterwards). Then `curl -sS -w ' %{http_code}\n' $B/reboot`.
- When the capture ends (300 s after the reboot; at least 90 s after WiFi is up), read
  `g /api/v1/log/stats logstats-1.json` at once. Expect: `live` true, `send_errors` 0 (was 28),
  `sent` > 0, `socket_errors` 0, `resolve_errors` 0, `send_stalls` 0 or small, `replayed` ≤ 32 × (1 +
  `send_stalls`); `send_retries` > 0 is fine (the fix at work). Report every field.
- Packets: `tcpdump -nr $W/syslog-1.pcap 2>/dev/null | wc -l` should equal `sent` (± lines logged between
  the end of the capture and the stats read). Payload with `tcpdump -nr $W/syslog-1.pcap -A`: first lines
  carry "(replayed) " ("(replayed) " lines may reappear after a stall); PRI only `<131>`, `<132>`,
  `<134>`; no password text (`grep -ci pass`, look only).
- Marker: `M=syslog-probe-$(date +%H%M%S)`; start
  `sudo -n timeout 20 tcpdump -p -ni "$IF" -A -c 5 udp port 5514 and host 10.1.90.44 > $W/marker-1.txt 2>&1 &`,
  `sleep 2`, then `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/$M.txt` → **404** "File does not
  exist" (d172c0c: 303 See Other); after the capture ends, `grep "File does not exist: /config/$M.txt"
  $W/marker-1.txt` → a `<134>` line.
- Second boot to see it is not luck: start the same background capture to `syslog-1b.pcap`, reboot, and
  record the same stats as `logstats-1b.json` and the same packet count.

## 2. File delete answers (7 min)

On the settings partition only:
- Missing file: `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/no-such-file.txt` → 404 "File does
  not exist".
- Missing folder: `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/no-such-folder` → 404 "File does
  not exist" (same text).
- Protected folders: `-X POST $B/delete/config/certs` → 403 "Protected folder: mount point or needed by
  the firmware"; `-X POST $B/delete/config` → 403 with the same text. Do NOT send a folder delete for any
  other folder (an empty one would really be removed).
- `g /fileserver/config/ cfg-list-2.html`: every file row with a plain name (e.g. config.ini) has a link
  and a Delete button; the `certs` row (type "directory") has a link but no Delete button.

## 3. Quick WiFi and picture repeat (5 min)

`ping -c 200 -i 0.2 -W 3 10.1.90.44` while downloading `/capture` 10 times (JPEG check each: 200,
image/jpeg, starts FF D8, ends FF D9, decodes). Expect 0-1 % loss and 10 of 10 complete pictures.

## 4. Restore (3 min)

- `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini` → 200; `/reboot`.
- After the boot: `/api/v1/log/stats` → `enabled` false; `g /fileserver/config/ cfg-list-4.html` lists the
  same files as `cfg-list-0.html`. Leave the spare on WiFi.

## Report

Per step: pass/fail with the numbers (all stats fields from 1 and 1b, pcap packet counts, HTTP codes, ping
loss, pictures complete). Keep pcaps and logs in `$W`. Stop and report at the first surprise.
