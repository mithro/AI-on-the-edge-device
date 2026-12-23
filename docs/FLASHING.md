# Flashing this fork over USB

This fork (storage split, see `STORAGE_DESIGN.md`) uses a new flash partition table. A camera
running stock AI-on-the-Edge-Device firmware must be flashed **once over USB**; OTA cannot change
the partition table. Later updates of this firmware can use OTA (see "Updates over WiFi" below).

**Never OTA between stock firmware and this firmware, in either direction: both need USB.**

- Stock to this firmware by OTA: the stock partition table stays, so there is no settings
  partition. The firmware logs this at error level and keeps WiFi + API only as far as it can:
  an unprepared stock card (one FAT partition with `config/`) is mounted read only at `/sdcard`
  the upstream way, so its `wlan.ini` and `config/config.ini` are used as they are (nothing is
  written to the card); without such a card it joins WiFi only with the settings the WiFi driver
  kept in NVS. The flow and the web pages do not run. Flash over USB to finish the upgrade.
- This firmware to stock by OTA: the new partition table stays. Stock firmware mounts card
  partition 1 (the read-only web pages and models) at `/sdcard`, finds no `wlan.ini` and no
  `config/config.ini` there (they are in this firmware's settings partition, which stock firmware
  does not know) and starts its setup access point: the camera is no longer reachable on your
  WiFi. Going back to stock needs a USB flash of the stock images (and the stock card layout).

## Flash layout (code/partitions.csv)

| Offset   | Size  | Content                    | Written by the USB flash?            |
|----------|-------|----------------------------|--------------------------------------|
| 0x1000   |       | bootloader (app rollback)  | **yes** (`bootloader/bootloader.bin`)|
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
ota_0, and on that first boot the bootloader of this firmware records ota_0 as valid in otadata (so
a USB-flashed firmware needs no confirmation and is never rolled back). Erasing the region does the same: `esptool.py ... erase_region 0xD000 0x2000`.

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

**Do not leave out `bootloader/bootloader.bin`.** This firmware enables app rollback
(`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`, see "Updates over WiFi"), which lives in the bootloader.
The bootloader can only be written over USB, so this one USB flash is the only chance to install
it: with the old (stock) bootloader every later OTA image simply runs, and a bad one can only be
recovered over USB.

`tools/idf/build.sh` needs `IDF_PATH` set to an ESP-IDF 5.3.1 checkout, e.g.
`IDF_PATH=$HOME/esp/esp-idf tools/idf/build.sh /path/to/build`; it stops with an error otherwise.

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

## Checklist before the camera goes back to a remote site

- The USB flash wrote all four images above, `bootloader/bootloader.bin` and `ota_data_initial.bin` included (app
  rollback, see "Updates over WiFi").
- The camera got an IP address on the WiFi it will use there, so its WiFi settings are confirmed (no `unconfirmed`
  line left in `/config/wlan.ini`, see "Wrong WiFi settings").
- Set `[System] AllowedHosts` in config.ini (or use the IP address) before relying on a hostname other than
  `<hostname>` or `<hostname>.local`, e.g. `<hostname>.lan` or `<hostname>.<DHCP domain>`: with basic auth off, the
  update endpoints, `/reboot`, saving the configuration and `/fileserver/config/...` answer 403 for any other name
  (see "Updates over WiFi").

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
   `config_seed/`. (A `wlan.ini` that an older version of the tool put into `config_seed/` is
   not seeded; if partition 2 has no `wlan.ini` and flash has no WiFi settings, or unconfirmed
   ones that may be replaced (see "Wrong WiFi settings"), the firmware copies it into flash, with a warning: its
   password stays on the read-only partition until the card is prepared again.)
3. Flash the firmware as above and boot with the new card. The first boot formats the settings
   partition and copies `config_seed/` into it (models stay on the card; `Model = /config/...`
   lines are rewritten to `/ro/models/...`). It connects with the card's `wlan.ini`, copies it
   into flash once the connection worked and then deletes it from the card, overwriting it with
   zeros first (`docs-fork/wifi-in-flash.md`). The card's own wear levelling may still keep an old
   copy of those sectors in its spare blocks, beyond the firmware's reach: treat a card that held a
   `wlan.ini` as holding the WiFi password, and wipe or destroy it before giving it away. The setup
   access point writes the WiFi settings straight to flash and never puts them on the card.
   Settings from the setup access point are unconfirmed until they connect: see "Wrong WiFi
   settings".

If there is no `config.ini` in flash and no `config_seed/` on the card, the log says so at error
level and the camera runs unconfigured: it joins WiFi (from the WiFi settings work), the API and
`/capture` work, and the flow (scheduled capture + AI reading) is not started. A missing
`config.ini` alone never starts the setup access point; that only happens when there are no usable
WiFi settings at all (no usable `wlan.ini` in flash or on the card, none kept by the WiFi driver; a
`wlan.ini` that is empty or has no SSID counts as none), or for unconfirmed WiFi settings that get no
IP address within 10 minutes of boot (see "Wrong WiFi settings"). Upload
`config.ini` to `/config/` (the settings partition) and reboot.

An unprepared stock card in a camera flashed with this firmware (same partition table as above):
the firmware seeds the settings partition from the card's `config/` folder (read only, models not
copied) and copies its top-level `wlan.ini` into flash, unconfirmed, if flash has no WiFi settings or
unconfirmed ones that may be replaced (see "Wrong WiFi settings"; it cannot be deleted from the card, which is never
written). WiFi, the API and MQTT
work; the flow and the web pages need a prepared card.

A seed that fails (for example not enough room in the 448K settings partition, or a copy error)
leaves `/sdcard/config/seed_failed.txt` and is not retried on every boot: it is tried at most
twice for the same seed. Fix the card's `config_seed/` (a changed seed is tried afresh) or delete
that file to retry.

### Prevalue

An old `prevalue.ini` copied into the settings is imported into NVS once, on the first boot that
finds no prevalue in NVS. After the import is committed the file is renamed to
`prevalue.ini.imported`, so a later NVS erase does not bring back that stale value.

The saved prevalue (imported or stored by an earlier boot) is used only once the clock is set:
after a power-on, its age against `PreValueAgeStartup` is decided in the first round after NTP has
set the clock; until then it is not used and a reading is taken as read. Stock firmware decided at
boot, before NTP, and so trusted a value of any age (see `STORAGE_DESIGN.md`, prevalue).

## Wrong WiFi settings

WiFi settings that reach flash without having connected (typed into the setup access point, or
copied from a card's read-only partition: a stock card or `config_seed/wlan.ini`) are marked
**unconfirmed** in `/config/wlan.ini` (lines `; [device] ...`, `unconfirmed = ...`; details in
`docs-fork/wifi-in-flash.md`). The first IP address with them removes the mark. Ways back from wrong
settings, in order:

1. **Unconfirmed settings: wait.** If they get no IP address within 10 minutes of boot, the camera
   reboots into the open setup access point `AI-on-the-Edge` (http://192.168.4.1), which says which
   SSID failed and offers the WiFi form again. Enter the corrected settings and reboot (without the
   reboot it reboots by itself 2 minutes after the page's last request, to try them). With no request
   to the page (http://192.168.4.1) for 10 minutes, and 30 minutes after it started in any case (a phone
   that joins the open network by itself keeps neither going), it reboots by itself and tries the
   stored settings again (in case the router was only down), and so on until they connect. Settings
   that have connected once are confirmed and never fall back to the access point: a router outage
   only delays the connection.
2. **A card prepared with `tools/sdcard/prepare_sdcard.py`** with a corrected `wlan.ini` at the top of
   partition 2: tried first at every boot, confirmed or not; copied into flash once it connects, then
   overwritten with zeros and deleted from the card. This also fixes confirmed settings that stopped
   working (e.g. a new router password).
3. **A stock card** (or one from an older prep tool) with a `wlan.ini` on the read-only partition:
   replaces unconfirmed settings once per card file (it does not overwrite settings entered in the
   setup access point after it failed), never confirmed ones. Settings typed into the setup access
   point are tried first: the card file replaces them only after a boot in which they got no IP address
   for 10 minutes, and not on the boot that starts the access point for them.
4. **USB**: erase the settings partition and NVS, then boot and set up again (setup access point, or
   a card's `wlan.ini`). NVS must be erased too: the WiFi driver keeps a copy of the last working
   settings there and would use it, so the setup access point would not start. This also removes
   `config.ini` (seeded again from the card's `config_seed/`) and the prevalue:

   ```sh
   esptool.py --chip esp32 -p /dev/ttyUSB0 erase_region 0x9000 0x4000
   esptool.py --chip esp32 -p /dev/ttyUSB0 erase_region 0x390000 0x70000
   ```

## Updates over WiFi

Every OTA update is checked by the camera itself (app rollback): the new firmware starts as
"pending verify" and is confirmed only once all of these hold:

- WiFi has an IP address and the web server runs, and
- the first flow round (camera + AI reading, MQTT) has finished, or the flow is not started at all
  (no `config.ini`, no usable card, init errors, autostart off), or 120 s have passed since WiFi
  and the web server were up (a flow that is delayed, slow or stuck does not block the
  confirmation: the camera can still be updated over WiFi).

The log says "New firmware confirmed" on success. If it is not confirmed within 5 minutes of boot,
or within 5 minutes of WiFi and the web server first coming up, whichever is later (it crashes in a
loop, never joins WiFi, never starts the web server), the camera restarts into the previous firmware
by itself. Note: a WiFi network that is down for those 5 minutes after the update also makes it go
back to the previous firmware; just update again (the same version can be installed again after a
rollback). This needs the bootloader of this firmware (flashed over USB, see above).

**Any reset before the confirmation goes back to the previous firmware**: a crash or watchdog
reset, a reboot, and also a power cut or a brownout (a weak supply when WiFi and the camera start
together) during those first minutes. The bootloader cannot tell these apart from a broken
firmware. Keep the power stable until the log says "New firmware confirmed"; after a rollback by
a power problem, just update again. While the new firmware is not confirmed yet:

- `/ota_direct` answers 503;
- `/reboot` and a firmware update through `/ota` answer 503 (a reboot would go back), unless the
  conditions above hold by then, in which case the firmware is confirmed first;
- a reboot from the firmware itself (camera failure, the flow changing the WiFi settings) confirms
  first if the conditions hold, else logs "Reboot ... while the new firmware is not confirmed ...:
  the bootloader goes back to the previous firmware";
- a card update staged before (`update.txt`) is left in place, and the camera reboots once right
  after the confirmation to install it (not if the staged image is the firmware now running, or would
  be refused).

If `update.txt` cannot be deleted at boot (a failing card), the staged update is not installed (logged): it
would otherwise be installed again at every boot. Use `/ota_direct`.

Every update path checks that the image is a firmware of this fork: an ESP32 app image, project
`AI-on-the-edge`, and the fork marker `aiote-fork/storage-split/1` (a custom app description right
after the ESP-IDF app description, `aiote_fork_app_desc` in `server_ota.cpp`). Stock
AI-on-the-Edge-Device images have no marker and are refused: by `/ota_direct` unless `?force=1` is
added, and always by the card path (`/ota` answers 409 with the reason and deletes the upload; an image
staged some other way is refused and deleted at boot, logged). Builds of this fork from before the
marker are refused the same way (use `/ota_direct?force=1` once).

The update endpoints (`/ota_direct`, `/ota`, `/reboot` and the other endpoints that change state)
and reading the settings through the file server (`/fileserver/config/...`) only accept requests
whose `Host` is the camera's IP address (`a.b.c.d` or `[IPv6]`), its hostname, `hostname.local` or a
name listed in config.ini `[System] AllowedHosts` (comma separated, e.g.
`AllowedHosts = cam.example.net,watermeter.lan`: DDNS / CNAME aliases, `hostname.<your domain>`, a
reverse proxy that passes its own name on); other names, including `hostname.lan` and
`hostname.<DHCP domain>` (the firmware does not know the DHCP domain), get 403 (protection against DNS
rebinding from web pages, since basic auth is off by default). The 403 text names the refused Host and
says to use the IP address or list the name in `AllowedHosts` (read at boot). Use the IP or the
hostname in the URL, or list the name. With basic auth on, requests with valid credentials
are not checked. The file server never serves or lists the read-only card partition's
`ro/config_seed/` (or a stock card's `ro/config/`): it may hold an old config.ini with passwords and
certificate keys that can never be deleted there. A WiFi password left on partition 1 shows as
`"wlan_secret_on_readonly_card": true` in `/api/v1/storage` and `/sysinfo`: re-prepare the card.

- Firmware without a card, or with any card: `POST /ota_direct` streams the `.bin` straight into
  the inactive OTA slot (no card involved):
  `curl -H "Content-Type: application/octet-stream" --data-binary @AI-on-the-edge.bin http://<host>/ota_direct`
  (add `-u user:pass` with basic auth). Only between builds of this firmware (see above); other
  images are refused unless `?force=1` is added.
- `/ota` (the web page's update) stages every upload in `/sdcard/firmware` and writes
  `/sdcard/update.txt`, both on card partition 2, so it needs a usable card; without one it answers
  503 and points to `/ota_direct`. `.zip` (web page) updates are refused: the web pages are on the
  read-only card partition 1, which only `tools/sdcard` writes.
- Models uploaded through `/ota` (`.tflite` / `.tfl`) are installed into the **448K settings
  partition** in flash (`/sdcard/config/<name>`, copied to a temporary file and renamed, old model
  kept until then), next to config.ini, the reference images and the certificates. The upload is
  refused (507) if it would leave less than 32 KiB plus room to replace the reference image free:
  the larger of 5/4 of the current `reference.jpg` size and 96 KiB (replacing `reference.jpg` later
  needs room for it and its temporary copy at the same time; the margin and the 96 KiB floor cover a
  somewhat larger new image and a missing or small current one). Larger or several models belong on the
  card's read-only partition (`/sdcard/ro/models`, written by `tools/sdcard`). Model uploads need a
  usable card for the staging file.
