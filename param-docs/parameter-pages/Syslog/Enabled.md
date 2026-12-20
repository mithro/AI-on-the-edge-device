# Parameter `Enabled`
Default Value: `false`

Send the log lines to a remote syslog server over UDP, like Tasmota and similar devices do.

Lines are sent whether or not an SD card is present, once WiFi is connected. Lines logged before the
network (and the time) was available are kept in RAM; the most recent 32 of them are sent once the
device is connected, with `(replayed)` in front of the message.

The most recent log lines (about 16 KiB, filtered by [`Level`](../Syslog/Level)) are also kept in RAM and
can be read at `/api/v1/log/recent`, even with syslog disabled and without an SD card.
