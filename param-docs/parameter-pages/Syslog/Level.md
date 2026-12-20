# Parameter `Level`
Default Value: `3` (`INFO`)

Only log lines at or above this level are sent to the syslog server and kept in the in-RAM log
(`/api/v1/log/recent`). Same scale as the SD card [`LogLevel`](../Debug/LogLevel), but independent of it:
a high syslog level does not cause any extra writes to the SD card.

Available options:

- `1`: `ERROR`
- `2`: `WARNING`
- `3`: `INFO`
- `4`: `DEBUG`
