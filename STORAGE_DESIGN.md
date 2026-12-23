# Storage split design (fork of AI-on-the-Edge-Device v16.1.0)

Status: design for implementation, 2026-12-21. Base: upstream tag v16.1.0 (a1ccda2).
Target: ESP32-CAM (AI-Thinker style), 4 MB SPI flash (assumed from build config, not yet
measured), 4 MB+ PSRAM, ESP-IDF 5.3.1.

## Goals (from the owner, verbatim where quoted)

1. Card split into three partitions:
   1. "read only" data: web pages and AI model(s).
   2. "logs" and other text based data.
   3. image saving.
2. "Writes should be mainly append and never rewrite."
3. "Preallocate all the files."
4. "When writing text files, find the last newline in the file and start writing over the empty
   blocks. Ideally cache and write whole blocks at a time."
5. "For image files, allocate the expected maximum size of the file and just write the front
   part so the end is just extra garbage."
6. Settings (config.ini, reference images, MQTT certs, WiFi settings) live in ESP32 flash.
7. Remote syslog "like the tasmota and other systems do".
8. An endpoint to read the camera image directly without a card (stock /capture,
   /capture_with_flashlight and /stream already do this via CCamera::CaptureToHTTP; they must
   keep working with no card).
9. On card failure the device stays on WiFi and the API keeps working. Only the human web pages
   and the scheduled capture + AI reading stop. "It's fine if only script/API setup works when
   the sdcard does not exist."

Boot without a card, WiFi settings in flash, early MQTT and direct-to-flash OTA are owned by the
separate "WiFi config into ESP32 flash" work. This document owns everything else about storage.

## Flash layout (code/partitions.csv)

| Name     | Type | SubType  | Offset   | Size   | Notes                                 |
|----------|------|----------|----------|--------|---------------------------------------|
| nvs      | data | nvs      | 0x9000   | 16K    | WiFi driver, prevalue (see below)     |
| otadata  | data | ota      | 0xD000   | 8K     |                                       |
| phy_init | data | phy      | 0xF000   | 4K     |                                       |
| ota_0    | app  | ota_0    | 0x10000  | 1792K  | firmware 1,488 KB today               |
| ota_1    | app  | ota_1    | 0x1D0000 | 1792K  |                                       |
| settings | data | littlefs | 0x390000 | 448K   | LittleFS, mounted at /sdcard/config   |

Changing the partition table needs one USB flash per camera; OTA cannot change it. That first
USB flash must also write `ota_data_initial.bin` at 0xD000 (or erase 0xD000-0xEFFF), or the
bootloader may follow stale otadata into ota_1, which now starts in the middle of the old ota_0.
The settings partition is not written by the flash. Full commands: `docs/FLASHING.md`.
Never OTA between stock firmware and this firmware, in either direction (both need USB); what
each direction does is in `docs/FLASHING.md`. This firmware on the stock table (no `settings`
partition, `settings_fs_partition_exists()` false) logs it at error level and keeps WiFi + API
where it can: see "Upgrading from a stock card".

### Settings partition

- LittleFS (vendored component `code/components/esp_littlefs`, from github joltwallet/esp_littlefs,
  pinned tag). Mounted at `/sdcard/config` (14 chars, under ESP_VFS_PATH_MAX 15). ESP-IDF VFS
  picks the longest matching prefix, so `/sdcard/config/...` goes to LittleFS while the rest of
  `/sdcard` goes to card partition 2. This keeps every upstream `/sdcard/config/...` path working.
  Mount it before the card.
- Formatting: only when the partition holds no LittleFS superblock (the "littlefs" magic is not
  in block 0 or 1): erased flash, or old firmware bytes (stock ota_1 covered 0x390000). A
  LittleFS that exists but fails to mount (corruption, or a newer on-disk version) is NOT
  formatted: the partition stays unmounted and the error is logged, so `wlan.ini` survives.
  sdkconfig.defaults pins the on-disk version (`CONFIG_LITTLEFS_MULTIVERSION`,
  `CONFIG_LITTLEFS_DISK_VERSION_2_1`) and turns LittleFS asserts off
  (`CONFIG_LITTLEFS_ASSERTS` unset), so corruption returns an error instead of a boot loop.
- Holds: config.ini, ref*.jpg, reference.jpg, align.txt, certs/, models uploaded through /ota,
  wlan.ini (WiFi work: the firmware reads WiFi settings from `/sdcard/config/wlan.ini`; a card's
  `/sdcard/wlan.ini` on partition 2 is imported only after a successful connection, then deleted
  from the card; see docs-fork/wifi-in-flash.md). The setup access point writes wlan.ini here
  directly, marked unconfirmed until it gets an IP address. A wlan.ini that can only be read from
  the read-only partition 1 (`config_seed/wlan.ini` from an older prep tool, or the top of a stock
  card) is copied into flash at boot, marked unconfirmed, only if partition 2 has none and flash has
  no wlan.ini or an unconfirmed one (once per card file); it is never deleted from partition 1
  (main.cpp `ImportWlanFromReadOnlyCard`). Any wlan.ini (or copy) found at boot in `config_seed/`, at the top
  of partition 1 or in a stock card's `config/` sets `"wlan_secret_on_readonly_card": true` in
  `/api/v1/storage` and `/sysinfo` (main.cpp `CheckWlanSecretOnReadOnlyCard`, logged as a warning).
- Reading over HTTP (`server_path_read_refused` / `server_path_read_sensitive`, server_path.cpp):
  the file server never lists or serves `/sdcard/ro/config_seed/**` or a stock card's
  `/sdcard/ro/config/**` (an old config.ini with MQTT / InfluxDB passwords and certificate keys
  that can never be deleted from the read-only partition), wlan.ini anywhere, or a name that may
  resolve to another file (`.`/`..`, `~` short names, `\`, control bytes, bytes >= 0x80); `send_file`
  refuses the same. `/sdcard/config/**` is served only with the Host header check
  (basic_auth_host_ok(), DNS rebinding) and without `Access-Control-Allow-Origin: *`.
- align.txt (fast alignment values) is written only with alignment algorithm 2 (the only reader)
  and only when its values differ from the stored ones; the values in RAM are not reloaded from
  the file after each round.
- Seeding: if `/sdcard/config/config.ini` does not exist after mount and the card's read-only
  partition has `/sdcard/ro/config_seed/`, copy every file from there into `/sdcard/config/`,
  except models (`*.tfl`, `*.tflite`), which stay in `/sdcard/ro/models`, and `wlan.ini` (and its
  copies), which is never seeded: on the read-only partition its password could never be deleted.
  The prep script puts wlan.ini at the top of partition 2 instead, for the WiFi import.
  While copying config.ini, rewrite any `Model = /config/<name>` (any section, any whitespace) to
  `Model = /ro/models/<name>`. Before copying, the seed's size (rounded up to 4 KiB blocks, plus
  a block per file and two per directory, plus 16 KiB reserve) is checked against the free space
  from `esp_littlefs_info`; if it does not fit, nothing is copied. A failed or interrupted seed
  leaves `/sdcard/config/seed_failed.txt` holding the seed's signature (file count and bytes) and
  the attempt count; the same seed is tried at most twice, so a broken seed cannot rewrite the
  flash on every boot. A changed seed, or deleting the marker, allows a new attempt.
- No config.ini and no seed: logged at error level, naming the likely cause (see "Upgrading from
  a stock card"); the device runs unconfigured: it joins WiFi, the API and /capture work, the flow
  is not started (main.cpp checks config.ini before InitializeFlowTask). A missing config.ini
  never starts the setup access point; only missing WiFi settings do (no wlan.ini in flash or on
  the card, none kept by the WiFi driver), or unconfirmed ones in flash that get no IP address within
  10 minutes of boot.
- Model lookup fallback: if a configured model path does not exist and its basename exists in
  `/sdcard/ro/models/`, use that and log a warning (once per configured path).
- prevalue: moves out of the file `/sdcard/config/prevalue.ini` into NVS namespace `prevalue`,
  one key per number name (string value, same text the ini used: `name\ttime\tvalue`). NVS
  appends entries, so no file rewrite every round.
  - Keys: `n<name>` when the name is 1-14 printable ASCII characters; otherwise
    `h<FNV-1a hash of name>`, then `h<hash>.1` .. `h<hash>.7` when another name already holds a
    key (the stored name is compared on load and before a write). Different prefixes keep the
    two schemes from colliding.
  - One-time import: if NVS has no entry for any number and the old ini exists, import it. After
    the import is committed to NVS the ini is renamed to `prevalue.ini.imported`, so an NVS erase
    (main.cpp erases NVS on ESP_ERR_NVS_NO_FREE_PAGES) cannot re-import a stale value.
  - Locking: SetPreValue() runs in the HTTP and MQTT tasks. A recursive mutex in
    ClassFlowPostProcessing guards the prevalue fields, the saved-value cache and the NVS writes;
    doFlow() holds it for the post-processing of a round.
  - Writes: an entry is written when its value changes, or, for an unchanged value, when the
    stored timestamp is older than PreValueAgeStartup/4 (at least 60 s). Upstream rewrote the
    file every round with the time of the last good reading.
  - Effect on the startup window: after a reboot the loaded time can be up to PreValueAgeStartup/4
    older than the last good reading, so the prevalue is accepted only if the last good reading
    was within 75% to 100% of PreValueAgeStartup (never longer than configured). The first rate
    check after a reboot also divides by a slightly longer time. Storing the true last-change
    time separately was considered and not done: the startup check needs the time of the last
    good reading, not of the last change, and only a write every round would record that. The
    error is on the safe side (a stale prevalue is dropped, not trusted); a smaller divisor
    means more NVS writes.
  - Age check only with a set clock (`prevalue_age.cpp`, host tests in
    `code/components/jomjol_flowcontroll/test/host`). Stock v16.1.0 compares the saved time with
    `time()` once, at flow init (`LoadPreValue` from `ReadParameter`). After a power-on the clock
    still reads 1970 then (flow init is a few seconds after WiFi start, before NTP), so the age is
    negative, a value of any age is trusted, and with `MaxRateValue` set (default `AbsoluteChange`)
    every later reading is rejected as "Rate too high" (the rejected round keeps the old prevalue).
    The fork:
    - Clock set at flow init (`getTimeIsSet()`, year 2022 or later; e.g. a soft reboot): decided
      there, by the stock rule (age in minutes > `PreValueAgeStartup` = expired).
    - Clock not set: the value stays loaded but unused (`PreValueOkay` false, "pending"; one INFO
      line). The first round with a set clock decides it, before anything in that round uses it,
      with the same rule and the round's time as "now" (one INFO line with the result).
    - The round's time is the image time, except when the picture was taken before the clock was set
      (before 2022; round 1 after a power-on usually takes it before NTP) and the clock is set by
      post-processing time: then it is the current time (`preValueAgeNow()`, one INFO line). The whole
      round uses it (age decision, rate, the reading's stamps and with them the NVS save, data log,
      MQTT/JSON timestamp), so no prevalue is saved with a 1970 stamp while the clock is set. With the
      clock still not set the image time is kept, as stock. So round 1's data-log line and its
      MQTT/webhook/JSON timestamps carry the post-processing time when its picture was taken before NTP,
      while that round's picture and ROI image files keep their 1970 time.
    - A round whose previous accepted reading is stamped before 2022 (taken with the clock unset) and
      whose own time is 2022 or later (NTP set the clock in between) has no rate (`preValueRateTimeUnknown()`,
      one INFO line): `ReturnRateValue` stays empty and the `RateChange` max-rate check is skipped
      (`AbsoluteChange` is still checked). Stock divided by the decades in between, so any reading passed.
    - Clock still not set in a round: not used in that round, so that reading is taken as read, as
      after an expired value (one WARN line per loaded value). An accepted reading, or a value set
      through `/setPreValue`, replaces the pending one. A value set by hand while the clock is unset
      is stamped 1970 and so is dropped at the next boot (saved time not trustworthy, BAD_STAMP).
    - A saved time before 2022 (written by a round without a set clock, or unparsable) or more than
      5 minutes in the future is not trusted: the value is not used (WARN line). With a set clock
      stock took a future time as fresh and a 1970 time as expired; with an unset clock it trusted
      both.
    - While pending, the prevalue readout (`/value?all=true&type=prevalue`) says "PreValue too old", as for
      an expired value, but MQTT, JSON "pre", openmetrics, the webhook and the data log still show the
      saved value, and `checkDigitIncreaseConsistency` (if enabled) still compares with it, as stock does
      for an expired value.
    - The saved time is parsed with its `%z` offset (`preValueParseTime()`): UTC from the date fields and
      the offset, so a TimeZone change or the repeated hour at the end of daylight saving does not shift
      it. Entries without an offset (older or hand-written ones) parse as stock (`mktime`, `tm_isdst = -1`).
    - Consequence: without NTP and without a clock set otherwise, a saved prevalue is never used
      after a reboot (the first reading is taken as read); stock always used it.
    - The one-time import of an old single-number `prevalue.ini` (no name column) keeps its stock
      code: it never sets `PreValueOkay`, so it is not affected.

### Upgrading from a stock card

A card used with stock firmware has one FAT partition with the settings in `config/`. With this
firmware `/sdcard/config` is the LittleFS mount, which hides a FAT `config/` folder at that path.
`tools/sdcard/prepare_sdcard.py` builds the new three-partition card and copies a camera's old
`config/` into `config_seed/` (its models into `models/`); the first boot then seeds the settings
partition from it. Steps: `docs/FLASHING.md`.

An unprepared stock card still gives WiFi + API (never the flow or the web pages: partitions 2
and 3 are missing, so the card counts as failed the card check). `sd_partitions` mounts its one
FAT partition as partition 1, read only, at `/sdcard/ro`; `settings_fs_legacy_card()` recognises
it (no partitions 2 and 3 in the MBR, a `config/` folder). Then:
- With the settings partition: the settings are seeded from `/sdcard/ro/config` (same rules as
  `config_seed/`), and its top-level `wlan.ini` is copied into flash once (see "Holds" above).
- Without it (stock partition table after an OTA, see above): `settings_fs_mount_legacy_card()`
  mounts the same partition a second time, read only, at `/sdcard` (a small diskio driver over
  `sd_partitions_raw_read`, writes refused), as upstream did. `/sdcard/wlan.ini` and
  `/sdcard/config/config.ini` are then the card's files: the WiFi work uses that wlan.ini as is
  (the flash copy is unavailable, so it is neither imported nor deleted), MQTT without the flow
  and syslog read config.ini. Nothing is written.

## Card layout (MBR, made by tools/sdcard/prepare_sdcard.py)

| # | Mount (VFS)   | Size (default)        | FS    | Label    | Firmware access        |
|---|---------------|-----------------------|-------|----------|------------------------|
| 1 | /sdcard/ro    | 64 MiB @ 4 MiB offset | FAT16 | AIOTE_RO | read only, enforced    |
| 2 | /sdcard       | 256 MiB or more (*)   | FAT32 | AIOTE_LOG| raw in-place writes    |
| 3 | /sdcard/img   | rest of card          | FAT32 | AIOTE_IMG| raw in-place writes    |

All partitions start on 4 MiB boundaries (SD erase/allocation units).
(*) Partition 2 grows past 256 MiB when the image index sized for the card's image slots needs
it (8 GB card: 364 MiB), unless `--log-mib` is given; see "Image index size".

- One `sdmmc_card_t` init (1-bit mode, same pins/speed as upstream). Read the MBR, register one
  FatFS physical drive per partition with a small diskio shim that adds the partition's LBA
  offset and range-checks every access. FatFS sees each partition as a whole "super floppy"
  volume. Mount with esp_vfs_fat_register + f_mount. (ESP-IDF's VolToPart is const auto-detect,
  so esp_vfs_fat_sdmmc_mount cannot mount partitions 2 and 3.)
- Partition 1 shim: disk_write returns RES_WRPRT, so the firmware cannot change it.
- The shim also exposes `storage_raw_write(part, lba_in_partition, buf, count)` and
  `storage_raw_read(...)` for the preallocated-file writers.
- Never format a card partition from the firmware. If a partition fails to mount, mark it
  unavailable and carry on (no auto-format: the owner prepares cards on a PC).
- Partition 1 contents: `html/` (web pages, as upstream sd-card/html), `models/` (*.tflite),
  `config_seed/` (initial settings), `demo/` (optional).
- Upstream paths under `/sdcard/html` change to `/sdcard/ro/html`.

### Partition 2: text files (all preallocated, zero-filled by the prep script)

Directory layout (slot = day number since 1970 modulo slot count):

| Path                                   | Slots | Slot size | Content                        |
|----------------------------------------|-------|-----------|--------------------------------|
| /sdcard/log/message/slot_NN.txt        | 32    | 4 MiB     | message log (LogFile)          |
| /sdcard/log/data/slot_NN.txt           | 32    | 1 MiB     | data CSV (one line per round)  |
| /sdcard/log/images/slot_NN.txt         | auto  | auto      | image index (slot,time,len,..) |

#### Image index size

The image index must still hold the line of every image the image slots hold (an image whose
index line is gone cannot be listed, found or read: the slot stays on the card unused until the
ring reaches it again), and one day's lines must fit one slot (a full slot drops the day's
further lines, and so those images cannot be found either). So the prep tool sizes it from the
image slots (`images=auto`, the default; `prepare_sdcard.py size_index()`):

- Days the image slots hold: for each image kind, slots / images per day at the expected round
  interval (`--round-minutes`, default 5) with `--rois-per-round` (default 12) `roi` images and
  one image of every other kind per round; the most of any kind.
- Slots: those days x 1.25, plus 2 (today, partly filled, and tomorrow, cleared ahead), at
  least 7 and at most 400 (the firmware's cap); `slot_100.txt` and up from 100 slots.
- Slot size: a day of index lines at the shortest supported round interval
  (`--min-round-minutes`, default 1) with the same images per round, 80 bytes a line (a line
  is about 70 bytes with ClassFlowImage's names) plus the header sector, rounded up to 64 KiB:
  13 x 1,440 x 80 bytes = 1.44 MiB.

Defaults per card (`--plan-only`): 1 GB: 13 slots (8 days); 2 GB: 29 slots (21 days); 4 GB:
62 slots (47 days, partition 2 272 MiB); 8 GB: 126 slots (99 days, partition 2 364 MiB). Partition
2 takes 256 MiB or what the text slots then need, whichever is more; with `--log-mib` given, the
index gets the slots that fit (at least 7) and the tool warns that older images cannot be found.
Slower rounds or fewer ROIs than planned keep images for longer than the index does: the tool's
estimate is a planning figure, so choose `--round-minutes` and `--rois-per-round` for the camera.
The firmware takes such a manifest as is (text kind caps: 1..400 slots, 4 KiB..256 MiB, see
"Manifests"); a ring recovery at boot searches at most every index day, one per tick round.

Each slot's first line is a header: `# aiote slot day=YYYY-MM-DD kind=<kind>`, padded with spaces
to exactly one sector (511 bytes + `\n`). So sector 0 is written once per day and never rewritten
by a later flush: a torn rewrite cannot damage the header of a slot that holds data.

Text append algorithm (PreallocTextLog, `prealloc_text.{h,cpp}`):
1. Resolve the slot's extent (first LBA, sector count, contiguity checked by the resolver) when a
   day is opened, always afresh (a cached extent could be from another card). Never write through
   FatFS.
2. Find the end: binary search for the first all-zero sector, then check that the 64 sectors after
   it are zero too. If one is not, the zero sector was a hole (card fault or torn write) inside
   the text: search again after it. Within the last 64 sectors find the last `\n`; the write
   position is right after it. The bytes after it are an unfinished line from a crash and are
   overwritten, but only if they are one unbroken non-zero run. If there is a 0x00 among them (a
   hole took the end of a real line), or no `\n` within 64 sectors, nothing is overwritten: the
   next line starts after the last non-zero byte, preceded by `#TRUNC\n` to end the broken line.
   If sector 0 is zero but text follows (lost header), the header is written into that zero
   sector and appends continue after the text.
3. Keep the current 4 KiB block (8 sectors, aligned to the slot) in RAM. Appends go into it.
   When a block fills, write it once and start the next. A flush (every 60 s by default, and on
   reboot/OTA) writes the partly filled block's changed sectors; the next flush rewrites only the
   one partial sector the previous flush left, with its existing bytes unchanged. This is the only
   repeated write. A line whose head reached the card in an earlier block before a write failure
   is ended with `#TRUNC\n` (unparseable, so it is never taken for a complete line).
   Deferred mode (the device: a stager is set): `append()` never writes. A block that fills is
   moved aside into a second RAM block and written by the tick task (`append_now()`, `tick()`,
   `flush()`; a later write of the current block always writes it first, so blocks reach the
   card in order); the next lines go on into the next block in RAM. Only when both RAM blocks
   are full (the tick task has not caught up, or a write failed) are lines staged in the RAM line
   queue. A failed write keeps the waiting block for the next try after the back-off.
4. Day change: switch to the new slot. If it holds an older day (a reused slot), it must be
   cleared. `tick()` does this ahead of time: in the last 6 hours before local midnight it clears
   tomorrow's slot at most 128 sectors per call (both configurable), writing zero sectors from the
   old end backwards, 8 sectors per write, and sector 0 (the header) alone and last. So a crash
   mid-clear still leaves "header, text, zeros" (a torn 8-sector write leaves at most a short hole,
   which step 2 handles), and a re-run finds the remaining end. If `tick()` was not called enough
   (e.g. a power cut across midnight), what is left is cleared when the day is opened: on the
   device by the tick task, at most 512 sectors per round while the day's lines wait in the RAM
   line queue (see "storage_service"); without a stager (host tools) synchronously. The pre-clear
   costs the oldest retained day its last hours of data (32 slots keep 31 full days). A slot whose
   header is for a later day (the clock went back) is never pre-cleared.
   Midnight grace: a line whose clock is at most 120 s before the open day's midnight (a clock a
   second behind, or a line that waited across midnight) goes into the open day instead of
   reopening yesterday's slot.
5. If a slot is full, drop further lines for that day, count them, and report the count in the
   log once per hour (syslog still gets everything).
6. Card failure: after a resolve or I/O error the log stops touching the card for 30 s
   (configurable); lines in that time are dropped and counted (`dropped()`, `io_errors()`), lines
   that fit the RAM block are kept. Every error also drops the extent cache; before the next write
   the open slot is re-resolved and its header re-checked (`invalidate()` does the same after a
   remount). If the slot is no longer the same file, its RAM lines are counted as dropped and the
   day is opened again.
7. Clock sanity: lines with a clock before 2020-01-01 are dropped. A day more than one day after
   the newest day in use (the open day, or at boot the newest slot header on the card), or older
   than the retained window, is only opened after it has been seen on appends at least 10 minutes
   apart (configurable, clock time); until then lines go to the day already in use. A single bad
   timestamp therefore cannot wipe a retained day. After a long power-off the first 10 minutes of
   lines go into the last day used before it.
8. Reading: `read_day_chunk()` streams a day through a fixed caller buffer (RAM lines included for
   the open day), skipping 0x00 bytes (holes), and always stops after a complete line (for the
   open day too: while an unfinished line kept at resume is not yet ended with `#TRUNC`, readers
   stop before it). `read_day()` is a convenience capped at 16 KiB. End searches and
   `find_last()` (backwards) read 16 sectors per card command.
9. Limits: at most 400 text slots per kind and 64 KiB blocks; more disables the log instead of
   allocating huge tables (a bad manifest must not crash-loop the device).

Thread-safety: one external mutex for each log, and the image store shares its index log's mutex.
Each public call is also a try-lock on an atomic flag, so an overlapping call is refused (and an
append counted as dropped) instead of interleaving.

RAM: each text log's two blocks, one scratch sector and a 16-sector read chunk (16.5 KiB) are in
PSRAM (`storage_alloc.h`; internal RAM only as a fallback), and so are its slot tables (cached
extent and a valid flag, 13 bytes a slot: about 5.2 KiB for a 400-slot index), in one block. The card driver copies such buffers
through its 4 KiB internal bounce buffer. The zero block used for clearing is `const` (flash).

### Partition 3: images (all preallocated)

- Slot files `/sdcard/img/<kind>/DDD/NNNNNN.jpg`, 1000 files per directory. Kinds and sizes are
  chosen by the prep script from the card size; defaults: `roi` slots of 16 KiB, `raw` slots of
  256 KiB. A slot size must exceed the largest JPEG; if an image does not fit, skip it and log.
- Write: find the slot's sectors (below), then raw-write the JPEG from the start of the slot in
  whole sectors.
- Slot sectors: the prep tool allocates each kind's slot files back to back in slot order
  (directories first), so slot k starts at `first(0) + k * stride`. Once the ring is recovered the
  tick task resolves slots 0, 1, the middle and the last through FatFS (without the storage
  mutex) and, if they fit that rule (same device, stride >= the slot's sectors, all within 32-bit
  LBAs), computes extents from then on. Only slots already verified are computed: a lazy full
  check resolves 16 slot files per tick (5 s), starting at the ring position and wrapping, and
  widens the verified window. Slots outside it are resolved through FatFS without the storage
  mutex (an `f_open` in a 1000-entry directory and a FAT walk). A mismatch found by the full check
  (a slot file missing, empty, fragmented or not at its computed place) turns computed extents off
  until reboot (every save resolves its slot). A check that fails for a reason that may pass (the
  card mutex timed out, an I/O error, no memory; `ExtentResolver::resolve_status()` tells them
  apart) keeps the verified window and checks the same slots again after a back-off: 1 min,
  doubling up to about 1 h (warned at the first failure, then about hourly), reset by a good check. A sample probe that
  fails is retried after 1 min, doubling up to about 1 h; a failed image write drops the layout and
  it is probed again (the card may have been swapped). The prep tool must keep this order; read_card.py
  and the tools' tests check it.
  The last sector written ends with a 20-byte trailer: `AIMG`, length (u32 LE), unix time (i64
  LE), CRC-32 of the JPEG (u32 LE); the bytes between the JPEG and the trailer are 0x00, and one
  extra sector is used when the JPEG's last sector has no room. Everything is written once, front
  to back, trailer last. The rest of the slot is left as whatever was there ("extra garbage").
  The largest image is the slot size minus 20 bytes; data that does not start with FF D8 and end
  with FF D9 is refused.
- Ring: next slot = (last slot + 1) mod count. The last slot used is recovered at boot from the
  newest index line of that kind, searching every day the index retains, newest day first (a day
  without captures does not restart the ring at 0). The tick task does one index day per round
  (`begin_step()`, mutex taken per day); a save before that finished does the remaining days
  itself, still one day per mutex hold. If an index day cannot be read, the store does not start
  (it retries) and after three failed rounds starts with what it found. The ring advances when a
  slot is reserved, even if resolving or writing it then fails. Each saved
  image appends an index line: `<unix_time>,<kind>,<slot>,<length>,<name>\n` where name is the
  upstream file name (e.g. `20261221-083000_dig1.jpg`). A line ending in `#TRUNC` is ignored.
- No image is written and no index line appended while the clock is before 2020-01-01; `save()`
  recovers the ring itself on the first call after the time is set, and `begin()` may be called
  again at any time.
- Readers must use the index length and ignore the tail. The firmware's `read()` checks the
  trailer (magic, length, the index line's time, CRC) and FF D8 / FF D9, so a stale index line
  (slot reused after the ring wrapped) or a torn write never serves the wrong image.
  `storage_image_read_known()` reads with the time and length a listing already gave (no index
  search); `storage_image_find()` without a day searches today and yesterday only.
- Too big: `storage_image_save()` counts a JPEG larger than `storage_image_max_bytes()`; an
  encoder that skips the save itself calls `storage_image_note_too_big(kind)`. Both show as
  `too_big` in `/api/v1/storage` and in the hourly log report.
- Limits: at most 1,000,000 slots and 8 MiB per slot (at least 1 KiB); more disables the store.

### Things that still write through FatFS (rare, accepted)

Exceptions to "Preallocate all the files", all from a person's action, never from an unattended
round: OTA staging (`/sdcard/firmware`, `/sdcard/update.txt`, see "Boot, settings and OTA"), the
card's `wlan.ini` (deleted after its import) and the setup work files in `/sdcard/img/tmp/`,
created or replaced with `fopen(..., "w")`, so FatFS allocates their clusters. The work files
live in the free space the prep tool keeps after the last image slot (`--img-free-mib`, 32 MiB),
which starts on a 4 MiB boundary of its own, so they never share an allocation unit with slot
data. The setup-only `/sdcard/img/tmp/rot.jpg` (below) is such a file on purpose, not an
oversight: preallocating it would need a fixed-size file whose front is overwritten from a JPEG
buffer (up to 512 KiB of PSRAM in a setup step) and a file server that serves only the JPEG's
length (the file handler sends the whole file); not worth it for one write per manual alignment
step.

- img_tmp work files used during manual alignment and reference image setup in the web UI: these
  move to RAM where upstream allows, otherwise to `/sdcard/img/tmp/` as normal files. Only happen
  when a human is configuring the camera.
  - Implemented (int-B): `STORAGE_IMG_TMP_DIR` (`img_tmp.h`). The URL stays `/img_tmp/<name>`:
    raw.jpg, alg.jpg, alg_roi.jpg and the ROI pictures are served from RAM, anything else from
    `/sdcard/img/tmp/`. The setup pages use `/img/tmp/...` as file paths (editflow copy/cutref,
    upload, delete, /fileserver); editflow also maps an old page's `/img_tmp/...` there.
  - Written only by: the reference/alignment setup pages (copy, cutref, upload), `SaveAllFiles`
    (rot.jpg only, see below) and `/save?filename=img/tmp/<name>.jpg|.bmp` (default
    `img/tmp/noname.jpg`; any name outside `/sdcard/img/tmp/` is refused with 403, see
    `server_path_in_img_tmp()`). Upstream also wrote
    every ROI picture to img_tmp each time the Recognition page loaded one; that write is gone
    (they are served from RAM).
  - `SaveAllFiles` (sections [TakeImage], [Alignment], [Digits]/[Analog]) never writes in an
    automatic round (the flow task's rounds, including those started by `/flow_start` or MQTT).
    Upstream wrote raw.jpg, rot.jpg, alg.jpg, alg_roi.jpg and every ROI crop to img_tmp each
    round. Here raw.jpg (camera), alg.jpg (aligned image), alg_roi.jpg (`AlgROI` JPEG) and the
    ROI crops are kept in RAM anyway and served from there under the same `/img_tmp/` names, so
    their file writes are removed (a file of those names was never served). rot.jpg (the image
    after rotation, before alignment) is overwritten by the alignment, and keeping a copy would
    cost a 921,600-byte RGB image or a JPEG buffer every round, which PSRAM cannot spare; it is
    written to `/sdcard/img/tmp/rot.jpg` only in a single step from the setup pages
    (`doSingleStep("[Alignment]")`, which runs the step with an empty time), with SaveAllFiles on.
    The key is still parsed so old config.ini files load.
- Saved round images (int-B): `ClassFlowImage::LogImage` encodes the JPEG into a PSRAM buffer
  kept per kind (`CImageBasis::writeToBufferAsJPG`; the buffer is the kind's largest image, at
  most 512 KiB (`JPEG_BUF_LIMIT`), allocated on the first save and never freed, so rounds do not
  fragment PSRAM; an image larger than a slot is skipped and counted with
  `storage_image_note_too_big`). The manifest allows image slots up to 8 MiB, but a JPEG over
  512 KiB is skipped and counted as `too_big` even when its slot could hold it, so slots larger
  than 512 KiB give no larger images. A failed buffer allocation is logged once, and again after a
  later allocation has succeeded and failed once more. LogImage then
  calls `storage_image_save("roi"|"raw", "<location label>/<upstream file name>", ...)`. No
  folders are made and nothing is deleted; `*ImagesRetention` is parsed and ignored (logged once).
  Readers: `GET /api/v1/images?kind=&day=&order=asc|desc&offset=&limit=` and
  `GET /api/v1/image?kind=&slot=[&time=&length=|&day=]` (with `time` and `length` from the list
  the slot is read directly, checked against its trailer, without searching the index; see
  `code/main/server_images.h`), and the page `images.html`.

## storage_service: who touches the card when

`storage_service.cpp` serialises every writer call with one recursive mutex, and keeps slow card
work out of the tasks that log:

- `storage_text_append()` waits at most ~30 ms for the mutex and never touches the card: no
  header scan, resolve, open, clear or write. With the day open it copies the line into the RAM
  block; a block that fills waits in the log's second RAM block for the tick task (see "Text
  append algorithm", step 3), and the append asks the tick task to run early. Anything else goes
  to the RAM line queue (8 KiB, PSRAM, lines cut at 1024 bytes): lines before
  `storage_service_init()`, before the clock is set, while the mutex is busy, while earlier lines
  are queued (order), lines whose day is not open, and lines that find both RAM blocks full. Each
  queued line keeps the time it was logged; when it is fed back that time chooses its day, if it
  is at most the midnight grace (120 s) before the time it is fed back (a line queued at 23:59:59
  and fed back after midnight goes to its own day; after a clock step the feed time is used). A
  full queue drops and counts (`queue_dropped`); syslog and the RAM ring have every line anyway.
  So the lwIP task (time-sync callback, 3 KB stack), httpd and MQTT never wait behind card I/O.
- The tick task (5 KiB stack; wakes every 200 ms and runs a round every 5 s, at once when an
  append asks, and every 200 ms while lines wait; not created without a usable card) feeds queued
  lines back in order. When a line needs its day opened it does that a step at a time: the
  first-time header scan of every slot (clock-jump reference), re-checking the open slot after an
  error, writing the previous day's block, finding the end of the text and, for an expired slot,
  clearing at most 512 sectors per round. It also writes blocks that appends filled, flushes
  blocks after 60 s, pre-clears tomorrow's slot, recovers each image ring one index day per round
  and checks the image slot layout. The mutex is taken per step and never across days, logs or
  stores: one hold feeds the queue with at most one open step (512 sectors of clearing, plus the
  few blocks the fed lines fill), then each log gets its own hold (its waiting block, the 60 s
  flush, at most 128 sectors of pre-clear). Appends, saves and readers get the mutex in between.
- Without the tick task (it could not be created) the logging task does the card work itself:
  each append first feeds the queue (lines from before init, before the clock was set, or while
  the mutex was busy), then appends synchronously, runs each log's 60 s flush and pre-clear, and
  updates the RTC copy. Init feeds the queue too when the clock is already set.
- Image saves and the HTTP readers wait up to 2 s for the mutex (then fail and count
  `lock_timeouts`); stats wait 200 ms. A save reserves its slot under the mutex, resolves the slot
  file without it when the extent cannot be computed, and writes under it.
- Pre-clock lines: ClassLogFile's text keeps the uptime marker and the 1970 time; the lines are
  written, in order, to today's message log with the first lines after the time sync (followed
  by the "Start" block of `time_sntp.cpp`). With no card they are freed
  (`storage_service_discard_pending()`, called by ClassLogFile when the card is unusable).
- The card mutex in `sd_partitions.cpp` (FatFS and raw I/O) is taken with a 1.5 s limit for every
  read (raw reads, FatFS reads on any partition, the card status): a dying card cannot stall httpd
  (the file server's `/sdcard/log` and `/sdcard/img`, image reads, web pages) for the ~15 s it
  takes to latch "card failed"; such a timeout fails that access with ESP_ERR_TIMEOUT and does not
  count as a card error. Writes (raw and FatFS) wait up to 30 s, so a busy card does not fail a
  write partway. Reads wait up to 30 s too only in a task inside an `SdLongWaitScope`
  (`sd_partitions.h`, a per-task depth in a `thread_local`), because they may be part of a write
  (FatFS reads FAT and directory sectors in the middle of a write; the text writers read back
  their end and block): the tick task's rounds (`tick_once()`), `storage_image_save()` (flow task),
  `storage_service_flush_all()` (before a reboot), the file server's upload and delete handlers
  (OTA staging into `/sdcard/firmware`, setup files), `delete_all_in_directory()`, `unzip()` /
  `unzip_new()`, the WiFi task's import of the card's `wlan.ini` with its scrub
  (`connect_wlan.cpp`), `server_ota.cpp`'s card work (in `/ota`: the staged image check, writing
  `update.txt`, deleting staged files, and `ota_install_model`'s read of the staged model, each
  scope ending before the reply is sent; at boot `CheckUpdate()` and the install task
  `task_do_Update_ZIP` / `ota_update_task()`; in the confirm task the `update.txt` check
  `ota_staged_update_needs_reboot()`), and the boot-time recovery of the card's leftover
  `wlan.ini.tmp` / `.bak` (`RecoverWlanFile()` in `read_wlanini.cpp`, through `LoadWlanConfig()`
  in `main.cpp` and `WlanFileConfigUsable()` in `CheckStartAPMode()`, `softAP.cpp`), the setup
  access point's upload handler (`upload_post_handlerAP()`, after its path checks) and its
  `/config` handler's card `wlan.ini` write (only without the settings partition), and, without
  the tick task, the logging task's own card work in `storage_text_append()` (it may be httpd, but
  that work writes and so waits up to 30 s anyway; the scope ends with the append). The setup
  access point's page (`SendHTTPResponse()`, httpd) calls `WlanFileConfigUsable()` unscoped, so
  its reads keep 1.5 s. FatFS's own volume lock (`CONFIG_FATFS_TIMEOUT_MS`, 10 s) still makes a
  FatFS call on partition 2 or 3 wait while another task's FatFS call on that volume runs.

### Crash recovery (RTC memory)

The message log's RAM text that is not on the card yet (normally under 60 s of lines; up to two
4 KiB blocks while a full block waits for the tick task, of which the newest 4 KiB are kept) is
mirrored in RTC slow memory (`RTC_NOINIT`, 4,124 bytes of the ESP32's 8 KiB; the rest of the
firmware uses 20 bytes there): day, slot position, length, whether the copy starts at a line
start, and a CRC-32 over them and the bytes. The copy is updated with each line (the new bytes
and an incremental CRC; a full copy only when the unflushed start moves, i.e. after a block write
or a flush), right after every write of the message log (in the tick task before any other log
is ticked), and cleared once everything is on the card, including by
`storage_service_flush_all()` before planned reboots and OTA restarts. After a panic, watchdog or
brownout reset the next boot takes a valid copy and, once the clock is set, writes a note line
and the recovered lines into today's message log before anything else. The RTC copy stays valid
until that replay is done (the RTC mirror is not updated while recovered lines wait), so further
resets before the clock is set, crashes or planned reboots, replay it at the next boot; then the
copy is dropped and the mirror takes this run's RAM text (with the replayed lines) at once.
Trade-off: while recovered lines wait (from boot until their replay after the time sync, longer
if a busy or failing card keeps the replay waiting) the mirror covers none of this run's unflushed
lines, so a reset then keeps the older run's lines but loses this run's. A
reset in the middle of the replay may write some recovered lines twice but loses none. Before the replay it compares
the copy with the card at the same day and position: lines already there (a reset between a
block write and the RTC update) are skipped. A copy that does not start at a line start (a block
write cut a line, so its head is on the card or was in a block written since) drops the bytes up
to the first `\n` instead of writing a headless line; the note says how many. The slot header in
a copy taken before the first write is not replayed. Lines that cannot be written are counted
(`rtc_dropped`). Without a message log the copy is dropped at init. A power cycle loses it (RTC memory does not survive that; the CRC rejects
what is left). Lines still in the RAM queue at a reset (e.g. before the clock was ever set) are
not covered. Chosen over flushing on error lines: no extra card writes, and it also covers the
watchdog / panic resets that log nothing.

### Paths the file handlers must not change

`storage_path_protected(vfs_path)` (storage_service) is the one source of the slot / read-only
rules: true for `/sdcard/ro/**`, `/sdcard/log/**` (text slots and the log manifest),
`/sdcard/img/**` (image slots and `img/manifest.txt`) except `/sdcard/img/tmp` and the work files
below it, `ALIGNPAD.SYS` in any folder, the card root folder itself (`/sdcard`: no "DELETE ALL!"
there, its files are judged one by one), and any path that is not absolute or has a `..`
component. Case-insensitive (FAT). `/sdcard/config/**` (settings in flash) and other card paths
are not protected.

The web handlers call `server_path_protected()` (server_help), which adds the HTTP checks and then
asks `storage_path_protected()` with the normalised path: `wlan.ini` and its copies in any folder
(`isWlanSecretFile`), and any name FAT may resolve to another file than it reads (`.`/`..` names,
a `~` 8.3 short name such as `MANIFE~1.TXT`, `\`, control bytes, bytes >= 0x80, trailing dots or
spaces are dropped as FAT does). Its users: the file server's upload, delete and "DELETE ALL!"
(protected entries are listed without delete buttons), the setup access point's upload
(`softAP.cpp`), and `/save` (only `server_path_in_img_tmp()` paths: not protected and below
`/sdcard/img/tmp/`). Reading (download, listing) stays allowed, except `wlan.ini`, which is never
served.

## Remote syslog

- UDP syslog, RFC 3164 style like Tasmota: `<PRI>Mmm dd hh:mm:ss HOSTNAME TAG: MESSAGE`, facility
  local0 by default. Optional RFC 5424 format.
- Settings in config.ini section `[Syslog]`: `Enabled`, `Host`, `Port` (514), `Level`
  (1=error .. 4=debug, same scale as LogLevel), `Format` (3164|5424), `Facility` (16..23).
- Sends every LogFile line at or above Level, with or without a card, after WiFi is up. Before
  WiFi/time is up, keep the last 32 lines in a RAM ring and send them once connected.
- Non-blocking: a small queue and a task; drop and count on overflow; never block the flow.
- A packet the network stack cannot take right now (sendto ENOMEM: ARP lookup pending, WiFi TX
  buffers full) is retried with a short backoff, not dropped; see docs-fork/wifi-in-flash.md
  "Remote syslog: boot replay and send errors".
- Also expose the last ~16 KiB of log lines from RAM at `GET /api/v1/log/recent` (text/plain),
  so logs can be read with no card.

## HTTP with no card or a failed partition

- `/capture`, `/capture_with_flashlight`, `/stream`, `/json`, `/value`, `/sysinfo`, `/metrics`,
  `/rssi`, `/uptime`, `/reboot`, OTA and the new `/api/v1/...` endpoints must not depend on the
  card. (Registering them during a no-card boot is the WiFi work's job; this work makes sure the
  handlers themselves do not touch the card.)
- The catch-all file handler (`/*`) returns a small built-in HTML page saying which partition is
  missing, with links to /sysinfo and /capture, when `/sdcard/ro` is unavailable.
- New read endpoints: `GET /api/v1/storage` (JSON: each partition's state, size, slot counts,
  current slots, dropped line counts),
  `GET /api/v1/log?kind=message|data|images[&day=YYYY-MM-DD][&offset=N][&tail=N]` (text/plain,
  streamed through a 4 KiB buffer; default day today, default offset 512 = after the slot header;
  `tail` = about the last N bytes from a line start; headers `X-Log-Day`, `X-Log-Next-Offset`;
  404 day not on the card, 503 card/partition/kind unavailable),
  `GET /api/v1/log/days?kind=...` (JSON `{"kind","slots","today","days":[newest first]}` from the
  slot headers), `GET /api/v1/image?slot=N&kind=roi|raw[&time=T&length=L|&day=]` (image/jpeg,
  exactly the indexed length, checked against the slot's trailer). Upstream's `/log`, `/logfileact`, `/data`, `/datafileact` stay as today's tail / whole
  day of the same streams, and `/editflow?task=data` lists the data days as
  `data_YYYY-MM-DD.csv` names for the graph page.
- The message log and the data CSV (ClassLogFile) go only to `storage_text_append()`; no FatFS
  file, directory or deletion on the card. `LogfilesRetention` and `DataFilesRetention` are still
  parsed but not used (the slot count is the retention); a differing value is logged once.
- Upstream web pages that list or read `/log/...` files (log.html, data.html, graph.html,
  file server) switch to these endpoints.

## Code layout and ownership (work packages)

New component `code/components/jomjol_storage/`:
- `storage_paths.h` (mount points, slot counts, sizes: shared constants)
- `sd_partitions.{h,cpp}` (WP-B: card init, MBR, diskio shim, mounts, raw I/O, state)
- `settings_fs.{h,cpp}` (WP-A: LittleFS mount, seeding, model fallback)
- `prealloc_text.{h,cpp}`, `prealloc_image.{h,cpp}`, `block_device.h` (WP-C: writers, written
  against an abstract block device so they build and test on the host)
- `test/host/` (WP-C: host unit tests, g++ -std=c++17, fake block device)
- `storage_service.{h,cpp}` (integration glue): at boot reads both manifests, makes one
  PreallocTextLog per text kind and one PreallocImageStore per image kind (index = text kind
  `images`), serialises every call with one recursive mutex, runs a low-priority tick task
  (see "storage_service: who touches the card when") and flushes before planned reboots and OTA
  restarts. Its thread-safe C-style
  API (`storage_text_append`, `storage_text_read_chunk`, `storage_image_save`,
  `storage_image_find`, `storage_image_read`, `storage_day_*`, `storage_service_stats_json`) is
  what ClassLogFile, the data CSV writer, image saving and the /api/v1 handlers use; every call
  is a cheap no-op returning false with no card or a failed card. The stats fill the `writers`
  object of `GET /api/v1/storage`. main.cpp starts it only on a usable card (all partitions
  mounted and the card check passed), the same rule as LogFile's file writes (WiFi work: nothing
  is written to a missing or failing card); otherwise it is not started and every call is a no-op.

New component `code/components/jomjol_syslog/` (WP-E).
Host tools in `tools/sdcard/` (WP-D): `prepare_sdcard.py`, `read_card.py`, tests.

Integration into upstream code (WP-F, after A-C): ClassLogFile, ClassFlowImage /
ClassFlowCNNGeneral / ClassFlowTakeImage image saving, ClassFlowPostProcessing prevalue,
sdcard_check.cpp, main.cpp init order, server_file / server_main handlers and the web pages.

Licence: upstream uses its own "Dual Use License" (Licence.md): private non-commercial use, and
modified versions must be clearly marked as modified. Do not add licence headers to new files;
the owner will decide licensing for the fork and its tools.

## Manifests (written by the prep script, read by the firmware at boot)

`/sdcard/log/manifest.txt` and `/sdcard/img/manifest.txt`, one line per kind:
`kind=<name> dir=<path relative to mount> slots=<N> bytes=<slot size> [ext=txt|jpg]`
Example (partition 2): `kind=message dir=log/message slots=32 bytes=4194304 ext=txt`.
Example (partition 3): `kind=roi dir=roi slots=65536 bytes=16384 ext=jpg`.
Text slot file name: `slot_NN.txt` (NN at least two digits, zero based: `slot_07.txt`,
`slot_123.txt`; firmware `"/slot_%02u.txt"`).
Image slot file name: `<dir>/DDD/NNNNNN.jpg` where DDD = slot / 1000 (three digits) and NNNNNN =
slot (six digits).

Caps (firmware `manifest.cpp`; the prep tool must refuse to write anything outside them, or the
firmware disables that manifest or kind):

| Item                         | Cap                                                          |
|------------------------------|--------------------------------------------------------------|
| manifest file                | at most 4096 bytes, at most 8 kinds, kind names unique        |
| kind                         | 1..32 chars `[A-Za-z0-9_-]`                                   |
| dir                          | 1..64 chars `[A-Za-z0-9_.-]` and `/`, relative, no `.`/`..`/empty parts |
| bytes (every kind)           | a multiple of 512                                             |
| text kind (log manifest)     | slots 1..400, bytes 4096..268,435,456 (256 MiB)               |
| image kind (img manifest)    | slots 1..1,000,000, bytes 1024..8,388,608 (8 MiB)             |

- The firmware reads the log manifest as text kinds and the image manifest as image kinds: a line
  without `ext=` takes the manifest's kind and its caps; a line with the other `ext` is ignored
  (logged). Any line outside the caps rejects that whole manifest (state shown in
  `/api/v1/storage` as `log_manifest` / `img_manifest`).
- Image kinds need the text kind `images` in the log manifest (their index). Without it the
  firmware logs an error and disables only the image stores; the text logs keep working.
- Image slot files of a kind must be allocated back to back in slot order (see "Slot sectors";
  `read_card.py verify` reports a kind that breaks it); text slot files must each be contiguous.
The headers in code/components/jomjol_storage/*.h are the contract between work packages.

## Boot, settings and OTA without a card (summary; WiFi work in docs-fork/wifi-in-flash.md)

- app_main reads and clears the planned-reboot marker (RTC RAM) first, before any init step, so a
  crash during card, camera or WiFi init can never reboot with the marker still set.
- Order: NVS, settings partition, card (`Init_Storage`: stock card handling, seeding), syslog
  from config.ini, one-time wlan.ini import from the read-only partition, card check, storage
  service (usable card only), camera, setup access point (only without any WiFi settings, or when
  the last boot asked for it for unconfirmed ones), WiFi,
  web server, flow (only with config.ini and no critical status flag).
- Firmware OTA without a card: `POST /ota_direct` writes the `.bin` straight into the inactive
  OTA slot; it does not touch the card. `/ota` stages in `/sdcard/firmware` and writes
  `/sdcard/update.txt` (card partition 2), so it needs a usable card and otherwise answers 503
  pointing to `/ota_direct`. `.zip` updates are refused (web pages are on read-only partition 1).
- Models uploaded through `/ota` are staged on the card (usable card needed) and installed into
  the 448K settings partition (`/sdcard/config/<name>`), refused if less than 32 KiB would stay
  free; larger models go on partition 1 (`/sdcard/ro/models`) with tools/sdcard.
- Never OTA between stock and this firmware (see "Flash layout").
