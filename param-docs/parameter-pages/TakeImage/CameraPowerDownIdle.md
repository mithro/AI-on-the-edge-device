# Parameter `CameraPowerDownIdle`

**Power the camera down between pictures**

- When **true**, the camera is switched off after each picture: the camera driver is stopped, the
  camera clock (XCLK) is stopped and the sensor is put in power-down. The next picture (a flow round,
  `/capture`, `/img_tmp/raw.jpg`, the reference image pages) switches it on again, applies the camera
  settings again and waits until the automatic exposure has settled (1 s at a 20 MHz camera clock,
  counting the wait with the flash LED on) before the picture is taken. The live stream (`/stream`)
  keeps the camera on until it ends.
- When **false**, the camera keeps running between pictures (as in v16.1.0 and before).

A running camera disturbs the ESP32's own WiFi: on an ESP32-CAM (AI-Thinker, OV2640) with the camera
running and idle, 25 to 75 % of the pings were lost; with the camera off, 0 to 1 %. Switching the
camera on costs about half a second per picture (plus the settle wait where there is no flash wait).

For bench tests this can be changed until reboot with `/api/v1/diag?camera_idle=on|off`.

Default Value: `true`

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!
