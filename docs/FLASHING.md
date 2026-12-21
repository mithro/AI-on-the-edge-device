# Flashing this fork over USB

This fork (storage split, see `STORAGE_DESIGN.md`) uses a new flash partition table. A camera
running stock AI-on-the-Edge-Device firmware must be flashed **once over USB**; OTA cannot change
the partition table. Later updates can use OTA as usual.

## Flash layout (code/partitions.csv)

| Offset   | Size  | Content                    | Written by the USB flash?            |
|----------|-------|----------------------------|--------------------------------------|
| 0x1000   |       | bootloader                 | yes (`bootloader/bootloader.bin`)    |
| 0x8000   | 4K    | partition table            | yes (`partition_table/partition-table.bin`) |
| 0x9000   | 16K   | nvs (WiFi driver, prevalue)| no (kept)                            |
| 0xD000   | 8K    | otadata                    | **yes** (`ota_data_initial.bin`)     |
| 0xF000   | 4K    | phy_init                   | no                                   |
| 0x10000  | 1792K | ota_0 (firmware)           | yes (`AI-on-the-edge.bin`)           |
| 0x1D0000 | 1792K | ota_1                      | no                                   |
| 0x390000 | 448K  | settings (LittleFS)        | no: left alone, created on first boot|

## Why otadata must be written too

Stock firmware has ota_0 at 0x10000 (1900K) and ota_1 at 0x1EB000. If the camera's last OTA
went to ota_1, the old otadata (0xD000) says "boot ota_1". With the new table, ota_1 starts at
0x1D0000, which now holds stale bytes from the old ota_0: the bootloader would try to boot them.
Writing `ota_data_initial.bin` (all 0xFF) at 0xD000 makes the bootloader start the new image in
ota_0. Erasing the region does the same: `esptool.py ... erase_region 0xD000 0x2000`.

## Commands

From the build directory (e.g. after `tools/idf/build.sh /path/to/build`), with the camera in
download mode (IO0 to GND while resetting) on `/dev/ttyUSB0`:

```sh
esptool.py --chip esp32 -p /dev/ttyUSB0 -b 460800 \
    --before default_reset --after hard_reset \
    write_flash --flash_mode dio --flash_freq 40m --flash_size 4MB \
    0x1000  bootloader/bootloader.bin \
    0x8000  partition_table/partition-table.bin \
    0xD000  ota_data_initial.bin \
    0x10000 AI-on-the-edge.bin
```

`idf.py -p /dev/ttyUSB0 flash` writes the same four images.

Leave the settings partition (0x390000) out of the command. On the first boot the firmware finds
no LittleFS there (erased flash, or old firmware bytes from the stock ota_1), formats it, and
seeds it from the card's `config_seed/` (partition 1). It formats **only** when there is no
LittleFS superblock: a LittleFS that exists but does not mount (corruption, or a newer on-disk
version) is left untouched and the settings stay unavailable, so `wlan.ini` and `config.ini` are
never wiped by mistake. To deliberately start the settings afresh, erase the partition:

```sh
esptool.py --chip esp32 -p /dev/ttyUSB0 erase_region 0x390000 0x70000
```

The prevalue lives in NVS (0x9000), which the commands above keep. A full `erase_flash` also
works for the first flash; it clears NVS (the prevalue is then imported again from an old
`prevalue.ini` if one is in the settings, see below).

## Upgrading a camera and its card from stock firmware

Stock firmware keeps everything, settings included, on a single FAT card partition (`config/`).
This firmware mounts the settings partition in flash at `/sdcard/config`, which hides any
`config/` folder on the card: an old card's settings are **not** read.

1. Copy the old card's `config/` folder to a PC (or keep the old card).
2. Prepare a new card (or the same card, which erases it) with `tools/sdcard/prepare_sdcard.py`,
   passing that folder with `--config-dir`: it becomes `config_seed/` on partition 1 and its
   `*.tflite` files go to `models/`. See `tools/sdcard/README.md`.
   To keep the WiFi settings, also copy the old card's top-level `wlan.ini` into that folder
   (or use `--from-old-card`, which takes it): it is put at the top of partition 2, never into
   `config_seed/`.
3. Flash the firmware as above and boot with the new card. The first boot formats the settings
   partition and copies `config_seed/` into it (models stay on the card; `Model = /config/...`
   lines are rewritten to `/ro/models/...`). It connects with the card's `wlan.ini`, copies it
   into flash once the connection worked and then deletes it from the card
   (`docs-fork/wifi-in-flash.md`).

If there is no `config.ini` in flash and no `config_seed/` on the card, the log says so at error
level and the camera runs unconfigured: WiFi (from the WiFi settings work), the API and
`/capture` still work, so `config.ini` can also be uploaded by hand.

A seed that fails (for example not enough room in the 448K settings partition, or a copy error)
leaves `/sdcard/config/seed_failed.txt` and is not retried on every boot: it is tried at most
twice for the same seed. Fix the card's `config_seed/` (a changed seed is tried afresh) or delete
that file to retry.

### Prevalue

An old `prevalue.ini` copied into the settings is imported into NVS once, on the first boot that
finds no prevalue in NVS. After the import is committed the file is renamed to
`prevalue.ini.imported`, so a later NVS erase does not bring back that stale value.
