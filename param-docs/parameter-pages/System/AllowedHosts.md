# Parameter `AllowedHosts`
Default Value: empty

!!! Warning
    This is an **Expert Parameter**! Only change it if you understand what it does!

Extra host names under which the device may be reached, e.g. `cam.example.net,watermeter.lan`
(comma separated, no spaces; letters, digits, `.`, `-` and `_`).

Requests that change something (uploads, deletes, firmware updates, reboot, ...) and reading the
settings through the file server (`/fileserver/config/...`) are only answered when the URL names the
device by its IP address, its hostname or `hostname.local`. This protects against DNS rebinding: a
web page on another site whose name resolves to the camera's IP address. Other names get
`403 Forbidden`; list them here if you use one, e.g. a DDNS or CNAME alias, `hostname.<your domain>`
or a reverse proxy that passes its own name on in the `Host` header. Only list names that you
control. Not needed with HTTP basic auth: a request with valid credentials is always accepted.
