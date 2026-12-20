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
- Holds: config.ini, ref*.jpg, reference.jpg, align.txt, certs/, wlan.ini (WiFi work).
- align.txt (fast alignment values) is written only with alignment algorithm 2 (the only reader)
  and only when its values differ from the stored ones; the values in RAM are not reloaded from
  the file after each round.
- Seeding: if `/sdcard/config/config.ini` does not exist after mount and the card's read-only
  partition has `/sdcard/ro/config_seed/`, copy every file from there into `/sdcard/config/`,
  except models (`*.tfl`, `*.tflite`), which stay in `/sdcard/ro/models`.
  While copying config.ini, rewrite any `Model = /config/<name>` (any section, any whitespace) to
  `Model = /ro/models/<name>`. Before copying, the seed's size (rounded up to 4 KiB blocks, plus
  a block per file and two per directory, plus 16 KiB reserve) is checked against the free space
  from `esp_littlefs_info`; if it does not fit, nothing is copied. A failed or interrupted seed
  leaves `/sdcard/config/seed_failed.txt` holding the seed's signature (file count and bytes) and
  the attempt count; the same seed is tried at most twice, so a broken seed cannot rewrite the
  flash on every boot. A changed seed, or deleting the marker, allows a new attempt.
- No config.ini and no seed: logged at error level, naming the likely cause (see "Upgrading from
  a stock card"); the device runs unconfigured with WiFi, API and /capture.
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

### Upgrading from a stock card

A card used with stock firmware has one FAT partition with the settings in `config/`. With this
firmware `/sdcard/config` is the LittleFS mount, which hides a FAT `config/` folder, so an old
card's settings are never read. `tools/sdcard/prepare_sdcard.py` builds the new three-partition
card and copies a camera's old `config/` into `config_seed/` (its models into `models/`); the
first boot then seeds the settings partition from it. Steps: `docs/FLASHING.md`.

## Card layout (MBR, made by tools/sdcard/prepare_sdcard.py)

| # | Mount (VFS)   | Size (default)        | FS    | Label    | Firmware access        |
|---|---------------|-----------------------|-------|----------|------------------------|
| 1 | /sdcard/ro    | 64 MiB @ 4 MiB offset | FAT16 | AIOTE_RO | read only, enforced    |
| 2 | /sdcard       | 256 MiB               | FAT32 | AIOTE_LOG| raw in-place writes    |
| 3 | /sdcard/img   | rest of card          | FAT32 | AIOTE_IMG| raw in-place writes    |

All partitions start on 4 MiB boundaries (SD erase/allocation units).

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
| /sdcard/log/images/slot_NN.txt         | 32    | 1 MiB     | image index (slot,time,len,..) |

Each slot's first line is a header: `# aiote slot day=YYYY-MM-DD kind=<kind>\n`.

Text append algorithm (PreallocTextFile):
1. Open the slot via FatFS once to learn its first cluster and size; verify the cluster chain is
   contiguous (the prep script guarantees this; if not, refuse and log). Translate to a partition
   LBA range. Close the FatFS handle. Never write through FatFS (that would rewrite the directory
   entry and FAT on close).
2. Find the end: binary search for the first 512-byte sector that is all 0x00, then within the
   previous sector find the last '\n'. The write position is right after it. (Bytes after the last
   '\n' in a partly written sector are an unfinished line from a crash; they are overwritten.)
3. Keep the current 4 KiB block (8 sectors, aligned to the slot) in RAM. Appends go into it.
   When a block fills, write it once and start the next. A flush (every 60 s by default, and on
   reboot/OTA) writes the partly filled block's changed sectors; the next flush rewrites only the
   one partial sector the previous flush left. This is the only repeated write.
4. Day change: switch to the new slot. If the new slot's header is for another day (a reused
   slot), clear it first by writing zero blocks from the old end (found with step 2) backwards
   to the start, so a crash mid-clear still leaves "text then zeros", then write the new header
   with the first block. Clearing happens once per slot per cycle.
5. If a slot is full, drop further lines for that day, count them, and report the count in the
   log once per hour (syslog still gets everything).

### Partition 3: images (all preallocated)

- Slot files `/sdcard/img/<kind>/DDD/NNNNNN.jpg`, 1000 files per directory. Kinds and sizes are
  chosen by the prep script from the card size; defaults: `roi` slots of 16 KiB, `raw` slots of
  256 KiB. A slot size must exceed the largest JPEG; if an image does not fit, skip it and log.
- Write: compute the slot path from the slot number, open via FatFS to get its first cluster,
  verify contiguity, close, then raw-write the JPEG from the start of the slot, padding only the
  final sector. The rest of the slot is left as whatever was there ("extra garbage").
- Ring: next slot = (last slot + 1) mod count. The last slot used is recovered at boot from the
  newest line of the image index (partition 2). Each saved image appends an index line:
  `<unix_time>,<kind>,<slot>,<length>,<name>\n` where name is the upstream file name (e.g.
  `20261221-083000_dig1.jpg`).
- Readers must use the index length (or the JPEG end marker FF D9) and ignore the tail.

### Things that still write through FatFS (rare, accepted)

- img_tmp work files used during manual alignment and reference image setup in the web UI: these
  move to RAM where upstream allows, otherwise to `/sdcard/img/tmp/` as normal files. Only happen
  when a human is configuring the camera.

## Remote syslog

- UDP syslog, RFC 3164 style like Tasmota: `<PRI>Mmm dd hh:mm:ss HOSTNAME TAG: MESSAGE`, facility
  local0 by default. Optional RFC 5424 format.
- Settings in config.ini section `[Syslog]`: `Enabled`, `Host`, `Port` (514), `Level`
  (1=error .. 4=debug, same scale as LogLevel), `Format` (3164|5424), `Facility` (16..23).
- Sends every LogFile line at or above Level, with or without a card, after WiFi is up. Before
  WiFi/time is up, keep the last 32 lines in a RAM ring and send them once connected.
- Non-blocking: a small queue and a task; drop and count on overflow; never block the flow.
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
  current slots, dropped line counts), `GET /api/v1/log?kind=message|data|images&day=YYYY-MM-DD`
  (text/plain, trimmed at the first NUL), `GET /api/v1/image?slot=N&kind=roi|raw` (image/jpeg,
  trimmed to the index length).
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
Text slot file name: `slot_NN.txt` (NN two digits, zero based). Image slot file name:
`<dir>/DDD/NNNNNN.jpg` where DDD = slot / 1000 (three digits) and NNNNNN = slot (six digits).
The headers in code/components/jomjol_storage/*.h are the contract between work packages.
