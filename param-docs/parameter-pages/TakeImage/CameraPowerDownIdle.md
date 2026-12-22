# Parameter `CameraPowerDownIdle`

**Power the camera down between pictures**

- `full` (default): after each picture the sensor is put in power-down, the camera driver is stopped,
  its memory freed and the camera clock (XCLK) stopped. The next picture (a flow round, `/capture`,
  `/img_tmp/raw.jpg`, the reference image pages) initialises the camera as at boot and applies the
  camera settings again (about 0.35 s on the bench).
- `light` (not recommended): as `full`, but the camera driver and its memory stay allocated; the
  next picture starts the clock, takes the sensor out of power-down, checks it and applies the
  camera settings again. On the ESP32-CAM tested (OV2640) the sensor lost its registers in
  power-down every time, so every `light` wake fell back to a full initialisation and took longer
  (about 0.47 s) than `full`. Kept for other camera modules and for bench comparisons.
- `off`: the camera keeps running between pictures (as in v16.1.0 and before).

`true` and `on` (older files) mean `full`, `false` means `off`.

After the camera is switched on, the picture is taken only once the automatic exposure has settled
(2 s at the default 10 MHz camera clock, 1 s at 20 MHz, 2.5 s at 8 MHz, counting the wait with the
flash LED on). The picture is copied out of the camera's buffer and the camera switched off before
the picture is processed or sent over the network (`/capture`, `/img_tmp/raw.jpg`). The live stream
(`/stream`) keeps the camera on until it ends, and waits the same time before its first frame.

A running camera disturbs the ESP32's own WiFi: on an ESP32-CAM (AI-Thinker, OV2640) with the camera
running at a 20 MHz clock, 25 to 75 % of the pings were lost; with the camera powered down between
pictures (`full` or `light`), none of 1,600 pings, also while pictures were taken.

If switching the camera on fails, that flow round is skipped; a second failure in a row reboots the
device. After two such reboots in a row the camera stays on (as `off`, at 10 MHz, which lost no pings
on the bench) for 288 flow rounds or 24 h, with a warning in the log; then this setting is tried
again.

For bench tests this can be changed until reboot with `/api/v1/diag?camera_idle=off|light|full`.

Default Value: `full`

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!
