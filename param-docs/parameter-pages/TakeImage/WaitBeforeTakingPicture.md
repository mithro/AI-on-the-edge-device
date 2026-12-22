# Parameter `WaitBeforeTakingPicture`

Waiting time between switching the flash light (onboard LED) on and taking the picture.

Unit: seconds

Range: `0` to `10` (this fork). The flash wait holds the camera lock, so a larger value is capped at 10 seconds
when the configuration is read (one error in the log naming the setting and the cap). The firmware uses whole
seconds; `0` in the configuration file stands for 2 seconds (as before).

Default Value: `5`

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!
