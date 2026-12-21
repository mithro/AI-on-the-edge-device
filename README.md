# Bench test binaries: storage-split at 01d0b33

Built with ESP-IDF 5.3.1 from branch `storage-split`, commit 01d0b33.
For the spare ESP32-CAM on the rpi4 bench only. Not for the meter cameras.

USB flash (after saving a full read-back of the old flash):

    esptool.py --chip esp32 -b 460800 write_flash \
      0x1000 bootloader.bin 0x8000 partition-table.bin \
      0xd000 ota_data_initial.bin 0x10000 AI-on-the-edge.bin

Check files with `sha256sum -c SHA256SUMS`.

`AI-on-the-edge.elf` is included to decode backtraces (`xtensa-esp32-elf-addr2line -pfiaC -e AI-on-the-edge.elf <addresses>`).
