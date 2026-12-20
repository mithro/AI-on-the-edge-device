# Parameter `Format`
Default Value: `3164`

Message format:

- `3164`: BSD syslog ([RFC 3164](https://www.rfc-editor.org/rfc/rfc3164)), as used by Tasmota:
  `<134>Dec 21 08:30:00 watermeter MAIN: message` (local time from [`TimeZone`](../System/TimeZone)).
- `5424`: [RFC 5424](https://www.rfc-editor.org/rfc/rfc5424):
  `<134>1 2026-12-20T22:00:00.123Z watermeter MAIN - - - message` (UTC, milliseconds).

The tag is the firmware module that logged the line. Messages longer than 1024 bytes are cut.
