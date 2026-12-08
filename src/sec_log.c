#include "sec_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "utc.h"
#include "util.h"

static sec_event_t ring[SEC_LOG_SIZE];
static unsigned head, used;  // head: next slot to write
static uint32_t counts[SEC_NTYPES];

static const char *const names[SEC_NTYPES] = {
    [SEC_SIGNATURE] = "signature",
    [SEC_CONFIG] = "config",
    [SEC_TLS] = "tls",
    [SEC_HTTP_FALLBACK] = "http_fallback",
    [SEC_IMAGE] = "image",
    [SEC_ROLLBACK] = "rollback",
    [SEC_WEB] = "web",
};

void sec_event(sec_type_t type, const char *fmt, ...) {
    if (type >= SEC_NTYPES) return;
    char detail[sizeof(ring[0].detail)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    counts[type]++;
    printf("[SECURITY] %s: %s\n", names[type], detail);
    // A repeat of the newest event updates it in place, so a burst (a page
    // hammering the update button) can't push older events out.
    sec_event_t *e = used ? &ring[(head + SEC_LOG_SIZE - 1) % SEC_LOG_SIZE] : NULL;
    if (e && e->type == type && strcmp(e->detail, detail) == 0) {
        e->repeat++;
    } else {
        e = &ring[head];
        head = (head + 1) % SEC_LOG_SIZE;
        if (used < SEC_LOG_SIZE) used++;
        e->type = type;
        e->repeat = 0;
        memcpy(e->detail, detail, sizeof(detail));
    }
    e->uptime_s = uptime_s();
    utc_now_iso(e->utc, sizeof(e->utc));
    if (e->utc[0] == '-') e->utc[0] = '\0';
}

const char *sec_type_name(sec_type_t type) {
    return type < SEC_NTYPES ? names[type] : "?";
}

uint32_t sec_count(sec_type_t type) {
    return type < SEC_NTYPES ? counts[type] : 0;
}

const sec_event_t *sec_get(unsigned i) {
    if (i >= used) return NULL;
    return &ring[(head + SEC_LOG_SIZE - 1 - i) % SEC_LOG_SIZE];
}
