# Parameter `CameraPowerDownIdle`

**Power the camera down between pictures**

- `light` (default): after each picture the camera stops capturing, the sensor is put in power-down
  and the camera clock (XCLK) is stopped; the camera driver and its memory stay allocated. The next
  picture (a flow round, `/capture`, `/img_tmp/raw.jpg`, the reference image pages) starts the clock,
  takes the sensor out of power-down, checks it and applies the camera settings again (about 0.15 s).
  If the check fails or no picture comes, the camera is initialised again as at boot.
- `full`: as `light`, but the camera driver is stopped and its memory freed after each picture; the
  next picture initialises the camera as at boot (about 0.5 s). For comparisons on the bench.
- `off`: the camera keeps running between pictures (as in v16.1.0 and before).

`true` (older files) means `light`, `false` means `off`.

After the camera is switched on, the picture is taken only once the automatic exposure has settled
(1 s at a 20 MHz camera clock, counting the wait with the flash LED on). The live stream (`/stream`)
keeps the camera on until it ends, and waits the same time before its first frame.

A running camera disturbs the ESP32's own WiFi: on an ESP32-CAM (AI-Thinker, OV2640) with the camera
running and idle, 25 to 75 % of the pings were lost; with the camera off, 0 to 1 %.

If switching the camera on fails, that flow round is skipped; a second failure in a row reboots the
device. After two such reboots in a row the camera stays on (as `off`, at 20 MHz) for one boot, with a
warning in the log; a round with a picture returns to this setting after the next reboot.

For bench tests this can be changed until reboot with `/api/v1/diag?camera_idle=off|light|full`.

Default Value: `light`

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!
