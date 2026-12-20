# Parameter `Enabled`
Default Value: `false`

Send the log lines to a remote syslog server over UDP, like Tasmota and similar devices do.

Lines are sent whether or not an SD card is present, once WiFi is connected. Lines logged before the
network (and the time) was available are kept in RAM; the most recent 32 of them are sent once the
device is connected, with `(replayed)` in front of the message.

At most 50 lines per second are sent (bursts of up to 100). Lines over that limit are not sent and
are counted as dropped.

The most recent log lines (about 16 KiB) are also kept in RAM and can be read at `/api/v1/log/recent`,
even with syslog disabled and without an SD card. The RAM log keeps lines up to the more detailed of
[`Level`](../Syslog/Level) and the SD card [`LogLevel`](../Debug/LogLevel).

Counters (lines sent, replayed, dropped, rate limited, send errors and so on) are at
`/api/v1/log/stats` (JSON).
