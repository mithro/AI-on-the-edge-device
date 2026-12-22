# Parameter `WaitBeforeTakingPicture`

Waiting time between switching the flash light (onboard LED) on and taking the picture.

Unit: seconds

Range: `0` to `10` (this fork). The flash wait holds the camera lock, so a larger value is capped at 10 seconds
when it is read from `config.ini` or set on the setup page (one error in the log naming the setting and the cap); a
negative value is raised to 0 seconds there (no wait, also with one error in the log). The firmware uses whole
seconds; `0` in the configuration file stands for 2 seconds (as before). The configuration page saves a value above
`10` as `10`; its field turns a negative value typed into it into `0` (2 seconds), as before.

Default Value: `2`

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!
