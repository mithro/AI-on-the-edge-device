# SD card tools (storage split)

Tools to prepare and read back SD cards for this fork's storage split (see
[STORAGE_DESIGN.md](../../STORAGE_DESIGN.md), "Card layout", "Partition 2", "Partition 3",
"Manifests").

| File                    | What it does                                                        |
|-------------------------|---------------------------------------------------------------------|
| `prepare_sdcard.py`     | builds a card image file (default) or writes a card (`--device`)    |
| `read_card.py`          | `info`, `verify`, `extract` (logs and images) from a card or image  |
| `fatfs.py`              | small FAT16/FAT32 + MBR writer and reader used by both              |
| `cardfmt.py`            | the firmware's on-card formats, used by both: manifest grammar and caps, text end search, image index lines and trailers, wlan.ini names |
| `test_*.py`, `hosttest/`| tests; `hosttest/` builds ESP-IDF's own FatFS and the firmware's storage code on the PC to cross-check |

Needs Linux and Python 3.8 or newer, nothing else (no mkfs, mtools or pip packages).

**Where to run it:** on big-storage or the laptop. Never on ten64.welland: it is slow and is
kept for network work (Home Assistant, home network, IoT) only.

## Card layout

MBR with three primary partitions, each starting on a 4 MiB boundary (the SD allocation unit):

| # | Firmware mount | Size (default)  | FS    | Label     | Contents                                   |
|---|----------------|-----------------|-------|-----------|--------------------------------------------|
| 1 | `/sdcard/ro`   | 64 MiB @ 4 MiB  | FAT16 | AIOTE_RO  | `html/`, `models/*.tflite` (and `*.tfl`), `config_seed/`, `demo/`, `prepared.txt` (read only to the firmware) |
| 2 | `/sdcard`      | 256 MiB or more | FAT32 | AIOTE_LOG | `log/manifest.txt`, `log/<kind>/slot_NN.txt` |
| 3 | `/sdcard/img`  | rest of card    | FAT32 | AIOTE_IMG | `manifest.txt`, `<kind>/DDD/NNNNNN.jpg`, `tmp/` |

Partitions 2 and 3 also hold `ALIGNPAD.SYS` (hidden, system, read only): it owns the clusters
skipped to align slot files (see "Alignment" below). Do not delete it.

**Windows:** Windows before Windows 10 version 1703 mounts only the first partition of a
removable card, so it shows partition 1 (web pages, models, config seed) and not the logs or
images. Use Linux (or `read_card.py extract`) or a newer Windows to see partitions 2 and 3.

Partition 2, text slots (all preallocated and zero filled; slot = day number mod slot count):

| Path                          | Slots | Slot size | Content                                   |
|-------------------------------|-------|-----------|-------------------------------------------|
| `log/message/slot_NN.txt`     | 32    | 4 MiB     | message log                               |
| `log/data/slot_NN.txt`        | 32    | 1 MiB     | data CSV                                  |
| `log/images/slot_NN.txt`      | auto  | auto      | image index `<unix_time>,<kind>,<slot>,<length>,<name>` |

The image index (`images=auto`, the default) is sized from the image slots, so that it still
holds the line of every image they hold and a day's lines fit one slot (STORAGE_DESIGN.md,
"Image index size"): days = the most days any image kind's slots hold at one round every
`--round-minutes` (5) with `--rois-per-round` (12) `roi` images and one of every other kind;
slots = days x 1.25 + 2 (at least 7, at most 400, `slot_100.txt` and up past 99); slot size = a
day of 80-byte lines at one round every `--min-round-minutes` (1), rounded up to 64 KiB (1.44
MiB). Partition 2 grows past 256 MiB when that needs it, unless `--log-mib` is given (then the
index gets what fits, with a warning):

| Card  | Index slots | Days of images (5 min, 12 ROIs) | Partition 2 |
|-------|-------------|---------------------------------|-------------|
| 1 GB  | 13          | 8                               | 256 MiB     |
| 2 GB  | 29          | 21                              | 256 MiB     |
| 4 GB  | 62          | 47                              | 272 MiB     |
| 8 GB  | 126         | 99                              | 364 MiB     |

Partition 3, image slots (all preallocated, 1000 files per directory; zero filled in an image
file, left with the card's old data when writing a card directly unless `--zero-images`):

| Kind  | Slot size | Share of partition 3 (default) |
|-------|-----------|--------------------------------|
| `roi` | 16 KiB    | 75 % of the bytes              |
| `raw` | 256 KiB   | 25 % of the bytes              |

32 MiB of partition 3 stays free for `tmp/` (work files while a person sets up alignment and
reference images in the web UI).

Slot counts the defaults give (from `--plan-only`; a real card is usually a little smaller
than its label, so check yours):

| Card            | Partition 3 | Cluster | `roi` slots | `raw` slots |
|-----------------|-------------|---------|-------------|-------------|
| 1 GB (10^9 B)   | 628 MiB     | 8 KiB   | 27,760      | 579         |
| 2 GB            | 1.54 GiB    | 16 KiB  | 73,340      | 1,530       |
| 4 GB            | 3.39 GiB    | 16 KiB  | 163,973     | 3,422       |
| 8 GB            | 7.03 GiB    | 16 KiB  | 342,366     | 7,146       |

As an example only (the real numbers depend on the camera's config): with one round every
5 minutes, 10 ROI images and 1 raw image per round, a 2 GB card holds about 25 days of ROI
images and 5 days of raw images; an 8 GB card about 120 and 25 days.

Manifests, one line per kind, exactly (2 GB card):

```
log/manifest.txt (partition 2):
kind=message dir=log/message slots=32 bytes=4194304 ext=txt
kind=data dir=log/data slots=32 bytes=1048576 ext=txt
kind=images dir=log/images slots=29 bytes=1507328 ext=txt    (2 GB; sized per card)

manifest.txt (partition 3), counts depend on the card:
kind=roi dir=roi slots=73340 bytes=16384 ext=jpg
kind=raw dir=raw slots=1530 bytes=262144 ext=jpg
```

### Why it is built this way

- **Contiguous files.** The volumes are built from nothing in memory and clusters are handed
  out strictly in order (directories first, then the small files, then every slot file), so
  each preallocated file is one run of clusters. After writing, `prepare_sdcard.py` reads the
  card back with `read_card.py verify`, which follows every slot file's FAT chain and fails if
  any is fragmented, has the wrong size, is missing or shares clusters with another file (or
  with `ALIGNPAD.SYS`). The
  tests also mount the images with ESP-IDF's own FatFS and use its fast-seek link map to check
  every slot is one fragment.
- **Alignment.** Each volume's data area starts on a 4 MiB boundary, and the first slot of each
  kind is moved up to a 4 MiB boundary. Text slot sizes are multiples of 4 KiB, so every 4 KiB
  write block the firmware uses is 4 KiB aligned on the card, and a 4 MiB message slot is
  exactly one allocation unit. The clusters skipped for that alignment, and those from the end
  of the last slot up to the next 4 MiB boundary, belong to the hidden file `ALIGNPAD.SYS`, so
  FatFS never allocates them: the free space (where `tmp/` work files go) starts on a 4 MiB
  boundary after the last slot. So a `tmp/` file's data never shares an allocation unit with
  slot data; the directories (including `tmp/` itself) and the small manifest share the
  allocation units before the first slot, and the FATs sit in their own units before the data
  area. The firmware's raw writes never touch either.
- **Cluster sizes.** FatFS decides FAT16 or FAT32 from the cluster count alone (FAT32 needs more
  than 65,525 clusters), so the sizes are chosen per partition:
  - partition 3: 16 KiB, the `roi` slot size, so a `roi` slot is one cluster and a `raw` slot
    16. Bigger clusters would waste space in `roi` slots; smaller ones would make the FAT
    bigger (8 GB card: 1.8 MiB per FAT at 16 KiB, 7.1 MiB at 4 KiB) and the chains the firmware
    walks to check contiguity longer. On cards under about 1.4 GB it steps down to 8 or 4 KiB
    to stay FAT32.
  - partition 2: 2 KiB at 256 MiB (256 MiB at 4 KiB clusters would have too few clusters for
    FAT32), 4 KiB when it is bigger (cards of 4 GB and up, for the image index).
  - partition 1: FAT16 with 4 KiB clusters.
- **Short names.** Slot files and their directories use plain 8.3 names (`slot_00.txt`,
  `012345.jpg`, `012/`), stored with the Windows NT lower-case flags, so each takes one 32-byte
  directory entry. FatFS opens a file by scanning the directory, so a full image directory is
  1002 entries = 32 KiB = two 16 KiB clusters to scan at most. Web pages on partition 1 keep
  their long names.
- **Zeros.** Text slots must start all zero: the firmware finds the end of a log by binary
  search for the first all-zero sector that is followed by 64 more (a shorter zero run inside
  the text is a hole from a card fault and is skipped), so they are always zero filled. Image slots are read
  only up to the length in the image index, and the firmware writes a trailer (magic number and
  CRC) after each image so leftover data is detected, so on a card they are left as they were
  by default (zeroing them is a write of nearly the whole card); `--zero-images` zeroes them.
  In an image file they are zero anyway (holes cost nothing).

## Prepare a card

First see the plan (writes nothing):

```
python3 tools/sdcard/prepare_sdcard.py --size 2GB --plan-only
```

### Straight to the card (recommended)

```
lsblk -o NAME,SIZE,MODEL,TRAN,RM,MOUNTPOINTS     # find the card, e.g. /dev/sdX or /dev/mmcblk0
udisksctl unmount -b /dev/sdX1                   # unmount any of its partitions
sudo python3 tools/sdcard/prepare_sdcard.py --device /dev/sdX --yes-really-erase \
    --from-old-card ~/cameras/welland/old-card.img
```

This erases the whole card. Before writing anything it prints the plan (and stops there if
the settings seed is too big, see `--config-dir`), then what it is about to erase: the
size, vendor, model and serial number from `/sys`, the partitions the kernel knows, and the
partitions and FAT labels found on the card now. On a terminal you then type the device name
(`sdX`) to go on; anything else stops. Run from a script (no terminal), it needs
`--expect-size BYTES`, the card's exact size from `sudo blockdev --getsize64 /dev/sdX`, and
stops if the device has another size. Give `--expect-size` on a terminal too as an extra check.

It refuses a mounted device, a partition (give the whole card), a device that does not look
removable (`--allow-fixed`; an `mmcblk` device counts as removable only if `/sys` says it is an
SD card, not built-in eMMC) or one over 64 GiB (`--allow-large`). An ordinary file given as
`--device` (to test the device path) is overwritten in place only with `--force`.

Write order, so an interrupted run never leaves a card that looks prepared: the old partition
table is zeroed first, then the text slots are zero filled, then the FATs, directories and
small files, then the boot sectors, and the new partition table last. Image slots keep the
card's old data unless `--zero-images` (then expect several minutes for an 8 GB card). The
progress shown is what has reached the card (it syncs every 64 MiB), and "flushing" is shown
while the last data goes out. It then drops the kernel's cached copy of the card (`BLKFLSBUF`)
so the verification that follows reads the card itself, and asks the kernel to re-read the
partition table; if that fails it says so (run `sudo partprobe /dev/sdX`, or unplug and replug
the card). Unplug and replug the card afterwards anyway.

### Via an image file

```
sudo blockdev --getsize64 /dev/sdX               # the card's exact size in bytes
python3 tools/sdcard/prepare_sdcard.py --size 1977614336 card.img
sudo dd if=card.img of=/dev/sdX bs=4M oflag=direct status=progress
```

The image is sparse (an 8 GB image uses about 20 MB of disk and takes seconds). When copying
it, write all of it: do **not** use `dd conv=sparse`, `bmaptool` or anything else that skips
zero blocks, or old data stays inside the slot files.

### Options

- `--from-old-card IMAGE_OR_DIR`: move a camera that runs the stock single-partition layout
  to this one. IMAGE_OR_DIR is an image of its card (`sudo dd if=/dev/sdX of=old-card.img
  bs=4M conv=sparse`; an MBR card or a card with no partition table) or the card's top folder
  (where it is mounted, holding `config/`). From the old card's `config/` it copies only
  `config.ini`, `ref*.jpg`, `reference.jpg`, `align.txt`, `prevalue.ini` and `certs/` (all of
  it) to `config_seed/`, and `*.tflite` and `*.tfl` to `models/`; it also copies the top-level `wlan.ini`
  to the top of partition 2 (`/sdcard/wlan.ini` on the device), never to `config_seed/`.
  Nothing else is taken (old logs, images, web pages and other files, and copies of `wlan.ini`
  inside `config/` or `certs/`, are listed as "not copied"). The firmware copies `config_seed/` into its flash settings partition on first boot
  (rewriting `Model = /config/...` to the models on partition 1, and importing `prevalue.ini`
  into NVS). It connects with the card's `wlan.ini`, copies it into flash only after that
  connection worked, and then deletes it from the card, so the camera keeps its WiFi settings
  and no password stays on the card (see `docs-fork/wifi-in-flash.md`). Partition 1 is read
  only, so a `wlan.ini` there could never be deleted: the firmware ignores any `wlan.ini` in
  `config_seed/`, and the tool never puts one on partition 1 from any source (web pages and
  models included): every path is checked with the firmware's own test (`wlan.ini`,
  `wlan.ini.bak` and other copies, any case, FAT short names such as `WLANIN~1.BAK` and the
  hashed `WLA~1A2B.TMP` / `WL1A2B~1.TMP`, i.e. any name starting with `WL` that holds a `~`, in
  any folder), and such files are left out with a warning. Prepare a new card (or an image of one), so the old card stays as a backup.
- `--config-dir DIR`: instead of `--from-old-card`, a config folder (`config.ini`, `ref*.jpg`,
  `reference.jpg`, `certs/`, ...). Everything in it is copied to `config_seed/` on partition 1,
  except its models (`*.tflite`, `*.tfl`; those at the top go to `models/`, those in
  subfolders are left out), and `wlan.ini` (and copies such as
  `wlan.ini.bak`): a `wlan.ini` in it goes to the top of partition 2 instead, as above.
  Default: `sd-card/config` (the upstream defaults); `--no-seed` leaves the seed out. Keep the
  seed small: the firmware copies it into its 448 KiB settings partition only if its own
  estimate fits (`settings_fs.cpp`, `plan_tree()`): each file rounded up to 4 KiB plus 4 KiB,
  8 KiB per folder (also a folder that holds only models), plus a 16 KiB reserve, against the
  440 KiB free on a freshly formatted partition (less if the settings flash already holds
  files, such as an imported wlan.ini). Otherwise it copies none of it and runs unconfigured.
  The tool makes the same estimate, shows it in the plan (`--plan-only`), warns within 10% of
  the limit and refuses to write a seed over it (drop old `*_org.jpg` or other spare images;
  with `--from-old-card`, copy the old `config/` to a folder, trim it, and use `--config-dir`
  instead) unless `--allow-oversize-seed`. It also refuses, with no override, a seed whose
  `config.ini` has any section header the firmware would loop on at boot, where
  `CreateClassFlow()` makes a flow for the header but that flow's `ReadParameter()` rejects it
  (the table is in `prepare_sdcard.py`, `FW_FLOW_HEADERS`): `[TakeImage]`, `[Alignment]` or
  `[PostProcessing]` in any other case (such as `[takeimage]` or `[POSTPROCESSING]`), since
  the firmware makes the flow in any case but reads the section only in exactly that case; and
  a header that, trimmed and in capitals, starts with `[DIGITS` but is not exactly `[DIGITS]`
  (such as `[Digits] ;note` or `[DigitsOld]`). The error gives the spelling to rename it to
  (or the same with `;` in front to turn the section off). Every other section is read in any
  case. With `--device` the plan is shown, and such a seed refused, before the card is erased
  or its name asked for.
- `--html-dir DIR`: web pages, default `sd-card/html` (the release build's html folder is the
  complete one). `--no-demo` leaves out `demo/`.
- `--ro-mib N` (64), `--log-mib N` (256, or more when the automatic image index needs it):
  partition 1 and 2 sizes, multiples of 4.
- `--text KIND=COUNTxSIZE` or `--text images=auto`, repeatable, replaces the three defaults
  (`message=32x4MiB data=32x1MiB images=auto`). Up to 400 slots (the firmware's limit), sizes in
  4 KiB steps up to 256 MiB (the firmware's limit), at most 8 kinds. An `images` kind (the image
  index) is required: without it the firmware saves no images. Leaving out `message` or `data`
  gives a warning (that log is then not kept on the card).
- `--round-minutes M` (5), `--rois-per-round N` (12), `--min-round-minutes M` (1): the
  camera's planned round interval and ROI images per round, and its shortest round interval,
  for `images=auto` (see above). Slower rounds or fewer ROIs than planned keep images longer
  than the index can find them, so give the camera's real values.
- `--image KIND=SIZE@PERCENT` or `--image KIND=SIZExCOUNT`, repeatable, replaces the defaults
  (`roi=16KiB@75 raw=256KiB@25`). `--roi-percent N` changes just the split.
  A slot must be bigger than the largest JPEG of that kind plus 20 bytes (the trailer); 4 KiB
  to 8 MiB per slot (8 MiB is the firmware's limit), at most 1,000,000 slots per kind and 8
  kinds. The tool parses the manifests it writes with the firmware's grammar and caps
  (`cardfmt.py`, with the firmware's default `ext` for each manifest) and stops if the firmware
  would not read back exactly those kinds.
- `--img-free-mib N` (32): free space kept on partition 3.
- `--zero-images` / `--no-zero-images`: zero the image slots or leave them as they are.
  Default: zero in an image file (free), leave as they are with `--device`.
- `--expect-size BYTES`: with `--device`, the card's exact size; must match. Needed when not
  run from a terminal.
- `--force`: replace an existing image file; with `--device`, allow an ordinary file.
- Sizes: `KiB`/`MiB`/`GiB` (or `K`/`M`/`G`) are binary, `KB`/`MB`/`GB` decimal.

## Read a card back

Reading never writes. Use the card directly or copy it first:

```
sudo dd if=/dev/sdX of=welland.img bs=4M conv=sparse status=progress
python3 tools/sdcard/read_card.py info welland.img
python3 tools/sdcard/read_card.py verify welland.img          # add --deep to read every text slot
python3 tools/sdcard/read_card.py extract welland.img out/
```

`extract` reads everything the way the firmware does (`cardfmt.py` follows its code, and the
tests compare the output with the firmware's own readers) and writes:

- `out/logs/<kind>/<YYYY-MM-DD>.txt`: each text slot as the firmware serves it: from the start
  up to the end its search finds (the first zero sector followed by 64 more, then back to the
  last newline), with NUL bytes (holes left by card faults) skipped. An unfinished last line
  is left out, as the firmware does. Named from the slot's header line
  `# aiote slot day=YYYY-MM-DD kind=<kind>` (a slot without a header is saved as
  `slot_NN_noheader.txt`); holes and unfinished lines are listed under "notes" in the summary;
- `out/images/<kind>/<YYYYMMDDTHHMMSSZ>_<name>`: every image the index (`log/images`) still
  points to. When a slot was reused, only its newest index line counts: the last one in day
  order of the index slots' headers, then position in the file (not by the unix time, which
  can jump when the clock is set after a reboot). Older lines are counted in the summary.
  Index lines the firmware does not accept (cut short by a write failure, ending in `#TRUNC`,
  or malformed) are ignored, and so are index slots without their header. Each image is checked
  like the firmware's `read()`: the 20-byte trailer after it (magic `AIMG`, length and time
  equal to the index line's, CRC-32 of the JPEG) and the JPEG start and end markers. An image
  that fails (its slot was rewritten after the index line, for example when a power cut lost
  the newer image's index line, or a torn write) is skipped and listed under "problems";
- `out/summary.txt`: days, line counts, unfinished last lines, holes, image counts, notes and
  problems.

A damaged FAT chain does not stop the extract: that slot is read straight from its first
cluster for the slot size (slot files are contiguous by construction), and the damage is
listed under "problems" in the summary.

`--since YYYY-MM-DD` limits both (image times are UTC), `--no-images` and `--no-text` skip one
side. `OUTDIR` must be empty or new, so an extract never mixes with an earlier one; `--force`
takes a folder that is not empty and first deletes its `logs/`, `images/` and `summary.txt`
(anything else in it is left alone).

`verify` checks the MBR (three partitions, types, 4 MiB alignment), each volume (label, FAT
type, both FAT copies equal), the manifests (with the firmware's grammar and caps: a line
without `ext=` takes `txt` on partition 2 and `jpg` on partition 3 and that kind's caps, as in
the firmware, which rejects the whole manifest for one bad line: no text logs at all, or no
images; and an `images` text kind when there are image kinds), and that every slot file exists with the
manifest size as one contiguous cluster run with no shared clusters. `--deep` also runs the
firmware's end search on every text slot: data after the end it finds (never read by the
firmware) is a problem; holes and an unfinished last line, which the firmware tolerates, are
printed as notes. Exit status 1 on any problem.

## Tests

```
cd tools/sdcard && python3 -m unittest
```

They build sparse 2 GB and 8 GB images (and small ones), check layout, alignment, manifests and
contiguity, check the settings seed estimate against the firmware's (`test_seed_size.py`: under,
near and over the limit, and the constants against `settings_fs.cpp` and `partitions.csv`),
simulate firmware writes (text appended after the last newline, images written
over older, longer ones) and extract them again, run the `--device` path on a file full of old
data, and check that damage (a fragmented slot, a changed size, a broken chain) is reported.
The device checks (`/sys`, `/proc/mounts`, ioctls) run against fake files; the tests never
touch a real device. Cross-checks, each skipped when missing (the skip message says why):

- ESP-IDF's FatFS compiled for the PC (`hosttest/`): needs `gcc` and an ESP-IDF tree, found via
  `FATFS_SRC` (a `components/fatfs/src` folder), `IDF_PATH`, `../esp-idf` next to the repo,
  `~/esp/esp-idf` or `/home/user/fw/esp-idf`. Mounts each partition through the MBR and as a
  "super floppy" at the partition offset, like the firmware.
- The firmware's own storage code (`test_firmware.py`, `hosttest/fw_harness.cpp`): needs the
  same ESP-IDF tree, `gcc` and `g++`. Builds `jomjol_storage`'s `prealloc_text.cpp`,
  `prealloc_image.cpp` and `manifest.cpp` with that FatFS, lets them write days of logs and
  images onto a card made by `prepare_sdcard.py` (rings wrapping, clean reboots, power cuts
  that lose index lines), and checks that `extract` gives byte for byte what the firmware's
  `read_day_chunk()` and `read()` give, also with holes punched into the text (and on a card
  with the automatic image index); that `cardfmt.py` parses a table of manifests exactly like
  `parse_manifest()`, with no default `ext` and with the firmware's `txt` and `jpg` defaults;
  and that `cardfmt.py`'s wlan.ini test matches the firmware's `isWlanSecretFile()` on the
  cases of its own host test (`jomjol_fileserver_ota/test/host/test_server_path.cpp`) and more
  (the tables and the firmware test's cases are checked without a compiler too).
- `pyfatfs` (`pip install pyfatfs`), an independent FAT reader.
- `file(1)` for the MBR.
