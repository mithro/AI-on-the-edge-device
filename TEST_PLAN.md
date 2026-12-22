# Test plan: remaining bench tests, no card changes (22 Dec 2026, build d172c0c, branch storage-split)

> **Build under test:** commit `d172c0c`, version `v16.1.0-129-gd172c0c`, branch storage-split of
> github.com/mithro/AI-on-the-edge-device (the build in bench-test-bins). Companion plan:
> TEST_PLAN-card-d172c0c.md.

Board: ONLY the spare ESP32-CAM, MAC a4:f0:0f:76:46:64 on rpi4-esp /dev/ttyESP32CAM, WiFi ansells-iot,
10.1.90.44. Not the meter cameras, not Home Assistant (no power cycling: the bench Pi's power is only via
Home Assistant). Nothing in this plan writes to the SD card in the spare (the unrelated, unprepared 8 GB
card): all uploads go to the settings partition in flash (`/config/...`), and step 0.5 stops the plan if
that partition is not mounted. No secrets (WiFi or HTTP passwords) in summaries or saved files you pass on.
Stop at the first surprise that could leave the board unreachable over USB. Do not press the flash LED
endpoints (`/capture_with_flashlight`, `/lighton`, `/lightoff`, diag `led=off`). Never use `?force=1`.
Never call `/GPIO`, `/mqtt_publish_discovery`, `/editflow?task=cam_settings`. `/doinit`, `/flow_start`,
`/setPreValue(.html)` and `/editflow?task=test_take|test_align|cutref` are called **only** in the A1 gate
rows (once each, in the order given, and only after 0.5 showed the card failing its card check): this
build refuses them with 503 before anything runs. Any other answer there: stop, report, call none of the
rest. Never call them anywhere else in this plan, except one more cutref in G2 (row 5, the same 503, and
only if A1's cutref row gave it). `/editflow?task=copy` is called only with the paths written in C, G and
E (each refused, or naming no existing source, or the config.ini.new → config.ini copy in flash).

Background: build 7c5e843 passed the short repeat (pictures complete, 0-1 % ping loss on defaults) but
not these tests; d172c0c adds nine commits on top of it (four up to 6d52973, five since; `git diff 7c5e843 d172c0c`;
docs-fork/wifi-in-flash.md, section on running without a card):
- the flow endpoints (`/doinit`, `/json`, `/value`, `/flow_start`, `/setPreValue(.html)`,
  `/editflow?task=test_take|test_align|cutref` and the card copies of `?task=copy`) answer 503 with the
  reason whenever the flow task was not started because the card is unusable: "SD card missing: ...",
  "SD card failed the card check: ..." or "SD card failed the folder check (or config.ini missing): ...",
  each "REST API <endpoint> not available" (before, `/json` and `/value` gave 403 "Flow not (yet)
  started" with a card that failed its check, and `/doinit` ran InitFlow());
- `/editflow?task=copy|cutref` only use the files the setup pages need (anything else 403), an unknown
  or missing task answers 400, and every task answers exactly once (no trailing "DeviceIsBusy" / "Device
  Busy");
- config.ini is saved by the pages through `/config/config.ini.new` and
  `/editflow?task=copy&in=/config/config.ini.new&out=/config/config.ini` (copied to config.ini.tmp, then
  renamed over config.ini in flash: never missing or half written), not delete + upload;
- the "No /sdcard/config/config.ini: flow ... not started" ERROR is logged at every boot without
  config.ini, also when a critical flag (here the card check) is set;
- since 6d52973 (84e4061..d172c0c): a copy that does not fit the settings partition (ENOSPC) answers 507
  "Copy failed: not enough space in the settings partition" (config.ini / the old file kept), a card copy
  with ENOSPC 500 "Copy failed: <in> -> <out>: not enough space on the card"; cutref checks each step (500
  "CutImage failed: ..."); cutref, test_take and test_align run only while no round runs, checked idle ->
  claim of the shared PSRAM region -> idle again, else "Device Busy" (was "DeviceIsBusy"; also the old
  outer busy answer) or 500 "Out of memory" (region not reserved at boot); a round that finds the region
  in use skips its capture with status "No camera image (shared PSRAM in use for <holder>)" (or "...
  (shared PSRAM not reserved)", "... (picture too large for the shared PSRAM)"); a model install keeps
  room to replace the reference image; the refusal / copy / cutref error lines on the card log are
  rate-limited (one per minute per kind) and now read "... (details on the serial console only; ...)",
  with the paths on the serial console at INFO level. On this bench (card failing its card check, no
  flow) the card gate answers test_take, test_align and cutref **before** the idle / claim check, so
  neither "Device Busy" nor "Out of memory" can appear here; 507 needs a full settings partition (not
  provoked).

This plan covers what is left: (A) the HTTP API without a usable card, including the new 503 gate,
(B) the Host header check, (C) settings (config.ini) in flash, by the old delete + upload path and the new
safe-replace path, (G) the `/editflow` copy / cutref path rules and one response per request (run right
after C), (D) WiFi settings in flash, (E) remote syslog, (F) OTA over WiFi with rollback confirmation and
refusal of an image without the fork marker. Order: 0, A, B, C, G, E, F, with D recorded at every boot.
F uses a **synthetic** image (this build with its marker bytes changed and its hash left wrong, so it can
never be installed). The real stock v16.1.0 image is tried only in the card plan (TEST_PLAN-card-d172c0c.md
step 1.5), after the card in the spare has been imaged and taken out, so a failed refusal can never let
stock firmware write to that card. Total about 2 h 50 min.

Same methods as the last plans: check `sha256sum -c SHA256SUMS` in the bench-test-bins checkout (build
d172c0c, `diag/`, version `v16.1.0-129-gd172c0c`); keep the serial log the whole time (it is the record
for boot lines and for the ESP_LOG-only lines named below); pings from ten64
`ping -c 100 -i 0.2 -W 3 10.1.90.44`; "JPEG check" = HTTP 200, `image/jpeg`, starts FF D8, ends FF D9,
decodes.

esptool runs **on rpi4-esp** (port /dev/ttyESP32CAM, where the earlier flashes ran), never on ten64; copy
what it reads (otadata) to `$W` on ten64. The serial logger has to release the port for it, as before.
Syntax: the commands below are esptool v4 (`esptool.py read_flash`, `read_mac`, `image_info --version 2`,
`--after no_reset`). Check `esptool.py version` on rpi4-esp first; esptool v5 spells them `esptool
read-flash`, `read-mac`, `image-info` (no `--version` option) and `--after no-reset`. Use the spelling of the
installed version.

**Never reset the board (esptool, serial DTR/RTS, /reboot) between a successful /ota_direct upload and
the log line "New firmware confirmed"** (section F): a reset then makes the bootloader roll back.

## Setup on ten64 (once)

```
CAM=10.1.90.44; B=http://$CAM
BINS=<your bench-test-bins checkout>             # holds diag/ and SHA256SUMS
W=~/local/espcam/bench-d172c0c; mkdir -p $W; cd $W
BIN_BYTES=$(stat -c %s $BINS/diag/AI-on-the-edge.bin); echo "app image $BIN_BYTES bytes"   # 1,741,072 (0x1a9110) at d172c0c; must be < 1835008 (ota_1)
T64=$(ip -4 route get $CAM | sed -n 's/.* src \([0-9.]*\).*/\1/p'); echo "ten64 address towards the camera: $T64"
# GET: saves the body to $W/<name> and the headers to $W/<name>.hdr, prints "code type bytes  path -> name".
# Name defaults to the path with every character other than A-Za-z0-9._- turned into _ (e.g. _sysinfo.out).
g() { local f=${2:-$(printf %s "$1" | tr -c 'A-Za-z0-9._-' _).out}
      curl -sS --max-time 30 -o "$W/$f" -D "$W/$f.hdr" -w "%{http_code} %{content_type} %{size_download}  $1 -> $f\n" "$B$1"; }
# Host header probe: POST /delete of a file that does not exist on the settings partition (changes nothing)
hp() { curl -sS --max-time 15 -o /dev/null -w "%{http_code}  Host=[$1]\n" -X POST -H "Host: $1" "$B/delete/config/hostcheck-probe.txt"; }
up() { curl -sS --max-time 30 "$B/api/v1/wifi" | python3 -c 'import json,sys; d=json.load(sys.stdin); print("uptime_s",d["uptime_s"],"rssi",d["rssi"])'; }
```

The functions live only in the shell that defined them: if your shell does not keep state between
commands, put the block in `$W/env.sh` and start every command with `. $W/env.sh`.

Write the otadata decoder `$W/otadata.py` (used in 0.4 and F):

```python
import struct, sys, zlib
d = open(sys.argv[1], "rb").read()
names = {0: "NEW", 1: "PENDING_VERIFY", 2: "VALID", 3: "INVALID", 4: "ABORTED", 0xFFFFFFFF: "UNDEFINED"}
run = None
for off in (0, 0x1000):
    seq, = struct.unpack_from("<I", d, off)
    state, crc = struct.unpack_from("<II", d, off + 24)
    if seq == 0xFFFFFFFF:
        print(hex(off), "empty"); continue
    ok = zlib.crc32(d[off:off + 4], 0xFFFFFFFF) == crc       # same CRC as the bootloader / otatool.py
    print(hex(off), "seq", seq, "-> slot", "ota_%d" % ((seq - 1) % 2), "state", names.get(state, hex(state)),
          "crc", "ok" if ok else "BAD (entry ignored by the bootloader)")
    if ok and state not in (3, 4) and (run is None or seq > run):   # INVALID / ABORTED entries are skipped
        run = seq
print("bootloader runs:", "ota_%d (seq %d)" % ((run - 1) % 2, run) if run else "ota_0 (no usable entry)")
```

The running slot is the entry with the highest seq among those with a good CRC that are not INVALID or
ABORTED (the script prints it).

Write the one-response checker `$W/raw1.py` (used in G and the card plan; it only sends the GET it is
given, then `GET /uptime` on the same connection if the device kept it open). It counts the HTTP status
lines that came back for one request, compares the body with Content-Length (or the end of a chunked
body), and looks for a busy answer ("DeviceIsBusy" up to 6d52973, "Device Busy" since):

```python
import re, socket, sys
host, path = sys.argv[1], sys.argv[2]

def read_answer(s, idle=3.0):          # everything until 3 s of silence or the device closes
    s.settimeout(idle); buf, closed = b"", False
    while True:
        try:
            d = s.recv(4096)
        except socket.timeout:
            break
        if not d:
            closed = True; break
        buf += d
    return buf, closed

def chunked_extra(body):              # bytes left after the end of a chunked body (-1: not a complete one)
    i = 0
    while True:
        j = body.find(b"\r\n", i)
        if j < 0:
            return -1
        try:
            n = int(body[i:j].split(b";")[0], 16)
        except ValueError:
            return -1
        i = j + 2 + n
        if body[i:i + 2] != b"\r\n":
            return -1
        i += 2
        if n == 0:
            return len(body) - i

def statuses(buf):
    return [x.decode() for x in re.findall(rb"(?m)^HTTP/1\.[01] (\d{3})", buf)]

s = socket.create_connection((host, 80), timeout=10)
s.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\n\r\n" % (path, host)).encode())
buf, closed = read_answer(s)
head, _, body = buf.partition(b"\r\n\r\n")
m = re.search(rb"(?im)^content-length: *(\d+)", head)
if m:
    extra = len(body) - int(m.group(1)); framing = "content-length %s, body %d" % (m.group(1).decode(), len(body))
elif re.search(rb"(?im)^transfer-encoding: *chunked", head):
    extra = chunked_extra(body); framing = "chunked"
else:
    extra = -1; framing = "no length"
st = statuses(buf)
print("request", path)
print("status lines", st, "|", framing, "| extra bytes after the response", extra)
busy = buf.count(b"DeviceIsBusy") + buf.count(b"Device Busy")   # old and new busy answer
print("DeviceIsBusy / Device Busy", busy, "| closed by device", closed)
print("body:", body[:160].decode("utf-8", "replace").replace("\r", "").replace("\n", " | "))
ok = len(st) == 1 and extra == 0 and busy == 0
if not closed:                          # connection kept: the next request must get exactly its own answer
    s.sendall(("GET /uptime HTTP/1.1\r\nHost: %s\r\n\r\n" % host).encode())
    st2 = statuses(read_answer(s)[0]); print("follow-up /uptime on the same connection:", st2)
    ok = ok and st2 == ["200"]
s.close()
print("ONE RESPONSE: PASS" if ok else "ONE RESPONSE: FAIL")
```

Run it as `python3 -I $W/raw1.py $CAM '<path?query>'`. A handler that answers 403 through
`httpd_resp_send_err()` returns ESP_FAIL, and the web server then closes the connection: "closed by
device True" is expected there (no follow-up request).

## 0. Baseline (10 min)

0.1 `cd $BINS && sha256sum -c SHA256SUMS` → all OK; `$BINS` holds build d172c0c
   (`strings -n 8 $BINS/diag/AI-on-the-edge.bin | grep -m1 v16.1.0-129-gd172c0c` finds the version), and
   `BIN_BYTES` < 1835008.

0.2 `g /sysinfo sysinfo.json; g "/info?type=GitRevision" rev.txt; g "/info?type=Hostname" host.txt`
   Expect 200; firmware / gitrevision name d172c0c. If the board runs anything else (likely the first
   time: the bench ran 7c5e843 or a later bench build before): flash the four files from `$BINS/diag` as in
   the last plan, step 1 (no erase; the spare only, which Tim allowed), and start again. `NAME=$(cat $W/host.txt)`.

0.3 Basic auth must be off: `g /api/v1/storage storage-0.json` → 200 (not 401). If 401, stop and report
   (HTTP credentials are set in the WiFi settings; this plan assumes they are not).

0.4 otadata before anything (this resets the board once, which is fine now), on rpi4-esp:
   `esptool.py --chip esp32 -p /dev/ttyESP32CAM -b 460800 read_flash 0xd000 0x2000 otadata-0.bin`, copy to
   `$W`, `python3 $W/otadata.py $W/otadata-0.bin`.
   Expect (USB flash with ota_data_initial.bin): one entry seq 1 → ota_0, VALID, crc ok; the other empty
   (both empty is possible too: then the bootloader runs ota_0; note which).
   Wait for the board to be back on WiFi (`up` answers), 60 s more. Boot record for D.

0.5 Save `g /api/v1/storage storage-0b.json` after the reset and read it. Expect: `settings.mounted` true
   (**if false, stop**: `/sdcard/config` would then resolve to the card), `card_present` true, `card_failed`
   false, partition 2 (`log`) and 3 (`img`) `present` false / `mounted` false, partition 1 as the card has it
   (a FAT first partition is mounted read only at `/sdcard/ro`), `writers.ready` false,
   `log_manifest` / `img_manifest` "not read" or "partition N not mounted". Serial: "Basic card check (read
   only)" then "(E2) partition log missing", "Preallocated text logs / image stores not started: no usable SD
   card", "Flow not started (...)", "MQTT not enabled in config, not started" or "Config file not
   readable", **new in this build** ERROR "No /sdcard/config/config.ini: flow (scheduled capture + AI
   reading) not started. WiFi and the API run; upload config.ini to /config/ and reboot" (now logged with
   the card-check flag set too; also in `/api/v1/log/recent`), then "Initialization failed. Flow task start
   aborted. Loading reduced web interface...". The card state for the gate (A1): the card answers but its
   partitions 2 and 3 are missing, so the boot sets SDCARD_CHECK_BAD and skips the folder check (it only
   runs on a card that passed the card check; main.cpp, sdcard_check.cpp): the flow endpoints must name
   "SD card failed the card check", not "SD card missing" or "the folder check".

0.6 `g /fileserver/config/ cfg-list-0.html`: 200; record the files listed. Expect no `config.ini`, no
   `config.ini.new`, no `config.ini.tmp`, no `*.jpg.tmp` and no `wlan.ini` in the list (wlan.ini is never
   listed; leftover `*.jpg.tmp` would have been removed at boot with an INFO "Removed N leftover *.jpg.tmp
   file(s) from /sdcard/config"). Also `g /api/v1/wifi wifi-0.json`,
   `g /api/v1/diag diag-0.json` (camera `idle_power_down.mode` full, `xclk_mhz` 10, no overrides).
   (If a config.ini is listed although plan runs so far never uploaded one: the unrelated card has a
   `config/` folder on its first FAT partition and the firmware seeded from it. Stop and report: C and E
   assume no config.ini.)

## A. HTTP API without a usable card (20 min + 5 min for the gate rows + 10 min for A2)

A1. Current state: card present but unprepared (status flag SDCARD_CHECK_BAD, critical: flow not
started; the folder check did not run). Run each `g` call as written (one call per path, each saves body
and headers), compare with "Expect". Nothing here writes to the card.

| Request | Expect |
|---|---|
| `g /capture cap1.jpg` | 200, JPEG check (VGA 640x480: built-in camera defaults without the flow) |
| `g /img_tmp/raw.jpg raw1.jpg` | 200, JPEG check (plain camera capture without the flow) |
| `curl -sS --max-time 6 -o $W/stream.bin $B/stream` (curl exits 28, fine) | `multipart/x-mixed-replace`, at least 1 complete JPEG in `stream.bin` (count FF D8 ... FF D9) |
| `g /api/v1/diag diag-a1.json` (after the stream) | camera `idle_power_down.asleep` "full", wakes went up (one per capture above) since 0.6, no wake failures |
| `g /sysinfo sysinfo-a1.json`; `g "/info?type=IP" ip-a1.txt`; `g /starttime starttime-a1.txt`; `g /uptime uptime-a1.txt`; `g /rssi rssi-a1.txt`; `g /cpu_temperature temp-a1.txt`; `g /heap heap-a1.txt` | each 200, plain values (IP 10.1.90.44, RSSI negative) |
| `g /metrics metrics.txt` | 200, device metrics only (no per-number sequence metrics) |
| `g /statusflow statusflow-a1.txt` | 200 "Flow task not yet created" |
| `g /json json-a1.txt`; `g /value value-a1.txt`; `g /value.html valuehtml-a1.txt` | each **503** text/plain "SD card failed the card check: REST API /json not available" (/value and /value.html: "... REST API /value not available"). Changed in this build: 7c5e843 answered 403 "Flow not (yet) started ...". Headers: `grep -ci '^access-control-allow-origin' $W/json-a1.txt.hdr` → 1 (exactly one copy). Not "SD card missing" (that needs no card at boot: card plan step 7) and not "folder check" |
| `g /save save.txt` | 503 "No usable SD card: /save needs card partition 3 (use /capture to get the image)" |
| `g /ota ota.txt` | 503 "Error: SD card not available (/sdcard/firmware is not accessible), so /ota cannot stage an update. ... POST it to /ota_direct ..." |
| `g / root.html` | Two possible answers, both a pass; record which. (a) The unrelated card's partition 1 is mounted (`storage-0b.json`: partition 1 `mounted` true): **200** with the reduced critical-error page ("We have one or more critical errors", "SD card failed the card check ...", links to /api/v1/storage and /api/v1/log/recent). (b) Partition 1 not mounted: **503** built-in storage page listing partition states and linking /sysinfo, /capture, /ota_direct. Never a crash. |
| `g "/api/v1/log?kind=message" log-a1.txt`; `g "/api/v1/log/days?kind=message" logdays-a1.txt`; `g /log logpage-a1.txt`; `g /data data-a1.txt` | each 503 "Log not available (no SD card, card failed, log partition or this log kind missing, ...)" |
| `g /api/v1/images images-a1.json`; `g "/api/v1/image?kind=roi&slot=0" image-a1.bin` | each 503 "No image index (no card or no log partition)" |
| `g "/editflow?task=data" ef-data.txt`; `g "/editflow?task=namenumbers" ef-names.txt`; `g "/editflow?task=tflite" ef-tflite.txt` | each 200, empty list / empty string |
| `g /api/v1/log/recent recent-a1.txt` | 200 text/plain, boot lines, no password text (`grep -ci pass` lines: look, do not paste values) |
| `g /api/v1/log/stats logstats-a1.json` | 200 JSON, `enabled` false, `ring_count` > 0 |
| `g /api/v1/wifi wifi-a1.json`; `g "/api/v1/tasks?window_ms=1000" tasks-a1.json` | each 200 JSON, `connected` true |

Gate rows (new in this build; the only place this plan calls these endpoints, see the safety rules at the
top). Only after the /json row above gave the card-check 503. One call each, in this order, comparing each
answer before the next call; the first answer that is not the 503 below: **stop**, keep the serial log,
report, call none of the remaining rows. The gate (`flow_card_gate.cpp`, called first in each handler)
answers before any flow step, InitFlow(), camera step or file access, and (for test_take, test_align and
cutref) before the new idle / shared-PSRAM claim check, so no "Device Busy" or "Out of memory" here. The order puts the harmless
fallbacks first (`/setPreValue` without `value=` only reads; `/flow_start` without a flow task answers
403) and `/doinit` last. Each answer: 503, text/plain, exactly one `Access-Control-Allow-Origin` header.

| Request | Expect (503 body, exactly) |
|---|---|
| `g /setPreValue spv-a1.txt` | "SD card failed the card check: REST API /setPreValue not available" |
| `g "/setPreValue.html?numbers=main" spvh-a1.txt` | "SD card failed the card check: REST API /setPreValue.html not available" (the endpoint is named without its query) |
| `g /flow_start flowstart-a1.txt` | "SD card failed the card check: REST API /flow_start not available" (7c5e843: 403 "Flow start triggered by REST API, but flow is not active") |
| `g "/editflow?task=test_align" ef-talign-a1.txt` | "SD card failed the card check: REST API /editflow?task=test_align not available" |
| `g "/editflow?task=cutref&in=/config/reference.jpg&out=/img/tmp/ref0.jpg&x=0&y=0&dx=20&dy=20" ef-cutref-a1.txt` | "SD card failed the card check: REST API /editflow?task=cutref not available" (the card gate comes before cutref's parameter and path checks; those are tested in the card plan) |
| `g "/editflow?task=test_take" ef-ttake-a1.txt` | "SD card failed the card check: REST API /editflow?task=test_take not available" (no camera step: the flash LED stays off; `g /api/v1/diag diag-a1g.json` camera wakes unchanged since `diag-a1.json`) |
| `g /doinit doinit-a1.txt` | "SD card failed the card check: REST API /doinit not available" (7c5e843 ran InitFlow() here) |

After the gate rows: `g /statusflow statusflow-a1g.txt` still "Flow task not yet created"; `up` shows the
uptime still counting (no reboot); `g /api/v1/log/recent recent-a1g.txt` has no line caused by these requests (the gate logs
nothing), and serial shows no flow set-up (no model load, no "Init" of flow steps, no MQTT start). The other critical-error
text ("Flow not available (critical error at boot): ...", PSRAM / heap / camera) and the folder-check text
cannot be reached on this bench: host tests in `jomjol_flowcontroll/test/host` cover them.

Then 100 pings: loss ≤ 1 %.

A2. Card failing at runtime (no card writes: the card is switched off, see wifi-in-flash.md "sd=unmount").
- `g "/api/v1/diag?sd=unmount" sdoff.json` → 200, `actions[0]` `"param":"sd"`, `"result":"ESP_OK"`,
  `pins_reset` > 0. Serial/ring: WARN "SD card disabled, SDMMC host shut down via /api/v1/diag ...".
- `g /api/v1/storage storage-a2.json` → `card_failed` true, every partition `mounted` false.
  `g /api/v1/diag diag-a2.json` → `sdmmc.host_running` false, `shut_down_by_diag` true.
- `g / root-a2.html` → 503 page saying the card stopped answering and was switched off.
- Repeat from the A1 table: `g /capture cap-a2.jpg`, `g /img_tmp/raw.jpg raw-a2.jpg` (JPEG check),
  `g /api/v1/wifi wifi-a2.json`, `g /sysinfo sysinfo-a2.json`, `g /metrics metrics-a2.txt`,
  `g /api/v1/log/recent recent-a2.txt` (200), `g "/api/v1/log?kind=message" log-a2.txt` and
  `g /api/v1/images images-a2.json` (503). 100 pings ≤ 1 % loss.
- `g /json json-a2.txt` → still 503 "SD card failed the card check: REST API /json not available": the
  gate goes by the flags the boot set (the runtime switch-off does not change them). The "SD card missing"
  503 only comes with no card at boot, which needs the card pulled (card plan, TEST_PLAN-card-d172c0c.md
  step 7). Do not repeat the other gate rows here.
- The board stays in this state until the reboot in C3 (that reboot ends it).

## B. Host header check (12 min; basic auth off)

Rules (jomjol_wlan/host_check.cpp): with basic auth off, every request other than GET/HEAD, the
state-changing GETs (/ota, /reboot, /doinit, /save, /editflow, /lighton, /api/v1/wifi?ps=, /api/v1/diag with
parameters) and the sensitive reads (`/fileserver/config/...`: the settings, Host-checked so a page on
another site cannot read them) needs a Host header that is an IPv4 literal (four dotted decimal parts,
no leading zeros), an IPv6 literal in brackets, the device hostname, `hostname.local`, a name in config.ini
`[System] AllowedHosts`, each optionally with `:port`, or no Host header. Refused: 403 text/plain
"Forbidden: the Host name "<host>" is not allowed for this request (Host header check, ...". Allowed probe
answer: 303 (delete of a missing file; it changes nothing).

B1. Probes:

| Probe | Expect |
|---|---|
| `hp 10.1.90.44`, `hp 10.1.90.44:80`, `hp "$NAME"`, `hp "$NAME.local"`, `hp "$NAME:80"`, `hp "[fe80::1]"` | 303 |
| `curl -sS --http1.0 -H 'Host:' -o /dev/null -w '%{http_code}\n' -X POST $B/delete/config/hostcheck-probe.txt` (no Host) | 303 |
| `hp evil.example`, `hp "$NAME.evil.example"`, `hp 010.1.90.44`, `hp 10.1.90`, `hp 10.1.90.44.evil.example`, `hp espbench.test` | 403 with the "Forbidden: the Host name ..." text (look at one body) |

B2. GETs: `curl -sS -o /dev/null -w '%{http_code}\n' -H 'Host: evil.example' $B/api/v1/storage` → 200 (read
only, not checked). Same Host on `$B/fileserver/config/` → 403 (sensitive read). Same Host on `$B/reboot` →
403, and `up` shows uptime still counting (no reboot). Same Host on `"$B/api/v1/diag?mdns=off"` → 403
(nothing changed: `g /api/v1/diag diag-b2.json` mDNS still on). Same Host on
`"$B/editflow?task=copy&in=/config/config.ini.new&out=/config/config.ini"` → 403 with the "Forbidden: the
Host name ..." text (the Host check answers before the handler; there is no config.ini.new yet anyway, so
nothing could be copied).

B3. POST /ota_direct with a bad Host is refused before anything is read:
`curl -sS -o /dev/null -w '%{http_code}\n' -H 'Host: evil.example' -H 'Content-Type: application/octet-stream' --data-binary 'x' $B/ota_direct` → 403.

AllowedHosts is tested in C (after a reboot). Record every code in the report table.

## C. Settings (config.ini) in flash (30 min)

The firmware's settings API is the file server on the settings partition (LittleFS in flash, mounted at
`/sdcard/config`): `POST /upload/config/<name>` (raw body; refuses an existing file with 400 "File already
exists"), `GET /fileserver/config/<name>` (a sensitive read: Host-checked, no CORS header),
`POST /delete/config/<name>`, and (new in this build) `GET /editflow?task=copy&in=/config/config.ini.new&out=/config/config.ini`,
which copies the uploaded `config.ini.new` to `config.ini.tmp` and renames that over `config.ini`
(CopyFileReplace, file_copy.cpp: config.ini is never missing or half written; on any failure 500 "Copy
failed: <in> -> <out>" and config.ini kept; if the copy does not fit the settings partition, which needs
room for config.ini and config.ini.tmp at once, 507 "Copy failed: not enough space in the settings
partition" plus a rate-limited ERROR in the log, config.ini kept: not expected here, the partition is
nearly empty). This copy is flash only, so it works with the card failing its check
(the card copies of the same task do not, see G). The web pages now save config.ini this way
(readconfigcommon.js SaveConfigTextToServer: delete a leftover config.ini.new, upload config.ini.new, copy,
delete config.ini.new); up to 7c5e843 they deleted config.ini and uploaded it again. C tests both paths.
config.ini is read at boot (`[System] AllowedHosts`, `[Syslog]`, `TimeZone`) and by the flow.

Paths in `in=` / `out=` are page paths, as the pages send them: `/config/...`, `/img/tmp/...` (or the old
`/img_tmp/...`). The firmware puts `/sdcard` in front itself (`editflow_sdcard_path`), so
`in=/config/config.ini.new` is the file `/sdcard/config/config.ini.new` in flash, and an `in=` that already
starts with `/sdcard` names `/sdcard/sdcard/...` and is refused (G1).

C1. Make `$W/config-c.ini`:

```
[System]
TimeZone = ACST-9:30ACDT,M10.1.0,M4.1.0/3
AllowedHosts = espbench.test
```

(No [MQTT], so MQTT stays off; with the card failing its check the flow does not start either.) And
`$W/config-c2.ini` = the same three lines plus a fourth, so a replace is visible by its hash:

```
; saved through config.ini.new (bench C2b)
```

C2. Old path: delete, then upload (the file server as before; config.ini does not exist yet):
- `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini` → 200 (no file: INFO "File does not
  exist: /config/config.ini" in `/api/v1/log/recent`; nothing else happens).
- `curl -sS -w ' %{http_code}\n' -H 'Content-Type: application/octet-stream' --data-binary @$W/config-c.ini $B/upload/config/config.ini`
  → 200 "File uploaded successfully".
- Same command again → 400 "File already exists".
- `g /fileserver/config/config.ini config-c.read; sha256sum $W/config-c.ini $W/config-c.read` → equal.
  Headers: `grep -ci '^access-control-allow-origin' $W/config-c.read.hdr` → 0 (no CORS header).
- `hp espbench.test` → still 403 (AllowedHosts is only read at boot).

C2b. New safe-replace path, the steps of SaveConfigTextToServer() by hand, over the existing config.ini:
- `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini.new` → 200 (no file yet: "File does
  not exist" INFO, as above). 200, not 303: config.ini.new is in the server's no-redirect list.
- `curl -sS -w ' %{http_code}\n' -H 'Content-Type: application/octet-stream' --data-binary @$W/config-c2.ini $B/upload/config/config.ini.new`
  → 200 "File uploaded successfully". Same command again → 400 "File already exists".
- `g /fileserver/config/config.ini.new cfgnew-c.read` → sha256 = config-c2.ini; no CORS header (as above);
  `curl -sS -o /dev/null -w '%{http_code}\n' -H 'Host: evil.example' $B/fileserver/config/config.ini.new` →
  403 (read-sensitive like everything in /config/).
- `g /fileserver/config/config.ini config-c2pre.read` → still sha256 of config-c.ini (the upload did not
  touch config.ini).
- `g "/editflow?task=copy&in=/config/config.ini.new&out=/config/config.ini" copy-c2b.txt` → **200 "Copy
  Done"** (works although the card failed its check: no card needed for this copy).
- `g /fileserver/config/config.ini config-c2b.read` → sha256 = config-c2.ini (replaced).
- `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini.new` → 200 "File successfully deleted".
- `g /fileserver/config/ cfg-list-c2b.html` → config.ini listed; no config.ini.new, no config.ini.tmp.
- Failure path: the same copy again, now with config.ini.new gone:
  `g "/editflow?task=copy&in=/config/config.ini.new&out=/config/config.ini" copy-c2b-fail.txt` → **500**
  text/plain "Copy failed: /sdcard/config/config.ini.new -> /sdcard/config/config.ini" (no ": not enough
  space ..." suffix and not 507: the source is missing, ENOENT, not ENOSPC). Then config.ini
  sha256 still = config-c2.ini (`g /fileserver/config/config.ini config-c2c.read`), and the listing has no
  config.ini.tmp (`g /fileserver/config/ cfg-list-c2c.html`).
- Security checks, each must leave config.ini unchanged (read it back once at the end: sha256 =
  config-c2.ini):
  - `g "/editflow?task=copy&in=/config/config.ini&out=/img/tmp/x" copy-c2-out.txt` → **403** "Not allowed:
    copy only from /img/tmp/ to /img/tmp/ or /config/<name>.jpg" (copying the settings out of /config/
    onto the card is refused; no card access, so no 503 either).
  - `g "/editflow?task=copy&in=/sdcard/config/config.ini.new&out=/sdcard/config/config.ini" copy-c2-dbl.txt`
    → 403 (same text: with the `/sdcard` prefix written in, it names `/sdcard/sdcard/...`; only the exact
    page paths are allowed).
  - `g "/editflow?task=copy&in=/config/config.ini.new&out=/config/Config.ini" copy-c2-case.txt` → 403
    (exactly config.ini.new → config.ini, nothing else).
  - The Host-checked variant is in B2 (403 before the handler).

C3. `curl -sS -w ' %{http_code}\n' $B/reboot` → 200 (reboot page). Board back on WiFi within 2 min (`up`
shows a small uptime). Boot record for D. This reboot also ends the A2 card switch-off:
`g /api/v1/storage storage-c3.json` like 0.5 again.
- `g /fileserver/config/config.ini config-c3.read` → same sha256 as config-c2.ini (no migration rewrite:
  none of its keys is migrated; the comment line stays).
- `hp espbench.test` → 303 now; `hp "espbench.test:80"` → 303; `hp evil.example` → 403.
- Serial: "[System] AllowedHosts: 1 extra host name(s) for the Host header check" (ESP_LOGI, serial only:
  not in /api/v1/log/recent). No "No /sdcard/config/config.ini" ERROR at this boot (config.ini exists).
- `g /json json-c3.txt` → still 503 "SD card failed the card check: REST API /json not available" (a
  config.ini does not make the card usable).
- `g /date date-c3.txt` (or the log lines' times) show local time +10:30 once NTP is set (TimeZone from
  flash).

C4. Keep config.ini for G and E (E replaces it). The original state (no config.ini) comes back at E5.

## G. /editflow copy / cutref path rules and one response per request (15 min; right after C)

No reboot; the board is still in the C3 boot (card failed its check, config.ini = config-c2.ini). Rules
(server_path.cpp `server_path_editflow_copy` / `server_path_editflow_cutref`, MainFlowControl.cpp
`handler_editflow`), checked in this order for copy: `in=` and `out=` present and at most 127 characters
(else 400 "copy needs in= and out= (at most 127 characters each)"); wlan.ini in either path → 403 "Not
allowed to use wlan.ini"; path rules → 403 "Not allowed: copy only from /img/tmp/ to /img/tmp/ or
/config/<name>.jpg"; then, only for an allowed copy that uses the card (in= in /img/tmp/), the card gate →
503 "SD card failed the card check: REST API /editflow?task=copy not available". Allowed copies: in= a
file in /img/tmp/ (written exactly so: no "//", no "." / ".." names, no '~', '\\', control or non-ASCII
characters, not protected), out= a file in /img/tmp/ or a plain `<name>.jpg` directly in /config/ (not
starting with '.' or ' '), or exactly /config/config.ini.new → /config/config.ini (C2b). cutref: the card
gate first (on this card every cutref answers 503, whatever its parameters: A1), then its parameters
(400) and path rules (403; card plan 4.6), then idle -> shared-PSRAM claim -> idle ("Device Busy" / 500
"Out of memory"), then the cut (500 "CutImage failed: ..." on a failed step). An unknown or missing task
→ 400 "Unknown task (namenumbers, data, tflite, copy, cutref, test_take, cam_settings or test_align)". A
refused copy / cutref logs one WARN per minute at most per kind ("editflow copy refused (details on the
serial console only; at most one such message per minute)"), without the paths (those go to the serial
console only, at INFO level: "editflow copy refused: /sdcard/... -> /sdcard/..."). Nothing in G can write: every request below is refused before any file is
opened, or names a source that does not exist.

G1. Requests (each with `g`, file names as given; compare code and body):

| Request (`g "/editflow?task=copy&..." <file>`) | Expect |
|---|---|
| `in=/config/config.ini&out=/img/tmp/x` (`g1a.txt`; also in C2b) | 403 "Not allowed: copy only from ..." (out of /config/) |
| `in=/config/ref0.jpg&out=/img/tmp/ref0.jpg` (`g1b.txt`) | 403, same text (the old CopyReferenceToImgTmp direction, removed from the pages) |
| `in=/img/tmp/a.jpg&out=/config/config.ini` (`g1c.txt`) | 403, same text (config.ini only from config.ini.new) |
| `in=/img/tmp/a.jpg&out=/config/model.tflite` (`g1d.txt`) | 403 (not a .jpg) |
| `in=/img/tmp/a.jpg&out=/config/certs/a.jpg` (`g1e.txt`) | 403 (not directly in /config/) |
| `in=/img/tmp/a.jpg&out=/config/.a.jpg` (`g1f.txt`) | 403 |
| `in=/img/tmp/a.jpg&out=/log/message/slot_00.txt` (`g1g.txt`) | 403 (slot file) |
| `in=/img/tmp/a.jpg&out=/ro/html/index.html` (`g1h.txt`) | 403 |
| `in=/img/tmp//a.jpg&out=/config/ref0.jpg` (`g1i.txt`) | 403 ("//") |
| `in=/img/tmp/../manifest.txt&out=/img/tmp/x` (`g1j.txt`) | 403 (".."; curl leaves a query string as written) |
| `in=/config/wlan.ini&out=/img/tmp/w` (`g1k.txt`) | 403 "Not allowed to use wlan.ini" |
| `in=/img/tmp/a.jpg&out=/config/wlan.ini` (`g1l.txt`) | 403 "Not allowed to use wlan.ini" |
| `in=/img/tmp/nope.jpg&out=/config/nope.jpg` (`g1m.txt`) | **503** "SD card failed the card check: REST API /editflow?task=copy not available" (path allowed, card needed) |
| `in=/img_tmp/nope.jpg&out=/img/tmp/nope2.jpg` (`g1n.txt`) | 503, same text (old page prefix /img_tmp/ maps to /img/tmp/) |
| `in=/config/config.ini.new` without `out=` (`g1o.txt`) | **400** "copy needs in= and out= (at most 127 characters each)" |
| `in=/img/tmp/$L&out=/config/a.jpg` with `L=$(printf 'a%.0s' $(seq 128))` (`g1p.txt`) | 400, same text (in= too long) |

Plus `g /editflow ef-none.txt` (no query) and `g "/editflow?task=bogus" ef-bogus.txt` → each **400**
"Unknown task (namenumbers, data, tflite, copy, cutref, test_take, cam_settings or test_align)" (7c5e843
sent no answer at all for these: curl timed out).

After G1: `g /fileserver/config/ cfg-list-g.html` lists the same files as `cfg-list-c2c.html` (no
nope.jpg, no *.tmp); `g /fileserver/config/config.ini config-g.read` → sha256 = config-c2.ini.
`g /api/v1/log/recent recent-g.txt`: one WARN "editflow copy refused (details on the serial console only; at
most one such message per minute)" for the first refusal, and if G1 took over a minute a second one
("editflow copy refused (details on the serial console only; N more since the last such message; at most
one such message per minute)"); `grep 'editflow copy refused' $W/recent-g.txt | grep -c 'img\|config\|wlan\|manifest'`
→ 0 (no requested paths in the log; the serial log has them, at INFO). The wlan.ini refusals and the 400s
are not logged.

G2. One response per request. For each request below: `python3 -I $W/raw1.py $CAM '<request>'
| tee $W/raw-g2-<n>.txt` → last line "ONE RESPONSE: PASS" (exactly one status line, no bytes after the
response, no "DeviceIsBusy" / "Device Busy"; where the device keeps the connection, the follow-up `/uptime` on it gets
exactly one 200):

| n | Request | Status line | Connection |
|---|---|---|---|
| 1 | `/editflow?task=bogus` | 400 | kept (follow-up 200) |
| 2 | `/editflow?task=copy&in=/config/config.ini&out=/img/tmp/x` | 403 | closed by the device (handler returns ESP_FAIL) |
| 3 | `/editflow?task=copy&in=/img/tmp/nope.jpg&out=/config/nope.jpg` | 503 | kept |
| 4 | `/editflow?task=copy&in=/config/config.ini.new&out=/config/config.ini` (no config.ini.new: the C2b failure case again) | 500 | kept |
| 5 | `/editflow?task=cutref&in=/config/reference.jpg&out=/img/tmp/ref0.jpg&x=0&y=0&dx=20&dy=20` | 503 (card gate, before the idle / claim check) | kept |
| 6 | `/editflow?task=tflite` | 200 | kept |

(Row 6: the list task answers chunked through the file server's handler; raw1.py checks the chunk framing.) Without a flow, 7c5e843 did not add
"DeviceIsBusy" here either (that came only during a round's "Take Image" / "Aligning"; the busy text is
"Device Busy" since cb8ce2e); the round-time check is in the card plan, 4.6. What G2 shows on this bench: one answer for rows 1-6, where 7c5e843 gave none
for row 1 and "Copy Done" for row 4 even when nothing was copied.

Afterwards config.ini still = config-c2.ini (`g /fileserver/config/config.ini config-g2.read`), uptime
still counting.

## D. WiFi settings in flash (10 min, spread over the boots of 0.4, C, E and F)

The WiFi settings file (`/sdcard/config/wlan.ini`) is never served, listed, uploaded or deleted over HTTP,
so it is checked without reading it. Record after **every** boot: 0.4 (esptool reset), C3 (/reboot), the
hard reset below, E3, E4 (if run), E5, F2 (OTA restart), F3 (/reboot, then the reset of the otadata read)
and F6. Use a step tag in the file names (e.g. `recent-d-c3.txt`):
- WiFi source: `g /api/v1/log/recent recent-d-<step>.txt` and look for "Using WiFi settings from flash
  (/sdcard/config/wlan.ini)" (a LogFile line, so it is in the RAM ring; the serial log shows it too), and
  no "not confirmed yet (never connected)" warning and no "using the WiFi settings stored by the WiFi
  driver". If the board says it uses the WiFi driver's stored settings (or the SD card's), there is no
  usable flash copy: note it as a finding and carry on (do not try to create one: that needs the setup
  access point or a card wlan.ini, both outside this plan).
- `g "/info?type=SSID" ssid-d-<step>.txt` → ansells-iot; `g "/info?type=IP" ip-d-<step>.txt` → 10.1.90.44;
  `g "/info?type=Hostname" host-d-<step>.txt` unchanged.
- `g /api/v1/wifi wifi-d-<step>.json` → `connected` true, `set_storage_calls` 0,
  `driver_calls_while_connected` 0, `set_config_calls` (record; expect 1), `disconnects` small, RSSI in the
  usual range.
- `g /sysinfo sysinfo-d-<step>.json` → `wlan_secret_on_readonly_card` false.
- Leak checks (once): `g /fileserver/config/wlan.ini wlan-leak.txt` → 404; `cfg-list` of
  `/fileserver/config/` has no wlan.ini;
  `curl -sS -w ' %{http_code}\n' -H 'Content-Type: application/octet-stream' --data-binary 'x' $B/upload/config/wlan.ini`
  → 403 "Not allowed to upload wlan.ini". Only when the boot line says the settings come from flash (then
  the file exists, and even a broken check would end in 400 "File already exists" before opening it).
  Do NOT probe `/delete/config/wlan.ini`. `/editflow?task=copy` with wlan.ini as in= or out= → 403 "Not
  allowed to use wlan.ini": G1 (requests `g1k`, `g1l`).
- One hard reset over USB (after C3, before E), on rpi4-esp: `esptool.py --chip esp32 -p /dev/ttyESP32CAM
  read_mac` (resets into the ROM and back). Expect the same WiFi source line, same IP, `up` answers within
  2 min.

## E. Remote syslog (25 min)

Settings: config.ini `[Syslog]` `Enabled` (true|false), `Host` (name or IPv4), `Port` (default 514),
`Level` (1 error .. 4 debug, default 3), `Format` (3164|5424), `Facility` (16..23, default 16 = local0).
Read at boot from the settings partition (also without a card). Only LogFile lines are sent (plain
ESP_LOG lines, e.g. the Host-check warning or the /ota_direct refusal, are not). Packets wait up to 60 s
after WiFi for NTP time, then the last 32 ring lines are sent marked "(replayed) "; at most 50 packets/s.
RFC 3164 shape: `<PRI>Mmm dd hh:mm:ss HOSTNAME TAG: message` (local time; without time: `<PRI>TAG:
message`). PRI = 16*8 + severity: 131 error, 132 warning, 134 info, 135 debug.

E1. Listener on ten64, unprivileged port 5514 (does not touch any syslog daemon on 514), bound to ten64's
address on the camera's network only (`$T64`), not to every interface. Write `$W/udplisten.py`:

```python
import socket, sys, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind((sys.argv[2], int(sys.argv[1])))       # ten64's IoT-side address only
while True:
    d, a = s.recvfrom(2048)
    print(time.strftime("%H:%M:%S"), a[0], d.decode("utf-8", "replace"), flush=True)
```

`python3 $W/udplisten.py 5514 "$T64" > $W/syslog-capture.txt &` (note the PID; stop only that process at
E5). Check it listens: `ss -ulnp | grep 5514` shows `$T64:5514`.

E2. Replace config.ini, by the new safe-replace path (C2b) over the config.ini from C (config.ini stays in
place the whole time):
- `$W/config-e.ini` = config-c.ini plus:

```
[Syslog]
Enabled = true
Host = <T64>
Port = 5514
Level = 3
Format = 3164
Facility = 16
```

  (put the address from setup, `$T64`, in place of `<T64>`; no spaces in values.)
- `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini.new` → 200;
  `curl -sS -w ' %{http_code}\n' -H 'Content-Type: application/octet-stream' --data-binary @$W/config-e.ini $B/upload/config/config.ini.new`
  → 200; `g "/editflow?task=copy&in=/config/config.ini.new&out=/config/config.ini" copy-e2.txt` → 200 "Copy
  Done"; `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini.new` → 200.
- `g /fileserver/config/config.ini config-e.read` → same sha256 as config-e.ini;
  `g /fileserver/config/ cfg-list-e2.html` → no config.ini.new, no config.ini.tmp.

E3. `curl -sS -w ' %{http_code}\n' $B/reboot`. Boot record for D. Within 2 min of WiFi:
- `syslog-capture.txt` has lines from 10.1.90.44; the first ones start "(replayed) " (at most 32), then live
  lines. PRI only 131/132/134 (Level 3: no 135). Header `Mmm dd hh:mm:ss <NAME> <TAG>: ` with time
  +10:30 within a few seconds of ten64's clock (or `<PRI>TAG: msg` lines if NTP was not set within 60 s:
  note it).
- `g /api/v1/log/stats logstats-e3.json` → `enabled` true, `live` true, `sent` > 0, `send_errors` 0,
  `resolve_errors` 0.
- Marker: `M=syslog-probe-$(date +%H%M%S); curl -sS -o /dev/null -X POST $B/delete/config/$M.txt` →
  within 2 s a line `<134>... File does not exist: /config/$M.txt` in the capture.
- Refused-copy WARN: `curl -sS -o /dev/null -w '%{http_code}\n' "$B/editflow?task=copy&in=/config/config.ini&out=/img/tmp/x"`
  → 403, and within 2 s a `<132>...` line "editflow copy refused (details on the serial console only; at
  most one such message per minute)" in the capture, with no path in it. (First refusal since the
  E3 boot, so the per-minute limit does not hold it back.)
- No password text in the capture (`grep -ci pass`; look, do not paste values).
- If nothing arrives but `sent` > 0 and `send_errors` 0: ten64's firewall probably drops it. Check with
  `sudo timeout 30 tcpdump -ni any -c 5 udp port 5514` (read only, ends after 30 s at most). Do not change
  firewall rules; report it.

E4. Optional, 5 min: same with `Format = 5424` (config.ini replaced as in E2, reboot; boot record for D): lines
`<134>1 YYYY-MM-DDThh:mm:ss.mmmZ <NAME> <TAG> - - - message` (UTC; the date is the board's UTC date).

E5. Turn it off and restore the original state:
- `curl -sS -w ' %{http_code}\n' -X POST $B/delete/config/config.ini` → 200 (the old delete path: the only way
  back to "no config.ini"); `curl -sS -w ' %{http_code}\n' $B/reboot`.
- After the boot (boot record for D): `g /api/v1/log/stats logstats-e5.json` → `enabled` false, `live`
  false; no new lines in the capture for 2 min after the boot (a marker delete shows nothing);
  `g /fileserver/config/ cfg-list-e5.html` lists the same files as `cfg-list-0.html` (no config.ini, no
  config.ini backup, no config.ini.new, no config.ini.tmp). Serial and `/api/v1/log/recent`: the "No
  /sdcard/config/config.ini: flow ... not started ..." ERROR again (as at 0.5). If a config.ini is back: the unrelated card's `config/` folder seeded it (see 0.6):
  report it and stop before F.
- Stop the listener (its PID only). `hp espbench.test` → 403 again.

## F. OTA over WiFi, rollback confirmation, image without fork marker refused (35 min)

Endpoint: `POST /ota_direct`, body = raw app .bin, `Content-Type: application/octet-stream` (else 415),
Host check as in B. Order of checks in `handler_ota_direct()` (code/components/jomjol_fileserver_ota/
server_ota.cpp): Content-Type (415), empty body (411), running app still pending verify (503), larger than
the OTA partition (413), shorter than the 320-byte image start (400 "body too small to be a firmware
image"); then on the first chunk, in `ota_check_image()`: image magic E9 and app description magic, chip id
(400, never flashable), project name (400 "image is of another project (...)"), fork marker (400 "image
has no 'aiote-fork/storage-split/1' fork marker ..."). The last two are refused unless `?force=1` (never use
it). All of these come **before** the flow is stopped and before `esp_ota_begin()`: nothing is written and
nothing restarts. They are logged with ESP_LOG only (serial console), **not** in `/api/v1/log/recent` and
not sent to syslog. The new app starts pending verify; the confirm task marks it valid once WiFi has an
IP, the web server runs and the flow start settled (here the no-flow path settles at once), else after
120 s; not confirmed within 5 min → rollback. There is no HTTP field for the OTA state: the evidence is the
log lines and otadata (read only after the confirmation).

F1. Board on its own boot from E5, idle, `up` answers. `g /api/v1/log/recent recent-f1.txt` has no "New
firmware" line.

F2. Same image over WiFi (`$BIN_BYTES` bytes, 1,741,072 = 0x1a9110 at d172c0c; partition ota_1 holds 1,835,008):
```
curl -sS --max-time 300 -H 'Expect:' -H 'Content-Type: application/octet-stream' \
  --data-binary @$BINS/diag/AI-on-the-edge.bin -w ' %{http_code}\n' $B/ota_direct
```
- Expect 200 "Firmware update successful ($BIN_BYTES bytes). Rebooting in 5s." (the number of bytes
  is the image size); serial "ota_direct: new firmware version: v16.1.0-129-gd172c0c", "writing to partition ota_1 at offset 1900544", "... bytes
  written and verified, rebooting"; restart about 5 s later.
- Boot (boot record for D): bootloader loads the app at 0x1d0000. WARN "New firmware: confirmed once WiFi
  has an IP address, ... Do not reboot or power it off until then" (this is the rollback-pending state),
  then INFO "New firmware: flow start settled (no flow (init errors or no card))", then "New firmware
  confirmed (WiFi, web server and flow start are up; confirm task), rollback cancelled" and "Confirm task
  stack: ...". Expect the confirmation within about 1 min of WiFi; it must come within 5 min.
- If you can catch it while pending (poll from when the board pings):
  `curl -sS -H 'Content-Type: application/octet-stream' --data-binary 'x' -w ' %{http_code}\n' $B/ota_direct`
  → 503 "... the running firmware is not confirmed yet ...". After the confirmation the same probe gives
  400 "body too small to be a firmware image". (The pending window may be too short to catch: the log
  lines are the evidence then.)
- If instead serial shows "rollback to the previous firmware": record it, the board comes back on ota_0
  (same build). Report as a finding; carry on with F3.
- Nothing may reset the board until "New firmware confirmed" (no esptool, no /reboot).

F3. After the confirmation: `curl -sS -w ' %{http_code}\n' $B/reboot` → 200 (not 503 "Reboot refused").
The boot loads 0x1d0000 again and logs no "New firmware" WARN (already valid). Boot record for D. Then read
otadata on rpi4-esp as in 0.4 (`otadata-f3.bin`; this resets the board, which is fine now; boot record for
D) → highest good entry seq 2 → ota_1, VALID, crc ok; seq 1 entry still there; "bootloader runs: ota_1".
Wait for WiFi again; `g "/info?type=GitRevision" rev-f3.txt` → d172c0c.

F4. Fork-marker refusal with a **synthetic** image (safe by construction). The image is this same d172c0c
build with one byte changed: the first byte of the fork marker at image offset 288 (24-byte image header +
8-byte first segment header + 256-byte `esp_app_desc_t` = `ota_fork_desc_offset` in server_ota.cpp, where
the linker puts `aiote_fork_app_desc`: magic "FORK", tag "aiote-fork/storage-split/1"). "FORK" becomes
"XORK", and the image's checksum and appended SHA-256 are **not** fixed. So the project name check passes
and the marker check must refuse it; if that check were broken, `esp_ota_end()` would still reject the
image (checksum / hash: 400 "image validation failed, image is corrupted") without changing the boot
partition, and the board would stay on d172c0c. Write `$W/make_xork.py`:

```python
import hashlib, sys
src, out = sys.argv[1], sys.argv[2]
d = bytearray(open(src, "rb").read())
OFF = 288  # 24 image header + 8 first segment header + 256 esp_app_desc_t (ota_fork_desc_offset, server_ota.cpp)
TAG = b"aiote-fork/storage-split/1"
assert d[0] == 0xE9 and d[32:36] == bytes.fromhex("3254cdab"), "not an ESP32 app image"
assert d[OFF:OFF + 4] == b"FORK" and d[OFF + 4:OFF + 32].rstrip(b"\0") == TAG, "fork marker not at 288"
assert d[23] == 1 and hashlib.sha256(d[:-32]).digest() == d[-32:], "source image hash not valid"
print("source", src, len(d), "bytes, version", d[48:80].split(b"\0")[0].decode(), "project", d[80:112].split(b"\0")[0].decode())
d[OFF] = ord("X")
assert hashlib.sha256(d[:-32]).digest() != d[-32:]
open(out, "wb").write(d)
print("wrote", out, len(d), "bytes; marker now", bytes(d[OFF:OFF + 4]).decode(),
      "; appended sha256 left wrong on purpose (esp_ota_end would reject it)")
```

(Checked on the 7c5e843 `diag/AI-on-the-edge.bin`, and again on a d172c0c build of storage-split
(1,741,072 bytes, version v16.1.0-129-gd172c0c, project AI-on-the-edge): the asserts pass, exactly one byte
differs, at offset 289 in `cmp -l` numbering. The asserts stop the script on any build where this would
not hold.)

- `python3 -I $W/make_xork.py $BINS/diag/AI-on-the-edge.bin $W/xork-d172c0c.bin` → "marker now XORK".
  `sha256sum $W/xork-d172c0c.bin` for the report. Optional cross-check on rpi4-esp (copy the file there):
  `esptool.py image_info --version 2 xork-d172c0c.bin` reports the checksum and / or validation hash
  invalid (v5: `esptool image-info`). If esptool calls it valid: stop, do not upload, report.
- Upload **without** force:
  ```
  curl -sS --max-time 120 -H 'Expect:' -H 'Content-Type: application/octet-stream' \
    --data-binary @$W/xork-d172c0c.bin -w ' %{http_code}\n' $B/ota_direct
  ```
- Expect 400 "Firmware update failed: image has no 'aiote-fork/storage-split/1' fork marker: stock
  AI-on-the-Edge-Device firmware (or another fork layout) would not find its settings on this camera and
  would start its setup access point; add ?force=1 to flash it anyway (then the camera may need a USB flash
  to come back)". The device answers after the first chunk and, as more than 16 KiB of the body is left
  unread, closes the connection (`Connection: close`), so curl may instead report a send error /
  connection reset: then the serial log decides.
- Evidence either way (serial log only, see the F intro): "OTA: ota_direct: firmware upload, $BIN_BYTES bytes"
  then ERROR "OTA: ota_direct: image has no 'aiote-fork/storage-split/1' fork marker ...", and **no**
  "ota_direct: new firmware version", "writing to partition" or restart. Do not look for it in
  `/api/v1/log/recent` or the syslog capture (it is not there by design). `up` shows the uptime still
  counting; `g "/info?type=GitRevision" rev-f4.txt` still d172c0c. Do NOT retry with `?force=1`.
- Failure cases:
  - 400 "image validation failed, image is corrupted" (serial: "new firmware version" and "writing to
    partition ota_0 ..."): the marker check failed, the validation caught it. The board still runs
    d172c0c from ota_1 (boot partition unchanged), but ota_0 now holds a partly written, invalid image.
    Record F4 as FAIL, report at once, and do not run the card plan's stock test (its step 1.5) until the
    check is fixed. Ask before putting a good image back into ota_0 (an F2-style upload).
  - 200, or the board restarts into anything but d172c0c: stop, keep the serial log, recover over USB by
    flashing the four d172c0c files from `$BINS/diag` as in the last plan step 1 (no erase), and report at once.

F5. Content-Type check (harmless):
`curl -sS -H 'Content-Type: text/plain' --data-binary 'x' -w ' %{http_code}\n' $B/ota_direct` → 415.
(The real stock v16.1.0 image is tried in the card plan, TEST_PLAN-card-d172c0c.md step 1.5, with the card out of
the board.)

F6. End state: one more `curl -sS -w ' %{http_code}\n' $B/reboot` (clears any runtime state); after the
boot (boot record for D) `g /api/v1/diag diag-f6.json` → idle full, xclk 10, no overrides, reboot_guard
0/false; 100 pings ≤ 1 % loss; `g /fileserver/config/ cfg-list-f6.html` as at 0.6. The board stays on
d172c0c running from ota_1 (fine; same build as ota_0), on WiFi, no config.ini (nor config.ini.new /
config.ini.tmp).

## Stop conditions

- esptool cannot connect, or the board boot-loops / panics twice in a row: stop, keep the serial log, report.
- Board not back on WiFi 5 min after a reboot: look at the serial log; if it is up but not on WiFi, stop.
- `settings.mounted` false (0.5): stop before any upload.
- A config.ini appears that this plan did not upload (0.6, E5): stop and report.
- The synthetic image (F4) written or accepted: see F4's failure cases, then stop.
- A gate row in A1 answers anything but its 503: stop at once, call none of the remaining gate rows.
- A refused `/editflow` copy (C2b security checks, G1) answers 200 "Copy Done", or config.ini changes when it
  should not (its sha256 after C2b, G1 and G2 must stay that of config-c2.ini): stop and report.

## Report

One table per section: step, expected, got, pass/fail, note (HTTP codes and the first line of each body),
including the A1 gate rows (exact 503 texts), both config.ini paths in C (old delete + upload, new
config.ini.new + copy, the 500 failure case and the refused copies, with the config.ini sha256 after each),
and G1 / G2 (codes, bodies, the raw1.py lines per request, the refusal WARN lines without paths).
Also: otadata before / after F (decoded lines), the WiFi source line and /api/v1/wifi counters after every
boot (D), the syslog capture's first 10 and last 10 lines with the marker line (E; hostnames fine, no
password text), the synthetic image's sha256 and the F4 answer with its serial lines, any serial
WARN/ERROR lines not expected above, and how long each section took. Files stay in `$W` on ten64.
