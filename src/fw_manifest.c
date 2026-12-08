#include "fw_manifest.h"

#include <stdio.h>
#include <string.h>

#include "app_status.h"
#include "config.h"
#include "http_client.h"
#include "pico/time.h"
#include "sec_log.h"
#include "sigcheck.h"
#include "util.h"

#define CACHE_MS 60000
#define FETCH_TIMEOUT_MS 15000

static char body[SIGNED_DOC_MAX];
static int body_len = -1;
static absolute_time_t fetched_at;
static json_doc_t top;
static bool unsigned_doc;  // cached copy failed the signature check

void fw_manifest_invalidate(void) {
    body_len = -1;
}

static fwm_status_t fetch(void) {
    if (body_len >= 0 && absolute_time_diff_us(fetched_at, get_absolute_time()) < CACHE_MS * 1000LL)
        return unsigned_doc ? FWM_UNSIGNED : FWM_OK;
    body_len = -1;
    char url[CFG_URL + 128];
    snprintf(url, sizeof(url), "%s%cb=%s&fw=%s&um980=%s", config.firmware_url,
             strchr(config.firmware_url, '?') ? '&' : '?', hardware_id(), FW_VERSION_STRING,
             app_status.um980_firmware[0] ? app_status.um980_firmware : "unknown");
    printf("\n=== Firmware manifest: %s ===\n", config.firmware_url);
    http_result_t res;
    int len = http_get_to_buffer(url, NULL, body, sizeof(body) - 1, &res, FETCH_TIMEOUT_MS);
    if (len < 0 || res.status != 200) {
        printf("Firmware manifest unavailable (HTTP %d)\n", res.status);
        return FWM_UNAVAILABLE;
    }
    body[len] = '\0';
    if (!json_parse(&top, body, (size_t)len)) {
        printf("Firmware manifest: invalid JSON\n");
        return FWM_INVALID;
    }
    // Cached either way: a refused manifest is refused for both chips
    // without downloading it twice.
    body_len = len;
    fetched_at = get_absolute_time();
    sig_result_t sr = sig_check_json(body, (size_t)len, &top, SIG_FOR_MANIFEST);
    unsigned_doc = sr == SIG_MISSING || sr == SIG_BAD;
    if (unsigned_doc) {
        sec_event(SEC_SIGNATURE, "firmware manifest: %s", sig_result_name(sr));
        return FWM_UNSIGNED;
    }
    return FWM_OK;
}

fwm_status_t fw_manifest_section(const char *name, json_doc_t *section) {
    if (!config.firmware_url[0]) return FWM_DISABLED;
    fwm_status_t st = fetch();
    if (st != FWM_OK) return st;
    int t = json_find(&top, name);
    if (t < 0 || json_is_null(&top, t)) return FWM_ABSENT;
    if (top.tok[t].type != JSMN_OBJECT) return FWM_INVALID;
    const char *start = body + top.tok[t].start;
    if (!json_parse(section, start, (size_t)(top.tok[t].end - top.tok[t].start))) return FWM_INVALID;
    return FWM_OK;
}
