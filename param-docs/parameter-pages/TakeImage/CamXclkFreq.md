# Parameter `CamXclkFreq`

**Camera clock (XCLK)**

The clock the ESP32 gives the camera module (on the ESP32-CAM: GPIO0), in MHz: `8`, `10` or `20`.
Other values are ignored (a warning is logged and `20` is used). `16` is not offered: the ESP32
can only make it with a fractional divider, i.e. a jittery clock.

The camera's pixel clock and frame rate follow it: a lower clock gives fewer frames per second, so the
wait before a picture after the camera is woken (see `CameraPowerDownIdle`) grows with it
(1 s at 20 MHz, 2.5 s at 8 MHz). Some modules show image artefacts at 20 MHz and work better at a
lower clock.

The clock and its harmonics radiate: some harmonic of any of these clocks falls inside every 2.4 GHz
WiFi channel, so changing the clock alone does not remove the WiFi disturbance of a running camera;
`CameraPowerDownIdle` does (the clock only runs while a picture is taken).

For bench tests the clock can be changed until reboot with `/api/v1/diag?xclk_mhz=8|10|20`.

Default Value: `20`

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!

	After changing this parameter you need to update your reference image and alignment markers!
