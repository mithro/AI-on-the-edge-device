#pragma once

/* Settings of the remote syslog sender (config.ini section [Syslog]).
 * Plain C so it can be shared by the firmware and the host tests. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SYSLOG_HOST_MAX 64          /* bytes including the terminating NUL */
#define SYSLOG_DEFAULT_PORT 514
#define SYSLOG_DEFAULT_LEVEL 3      /* INFO, same scale as [Debug] LogLevel */
#define SYSLOG_DEFAULT_FACILITY 16  /* local0 */
#define SYSLOG_MAX_PACKET 1024      /* bytes on the wire, header included */

typedef enum {
    SYSLOG_FORMAT_RFC3164 = 0,
    SYSLOG_FORMAT_RFC5424 = 1,
} syslog_format_t;

typedef struct {
    bool enabled;
    char host[SYSLOG_HOST_MAX];  /* name or dotted IPv4 address */
    uint16_t port;
    uint8_t level;               /* 1=error 2=warning 3=info 4=debug (esp_log_level_t values) */
    uint8_t format;              /* syslog_format_t */
    uint8_t facility;            /* 16..23 = local0..local7 */
} syslog_config_t;

typedef enum {
    SYSLOG_CFG_OK = 0,
    SYSLOG_CFG_UNKNOWN_KEY = 1,
    SYSLOG_CFG_INVALID = 2,      /* value rejected, field left unchanged */
} syslog_cfg_result_t;

void syslog_config_defaults(syslog_config_t *cfg);

/* Apply one key/value pair from the [Syslog] section. Keys are case-insensitive:
 * Enabled, Host, Port, Level, Format, Facility. On SYSLOG_CFG_INVALID a short reason is put
 * in err (if err != NULL). */
syslog_cfg_result_t syslog_config_set(syslog_config_t *cfg, const char *key, const char *value,
                                      char *err, size_t errlen);

#ifdef __cplusplus
}
#endif
