# SD card tools (storage split)

Tools to prepare and read back SD cards for this fork's storage split (see
[STORAGE_DESIGN.md](../../STORAGE_DESIGN.md), "Card layout", "Partition 2", "Partition 3",
"Manifests").

| File                    | What it does                                                        |
|-------------------------|---------------------------------------------------------------------|
| `prepare_sdcard.py`     | builds a card image file (default) or writes a card (`--device`)    |
| `read_card.py`          | `info`, `verify`, `extract` (logs and images) from a card or image  |
| `fatfs.py`              | small FAT16/FAT32 + MBR writer and reader used by both              |
| `test_*.py`, `hosttest/`| tests; `hosttest/` builds ESP-IDF's own FatFS on the PC to cross-check |

Needs Linux and Python 3.8 or newer, nothing else (no mkfs, mtools or pip packages).

**Where to run it:** on big-storage or the laptop. Never on ten64.welland: it is slow and is
kept for network work (Home Assistant, home network, IoT) only.

## Card layout

MBR with three primary partitions, each starting on a 4 MiB boundary (the SD allocation unit):

| # | Firmware mount | Size (default)  | FS    | Label     | Contents                                   |
|---|----------------|-----------------|-------|-----------|--------------------------------------------|
| 1 | `/sdcard/ro`   | 64 MiB @ 4 MiB  | FAT16 | AIOTE_RO  | `html/`, `models/*.tflite`, `config_seed/`, `demo/`, `prepared.txt` (read only to the firmware) |
| 2 | `/sdcard`      | 256 MiB         | FAT32 | AIOTE_LOG | `log/manifest.txt`, `log/<kind>/slot_NN.txt` |
| 3 | `/sdcard/img`  | rest of card    | FAT32 | AIOTE_IMG | `manifest.txt`, `<kind>/DDD/NNNNNN.jpg`, `tmp/` |

Partition 2, text slots (all preallocated and zero filled; slot = day number mod slot count):

| Path                          | Slots | Slot size | Content                                   |
|-------------------------------|-------|-----------|-------------------------------------------|
| `log/message/slot_NN.txt`     | 32    | 4 MiB     | message log                               |
| `log/data/slot_NN.txt`        | 32    | 1 MiB     | data CSV                                  |
| `log/images/slot_NN.txt`      | 32    | 1 MiB     | image index `<unix_time>,<kind>,<slot>,<length>,<name>` |

Partition 3, image slots (all preallocated and zero filled, 1000 files per directory):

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
| 4 GB            | 3.41 GiB    | 16 KiB  | 164,740     | 3,438       |
| 8 GB            | 7.13 GiB    | 16 KiB  | 347,539     | 7,254       |

As an example only (the real numbers depend on the camera's config): with one round every
5 minutes, 10 ROI images and 1 raw image per round, a 2 GB card holds about 25 days of ROI
images and 5 days of raw images; an 8 GB card about 120 and 25 days.

Manifests, one line per kind, exactly:

```
log/manifest.txt (partition 2):
kind=message dir=log/message slots=32 bytes=4194304 ext=txt
kind=data dir=log/data slots=32 bytes=1048576 ext=txt
kind=images dir=log/images slots=32 bytes=1048576 ext=txt

manifest.txt (partition 3), counts depend on the card:
kind=roi dir=roi slots=73340 bytes=16384 ext=jpg
kind=raw dir=raw slots=1530 bytes=262144 ext=jpg
```

### Why it is built this way

- **Contiguous files.** The volumes are built from nothing in memory and clusters are handed
  out strictly in order (directories first, then the small files, then every slot file), so
  each preallocated file is one run of clusters. After writing, `prepare_sdcard.py` reads the
  card back with `read_card.py verify`, which follows every slot file's FAT chain and fails if
  any is fragmented, has the wrong size, is missing or shares clusters with another file. The
  tests also mount the images with ESP-IDF's own FatFS and use its fast-seek link map to check
  every slot is one fragment.
- **Alignment.** Each volume's data area starts on a 4 MiB boundary, and the first slot of each
  kind is moved up to a 4 MiB boundary. Text slot sizes are multiples of 4 KiB, so every 4 KiB
  write block the firmware uses is 4 KiB aligned on the card, and a 4 MiB message slot is
  exactly one allocation unit. FAT and directory updates (only from `tmp/` files) never share
  an allocation unit with slot data.
- **Cluster sizes.** FatFS decides FAT16 or FAT32 from the cluster count alone (FAT32 needs more
  than 65,525 clusters), so the sizes are chosen per partition:
  - partition 3: 16 KiB, the `roi` slot size, so a `roi` slot is one cluster and a `raw` slot
    16. Bigger clusters would waste space in `roi` slots; smaller ones would make the FAT
    bigger (8 GB card: 1.8 MiB per FAT at 16 KiB, 7.1 MiB at 4 KiB) and the chains the firmware
    walks to check contiguity longer. On cards under about 1.4 GB it steps down to 8 or 4 KiB
    to stay FAT32.
  - partition 2: 2 KiB (256 MiB at 4 KiB clusters would have too few clusters for FAT32).
  - partition 1: FAT16 with 4 KiB clusters.
- **Short names.** Slot files and their directories use plain 8.3 names (`slot_00.txt`,
  `012345.jpg`, `012/`), stored with the Windows NT lower-case flags, so each takes one 32-byte
  directory entry. FatFS opens a file by scanning the directory, so a full image directory is
  1002 entries = 32 KiB = two 16 KiB clusters to scan at most. Web pages on partition 1 keep
  their long names.
- **Zeros.** Text slots must start all zero: the firmware finds the end of a log by binary
  search for the first all-zero sector. Image slots are zeroed too, though only the index
  length of each image is ever read.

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
    --config-dir ~/cameras/welland/config
```

This erases the whole card. It writes the partition table and file systems, then writes zeros
over every slot file (nearly the whole card, so expect several minutes for an 8 GB card), and
finally verifies the card. It refuses a mounted device, a partition (give the whole card), a
device that does not look removable (`--allow-fixed`) or one over 64 GiB (`--allow-large`).
Unplug and replug the card afterwards.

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

- `--config-dir DIR`: an existing camera's config folder (`config.ini`, `ref*.jpg`,
  `reference.jpg`, `certs/`, ...). Copied to `config_seed/` on partition 1; its `*.tflite` go to
  `models/`. The firmware copies `config_seed/` into its flash settings partition on first
  boot (448 KiB, so keep the seed small). Default: `sd-card/config` (the upstream defaults);
  `--no-seed` leaves it out.
- `--html-dir DIR`: web pages, default `sd-card/html` (the release build's html folder is the
  complete one). `--no-demo` leaves out `demo/`.
- `--ro-mib N` (64), `--log-mib N` (256): partition 1 and 2 sizes, multiples of 4.
- `--text KIND=COUNTxSIZE`, repeatable, replaces the three defaults
  (`message=32x4MiB data=32x1MiB images=32x1MiB`). Up to 100 slots, sizes in 4 KiB steps.
- `--image KIND=SIZE@PERCENT` or `--image KIND=SIZExCOUNT`, repeatable, replaces the defaults
  (`roi=16KiB@75 raw=256KiB@25`). `--roi-percent N` changes just the split.
  A slot must be bigger than the largest JPEG of that kind; at most 1,000,000 slots per kind.
- `--img-free-mib N` (32): free space kept on partition 3.
- Sizes: `KiB`/`MiB`/`GiB` (or `K`/`M`/`G`) are binary, `KB`/`MB`/`GB` decimal.

## Read a card back

Reading never writes. Use the card directly or copy it first:

```
sudo dd if=/dev/sdX of=welland.img bs=4M conv=sparse status=progress
python3 tools/sdcard/read_card.py info welland.img
python3 tools/sdcard/read_card.py verify welland.img          # add --deep to read every text slot
python3 tools/sdcard/read_card.py extract welland.img out/
```

`extract` writes:

- `out/logs/<kind>/<YYYY-MM-DD>.txt`: each text slot up to its first NUL byte, named from the
  slot's header line `# aiote slot day=YYYY-MM-DD kind=<kind>` (a slot without a header is saved
  as `slot_NN_noheader.txt`);
- `out/images/<kind>/<YYYYMMDDTHHMMSSZ>_<name>`: every image the index (`log/images`) still
  points to, cut to the index length. When a slot was reused, only its newest index line
  counts; older lines are counted in the summary;
- `out/summary.txt`: days, line counts, unfinished last lines, image counts and problems.

`--since YYYY-MM-DD` limits both (image times are UTC), `--no-images` and `--no-text` skip one
side.

`verify` checks the MBR (three partitions, types, 4 MiB alignment), each volume (label, FAT
type, both FAT copies equal), the manifests, and that every slot file exists with the manifest
size as one contiguous cluster run with no shared clusters. Exit status 1 on any problem.

## Tests

```
cd tools/sdcard && python3 -m unittest
```

They build sparse 2 GB and 8 GB images (and small ones), check layout, alignment, manifests and
contiguity, simulate firmware writes (text appended after the last newline, images written
over older, longer ones) and extract them again, run the `--device` path on a file full of old
data, and check that damage (a fragmented slot, a changed size) is reported. Cross-checks, each
skipped when missing:

- ESP-IDF's FatFS compiled for the PC (`hosttest/`): needs `gcc` and an ESP-IDF tree, found via
  `FATFS_SRC`, `IDF_PATH`, `../esp-idf` next to the repo, or `~/esp/esp-idf`. Mounts each
  partition through the MBR and as a "super floppy" at the partition offset, like the firmware.
- `pyfatfs` (`pip install pyfatfs`), an independent FAT reader.
- `file(1)` for the MBR.
