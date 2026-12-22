# Parameter `WaitBeforeTakingPicture`

Waiting time between switching the flash light (onboard LED) on and taking the picture.

Unit: seconds

Range: `0` to `10` (this fork). The flash wait holds the camera lock, so a larger value is capped at 10 seconds
(and a negative one raised to 0) when it is read from `config.ini` or set on the setup page (one error in the log
naming the setting and the cap). The firmware uses whole seconds; `0` in the configuration file stands for 2 seconds
(as before). The configuration page also limits the field to `0` .. `10`.

Default Value: `2`

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!
