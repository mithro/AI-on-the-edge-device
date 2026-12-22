# Parameter `CamXclkFreq`

**Camera clock (XCLK)**

The clock the ESP32 gives the camera module (on the ESP32-CAM: GPIO0), in MHz: `8`, `10` or `20`.
Other values are ignored (a warning is logged and `10` is used). `16` is not offered: the ESP32
can only make it with a fractional divider, i.e. a jittery clock.

Default `10`: on the bench (ESP32-CAM, OV2640) a camera running all the time at 20 MHz lost 66.5 %
of the WiFi pings and `/capture` sent truncated pictures; at 10 and 8 MHz no pings were lost and
pictures came complete. Stock firmware uses 20 MHz. Some modules also show image artefacts at 20 MHz.

The camera's pixel clock and frame rate follow it: a lower clock gives fewer frames per second, so the
wait before a picture after the camera is woken (see `CameraPowerDownIdle`) grows with it
(1 s at 20 MHz, 2 s at 10 MHz, 2.5 s at 8 MHz). So at the default 10 MHz a `/capture` that wakes
the camera takes about 1 s longer than at 20 MHz.

Existing `config.ini` files keep what they say: a file with `CamXclkFreq = 20` (or
`CameraPowerDownIdle = light`) keeps that value until it is edited; only files without the
parameter get the new default.

With `CameraPowerDownIdle` = `full` (default) the clock only runs while a picture is taken, so the
WiFi is disturbed only then.

For bench tests the clock can be changed until reboot with `/api/v1/diag?xclk_mhz=8|10|20`.

Default Value: `10`

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!

	After changing this parameter you need to update your reference image and alignment markers!
