// Security-relevant events: rejected documents and images, TLS failures,
// rollbacks, refused web requests. Kept in RAM (the last SEC_LOG_SIZE events
// plus a counter per type), printed on the console, shown in /status.json and
// counted in telemetry. Core 0 only.
#pragma once

#include <stdint.h>

typedef enum {
    SEC_SIGNATURE,      // config.json or manifest: missing or bad signature
    SEC_CONFIG,         // signed config refused (other station, replayed), or the
                        // caster refused its new NTRIP settings
    SEC_TLS,            // server certificate rejected
    SEC_HTTP_FALLBACK,  // config fetched over plain HTTP after HTTPS failed
    SEC_IMAGE,          // downloaded image doesn't match the signed manifest
    SEC_ROLLBACK,       // firmware update rolled back
    SEC_WEB,            // web request refused: cross-site or rate-limited
    SEC_NTYPES
} sec_type_t;

#define SEC_LOG_SIZE 16

typedef struct {
    sec_type_t type;
    uint32_t uptime_s;
    char utc[28];     // ISO 8601, "" before GNSS time
    char detail[48];
    uint32_t repeat;  // identical events folded into this one (time = latest)
} sec_event_t;

void sec_event(sec_type_t type, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
const char *sec_type_name(sec_type_t type);
uint32_t sec_count(sec_type_t type);
// i = 0 is the newest event. NULL past the last one.
const sec_event_t *sec_get(unsigned i);
