# Remote syslog (UDP, RFC 3164 / RFC 5424) and a RAM ring of recent log lines.
# Sources are listed explicitly so the host tests under test/ are not compiled into the firmware.
idf_component_register(SRCS "syslog.cpp" "syslog_format.cpp" "log_ring.cpp"
                       INCLUDE_DIRS "."
                       REQUIRES esp_http_server
                       PRIV_REQUIRES lwip esp_netif esp_timer heap jomjol_wlan)
