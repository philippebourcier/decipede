#include "config.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "build_config.h"
#include "flash_store.h"
#include "pico/rand.h"
#include "http_client.h"
#include "idle.h"
#include "json_util.h"
#include "sec_log.h"
#include "sigcheck.h"
#include "util.h"

app_config_t config;

typedef enum { F_BOOL, F_INT, F_DOUBLE, F_STR } field_type_t;

typedef struct {
    const char *key;
    field_type_t type;
    size_t offset;
    size_t size;      // for strings
    bool secret;      // not printed
    bool remote_ok;   // may be set by the remote config
    unsigned group;   // CFG_CHG_* to apply when it changes, 0: read where used
} field_t;

#define FB(k, rem, g)      {#k, F_BOOL, offsetof(app_config_t, k), 0, false, rem, g}
#define FI(k, rem, g)      {#k, F_INT, offsetof(app_config_t, k), 0, false, rem, g}
#define FD(k, rem, g)      {#k, F_DOUBLE, offsetof(app_config_t, k), 0, false, rem, g}
#define FS(k, sec, rem, g) {#k, F_STR, offsetof(app_config_t, k), sizeof(((app_config_t *)0)->k), sec, rem, g}

static const field_t fields[] = {
    FB(dhcp, true, CFG_CHG_NET),
    FS(ip, false, true, CFG_CHG_NET),
    FS(subnet, false, true, CFG_CHG_NET),
    FS(gateway, false, true, CFG_CHG_NET),
    FS(dns, false, true, CFG_CHG_NET),
    FS(base_mode, false, true, CFG_CHG_BASE),
    FI(base_duration, true, CFG_CHG_BASE),
    FD(base_pdop, true, CFG_CHG_BASE),
    FD(base_lat, true, CFG_CHG_BASE),
    FD(base_lon, true, CFG_CHG_BASE),
    FD(base_alt, true, CFG_CHG_BASE),
    FI(signal_group, true, CFG_CHG_SIGNAL),
    FB(sbas_enabled, true, CFG_CHG_SBAS),
    FI(rtcm_interval, true, CFG_CHG_RTCM),
    FS(ntrip_server, false, true, CFG_CHG_NTRIP),
    FI(ntrip_port, true, CFG_CHG_NTRIP),
    FS(ntrip_mountpoint, false, true, CFG_CHG_NTRIP),
    FS(ntrip_user, false, true, CFG_CHG_NTRIP),
    FS(ntrip_password, true, true, CFG_CHG_NTRIP),
    // The config URL is provisioning-only: a bad remote value would cut the
    // device off from its config server for good.
    FS(config_url, false, false, 0),
    FS(telemetry_url, false, true, 0),
    FS(firmware_url, false, true, 0),
    FI(ota_interval_h, true, 0),
    FI(tcp_mss, true, CFG_CHG_MSS),
    FS(station_name, false, true, 0),
    FS(claim_code, false, true, 0),
    FS(claim_url, false, true, 0),
    FB(gnss_watchdog, true, 0),
    FS(maint_window, false, true, 0),
    FB(ntp_server, true, 0),
    FI(download_jitter_s, true, 0),
    FD(config_issued, false, 0),  // from the signed "issued"
    FS(device_key, true, false, 0),
};
#define NFIELDS (sizeof(fields) / sizeof(fields[0]))

void config_set_defaults(void) {
    memset(&config, 0, sizeof(config));
    config.dhcp = true;
    str_copy(config.base_mode, sizeof(config.base_mode), "time");
    config.base_duration = 60;
    config.base_pdop = 1;
    config.signal_group = 2;
    config.sbas_enabled = true;
    config.rtcm_interval = 1;
    // Caster, telemetry, OTA and UM980 firmware URLs: from config.json only.
    config.ntrip_port = 2101;  // NTRIP's standard port, if config.json gives none
    str_copy(config.config_url, sizeof(config.config_url), DEFAULT_CONFIG_URL);
    config.ota_interval_h = 6;
    config.gnss_watchdog = true;
    config.download_jitter_s = 3600;
}

static void *field_ptr(const field_t *f) {
    return (char *)&config + f->offset;
}

static void field_to_text(const field_t *f, char *out, size_t out_size) {
    void *p = field_ptr(f);
    switch (f->type) {
    case F_BOOL: snprintf(out, out_size, "%s", *(bool *)p ? "true" : "false"); break;
    case F_INT: snprintf(out, out_size, "%d", *(int *)p); break;
    case F_DOUBLE: snprintf(out, out_size, "%.10g", *(double *)p); break;
    case F_STR: snprintf(out, out_size, "%s", (char *)p); break;
    }
}

// Set field f from JSON token t. Returns 1 if changed, 0 if unchanged,
// -1 if the value has the wrong type.
static int field_set(const field_t *f, const json_doc_t *doc, int t) {
    void *p = field_ptr(f);
    switch (f->type) {
    case F_BOOL: {
        bool v;
        if (!json_tok_bool(doc, t, &v)) return -1;
        if (*(bool *)p == v) return 0;
        *(bool *)p = v;
        return 1;
    }
    case F_INT: {
        double v;
        if (!json_tok_double(doc, t, &v)) return -1;
        int iv = (int)lround(v);
        if (*(int *)p == iv) return 0;
        *(int *)p = iv;
        return 1;
    }
    case F_DOUBLE: {
        double v;
        if (!json_tok_double(doc, t, &v)) return -1;
        if (*(double *)p == v) return 0;
        *(double *)p = v;
        return 1;
    }
    case F_STR: {
        char tmp[CFG_URL];
        size_t raw_len = (size_t)(doc->tok[t].end - doc->tok[t].start);
        if (!json_is_null(doc, t) && raw_len >= sizeof(tmp)) {
            printf("  %s: value too long, ignored\n", f->key);
            return -1;
        }
        if (json_is_null(doc, t)) tmp[0] = '\0';
        else if (json_is_string(doc, t) || doc->tok[t].type == JSMN_PRIMITIVE) json_tok_str(doc, t, tmp, sizeof(tmp));
        else return -1;
        if (strlen(tmp) >= f->size) {
            printf("  %s: value too long (max %u), ignored\n", f->key, (unsigned)(f->size - 1));
            return -1;
        }
        if (strcmp((char *)p, tmp) == 0) return 0;
        str_copy((char *)p, f->size, tmp);
        return 1;
    }
    }
    return -1;
}

static const field_t *find_field(const json_doc_t *doc, int key_tok) {
    for (size_t i = 0; i < NFIELDS; i++) {
        if (json_tok_eq(doc, key_tok, fields[i].key)) return &fields[i];
    }
    return NULL;
}

static int serialize(char *out, size_t out_size) {
    size_t pos = 0;
    out[pos++] = '{';
    for (size_t i = 0; i < NFIELDS; i++) {
        const field_t *f = &fields[i];
        if (pos + 4 >= out_size) return -1;
        if (i) out[pos++] = ',';
        pos = json_append_string(out, pos, out_size, f->key);
        if (pos + 2 >= out_size) return -1;
        out[pos++] = ':';
        if (f->type == F_STR) {
            const char *s = field_ptr(f);
            if (!*s && f->offset != offsetof(app_config_t, base_mode)) {
                if (pos + 5 >= out_size) return -1;
                memcpy(out + pos, "null", 4);
                pos += 4;
            } else {
                pos = json_append_string(out, pos, out_size, s);
            }
        } else {
            char v[32];
            field_to_text(f, v, sizeof(v));
            size_t n = strlen(v);
            if (pos + n + 2 >= out_size) return -1;
            memcpy(out + pos, v, n);
            pos += n;
        }
        if (pos >= out_size) return -1;
    }
    if (pos + 2 >= out_size) return -1;
    out[pos++] = '}';
    out[pos] = '\0';
    return (int)pos;
}

bool config_load_local(void) {
    static char buf[BLOB_MAX + 1];
    int len = blob_load(BLOB_CONFIG, buf, BLOB_MAX);
    if (len < 0) {
        printf("No local config stored, using defaults\n");
        return false;
    }
    buf[len] = '\0';
    static json_doc_t doc;
    if (!json_parse(&doc, buf, (size_t)len)) {
        printf("ERROR loading local config: invalid JSON\n");
        return false;
    }
    int i = 0, k, v;
    while (json_next_member(&doc, &i, &k, &v)) {
        const field_t *f = find_field(&doc, k);
        if (f) field_set(f, &doc, v);
    }
    config.loaded = true;
    printf("✓ Local config loaded\n");
    return true;
}

bool config_save_local(void) {
    static char buf[BLOB_MAX];
    int len = serialize(buf, sizeof(buf));
    if (len < 0) {
        printf("ERROR saving config: too large\n");
        return false;
    }
    if (!blob_save(BLOB_CONFIG, buf, (size_t)len)) {
        printf("ERROR saving config: flash write failed\n");
        return false;
    }
    printf("✓ Config saved locally\n");
    return true;
}

static const char *config_src = "local";
static unsigned changes;      // CFG_CHG_* not yet taken by config_take_changes
static char etag[80];         // ETag of the config in use, "" until one is applied
static bool hint_pending;     // a telemetry reply announced another config
static unsigned fetches;      // successful downloads (applied or unchanged)

static void set_refused(const char *why) {
    static char buf[40];
    snprintf(buf, sizeof(buf), "refused: %s", why);
    config_src = buf;
}

bool config_apply_remote(const char *json, int len) {
    static json_doc_t doc;
    if (!json_parse(&doc, json, (size_t)len)) {
        printf("ERROR: remote config is not a JSON object\n");
        return false;
    }
    sig_result_t sr = sig_check_json(json, (size_t)len, &doc, SIG_FOR_CONFIG);
    if (sr == SIG_MISSING || sr == SIG_BAD) {
        sec_event(SEC_SIGNATURE, "config.json: %s", sig_result_name(sr));
        set_refused(sig_result_name(sr));
        return false;
    }
    // Signed metadata: the station it is for, and when it was signed.
    int t = json_find(&doc, "hw");
    if (t >= 0) {
        char hw[40];
        json_tok_str(&doc, t, hw, sizeof(hw));
        if (strcasecmp(hw, hardware_id()) != 0) {
            sec_event(SEC_CONFIG, "config.json is for station %.16s", hw);
            set_refused("other station");
            return false;
        }
    }
    double issued = 0;
    if ((t = json_find(&doc, "issued")) >= 0 && !json_tok_double(&doc, t, &issued)) issued = 0;
    if (issued < config.config_issued) {
        sec_event(SEC_CONFIG, "config.json older than the stored one");
        set_refused("older than stored");
        return false;
    }
    int members = 0, i = 0, k, v;
    bool changed = issued != config.config_issued;
    config.config_issued = issued;
    while (json_next_member(&doc, &i, &k, &v)) {
        if (json_tok_eq(&doc, k, "sig") || json_tok_eq(&doc, k, "sig_pq") || json_tok_eq(&doc, k, "hw") ||
            json_tok_eq(&doc, k, "issued"))
            continue;
        members++;
        char key[32];
        json_tok_str(&doc, k, key, sizeof(key));
        const field_t *f = find_field(&doc, k);
        if (!f) {
            printf("  %s: unknown key, ignored\n", key);
            continue;
        }
        if (!f->remote_ok) {
            printf("  %s: not settable remotely, ignored\n", key);
            continue;
        }
        char old[CFG_URL];
        field_to_text(f, old, sizeof(old));
        int rc = field_set(f, &doc, v);
        if (rc < 0) {
            printf("  %s: invalid value, ignored\n", key);
        } else if (rc == 0) {
            printf("  %s: unchanged\n", key);
        } else {
            changed = true;
            changes |= f->group;
            char now[CFG_URL];
            field_to_text(f, now, sizeof(now));
            if (f->secret) printf("  %s: changed\n", key);
            else printf("  %s: %s -> %s\n", key, old, now);
        }
    }
    printf("Received config: %d settings\n", members);
    config.loaded = true;
    if (changed) {
        config_save_local();
        printf("✓ Configuration loaded and saved\n");
    } else {
        printf("✓ Configuration loaded, no changes (flash write skipped)\n");
    }
    return true;
}

#define CONFIG_TLS_ATTEMPTS 3
#define CONFIG_RETRY_DELAY_MS 2000

// ETags compare without the weak prefix and the quotes: a proxy may weaken
// the one it passes on.
static const char *etag_core(const char *e, size_t *n) {
    if (e[0] == 'W' && e[1] == '/') e += 2;
    size_t len = strlen(e);
    if (len >= 2 && e[0] == '"' && e[len - 1] == '"') {
        e++;
        len -= 2;
    }
    *n = len;
    return e;
}

bool config_etag_matches(const char *other) {
    size_t a, b;
    const char *x = etag_core(etag, &a), *y = etag_core(other, &b);
    return a && a == b && memcmp(x, y, a) == 0;
}

bool config_ensure_device_key(void) {
    if (strlen(config.device_key) == 64) return false;
    uint8_t key[32];
    for (int i = 0; i < 32; i += 8) {
        uint64_t r = get_rand_64();  // RP2350 TRNG, mixed with the ring oscillator
        memcpy(key + i, &r, 8);
    }
    hex_encode(key, sizeof(key), config.device_key);
    memset(key, 0, sizeof(key));
    printf("✓ Device key created\n");
    return true;
}

const char *config_device_key_header(const char *url) {
    static char h[96];
    // Never in clear text: whoever reads it can pass for this station.
    if (!config.device_key[0] || !str_starts_with(url, "https://")) return "";
    snprintf(h, sizeof(h), "X-Device-Key: %s\r\n", config.device_key);
    return h;
}

// Headers of a config request to url: the device key (https:// only), and
// the ETag of the config in use.
static void request_headers(char *out, size_t size, const char *url) {
    snprintf(out, size, "%s", config_device_key_header(url));
    if (etag[0]) {
        size_t n = strlen(out);
        snprintf(out + n, size - n, "If-None-Match: %s\r\n", etag);
    }
}

bool config_download(void) {
    static char body[SIGNED_DOC_MAX];
    char url[CFG_URL + 48];
    char headers[sizeof(etag) + 128];

    printf("\n=== Downloading Configuration ===\n");
    printf("Hardware ID: %s\n", hardware_id());
    if (!config.config_url[0]) {
        printf("ERROR: no config_url configured\n");
        return false;
    }
    // fw: lets the server keep serving unsigned, small configs to stations
    // older than 1.9.0 (their buffer can't hold the signatures).
    snprintf(url, sizeof(url), "%s?b=%s&fw=%s", config.config_url, hardware_id(), FW_VERSION_STRING);
    // Unchanged config: the server answers 304, no download and no signature
    // check. Only once a config was applied since boot, so a boot always
    // checks the full file.
    request_headers(headers, sizeof(headers), url);
    hint_pending = false;

    // https:// is tried CONFIG_TLS_ATTEMPTS times. If none of them got an HTTP
    // response (TLS broken: certificate chain the firmware can't verify,
    // server misconfiguration, ...), the same URL is fetched over plain http://
    // so that the config, and through it the OTA URLs, can still reach a
    // device whose TLS trust store has gone stale. HTTPS is tried first again
    // on every download.
    bool tls = str_starts_with(url, "https://");
    http_result_t res = {0};
    int len = -1;
    for (int i = 0; i < (tls ? CONFIG_TLS_ATTEMPTS : 1); i++) {
        if (i) {
            printf("Retrying config download (%d/%d)\n", i + 1, CONFIG_TLS_ATTEMPTS);
            idle_sleep_ms(CONFIG_RETRY_DELAY_MS);
        }
        len = http_get_to_buffer(url, headers, body, sizeof(body) - 1, &res, 10000);
        if (len >= 0 || res.status) break;  // an HTTP response: TLS itself works
    }
    const char *source = tls ? "https" : "http";
    if (len < 0 && !res.status && tls) {
        char plain[sizeof(url)];
        snprintf(plain, sizeof(plain), "http://%s", url + 8);
        printf("WARNING: config over HTTPS failed %d times, falling back to %s\n", CONFIG_TLS_ATTEMPTS, plain);
        sec_event(SEC_HTTP_FALLBACK, "config over HTTPS failed, trying HTTP");
        request_headers(headers, sizeof(headers), plain);  // without the device key
        len = http_get_to_buffer(plain, headers, body, sizeof(body) - 1, &res, 10000);
        source = "http (HTTPS failed)";
    }
    if (len < 0) {
        printf("ERROR downloading config\n");
        return false;
    }
    if (res.status == 304 && etag[0]) {
        printf("✓ HTTP 304: configuration unchanged\n");
        fetches++;
        return true;
    }
    if (res.status != 200) {
        printf("ERROR: HTTP %d\n", res.status);
        return false;
    }
    printf("✓ HTTP 200 OK\n");
    body[len] = '\0';
    if (!config_apply_remote(body, len)) {
        etag[0] = '\0';
        return false;
    }
    config_src = source;
    str_copy(etag, sizeof(etag), res.etag);
    fetches++;
    return true;
}

void config_hint(const char *server_etag) {
    if (server_etag[0] && !config_etag_matches(server_etag)) hint_pending = true;
}

bool config_hint_pending(void) {
    return hint_pending;
}

unsigned config_fetch_count(void) {
    return fetches;
}

unsigned config_take_changes(void) {
    unsigned c = changes;
    changes = 0;
    return c;
}

const char *config_source(void) {
    return config_src;
}

void config_print(void) {
    printf("\n=== Current Configuration ===\n");
    for (size_t i = 0; i < NFIELDS; i++) {
        char v[CFG_URL];
        if (fields[i].secret && *(char *)field_ptr(&fields[i])) str_copy(v, sizeof(v), "********");
        else field_to_text(&fields[i], v, sizeof(v));
        printf("  %s: %s\n", fields[i].key, v[0] ? v : "None");
    }
}
