// RTK base station firmware for the W5500-EVB-Pico2 + UM980.
// C port of uPyRTKBase (base.py): same boot sequence, LED codes, status
// page and telemetry, plus A/B OTA updates.
//
// Order of operations:
//  1. Load local config (determines DHCP vs static)
//  2. Bring up the W5500, accept the trial image (OTA stage 1)
//  3. Initialize Ethernet, download remote config
//  4. Initialize UM980
//  5. Initialize IMU (LSM6DSV16X) and environment sensor (SHT40)
//  6. Launch NTRIP on core 1 (COM2 -> caster)
//  7. Main loop: IMU check, AGC check, periodic telemetry + summary, OTA,
//     status page on port 80, BTN_USER hold > 3 s = reboot; still held
//     5 s into the next boot = factory reset

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "app_status.h"
#include "board.h"
#include "config.h"
#include "cpu_load.h"
#include "flash_store.h"
#include "mcu_temp.h"
#include "gnss_io.h"
#include "gnss_logic.h"
#include "gnss_watchdog.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/watchdog.h"
#include "http_client.h"
#include "http_server.h"
#include "idle.h"
#include "led.h"
#include "lsm6dsv.h"
#include "net.h"
#include "ntp_server.h"
#include "ntrip.h"
#include "ota.h"
#include "pico/stdlib.h"
#include "sec_log.h"
#include "sht4x.h"
#include "stack_mon.h"
#include "um980.h"
#include "um980_fw.h"
#include "utc.h"
#include "util.h"
#include "wdt.h"

#define REBOOT_HOLD_MS     3000
#define RESET_HOLD_MS      5000
#define SAMPLE_PERIOD_MS   60000
#define SUMMARY_PERIOD_MS  300000
#define UM980_RETRY_MS     60000
#define NET_RETRY_MS       30000
#define NET_LINK_TIMEOUT_S 120
#define HINT_MIN_SPACING_MS 60000  // config downloads triggered by telemetry replies
#define CLAIM_POLL_MS      300000  // config downloads while waiting to be claimed
#define BUF_SAMPLES        5

// --- Button (non-blocking): hold > 3 s to reboot ---------------------------

static bool btn_held;
static absolute_time_t btn_pressed_at;

static void check_button(void) {
    if (gpio_get(BTN_USER_PIN)) {
        if (!btn_held) {
            btn_held = true;
            btn_pressed_at = get_absolute_time();
            printf("Button held...\n");
            return;
        }
        int64_t held_ms = absolute_time_diff_us(btn_pressed_at, get_absolute_time()) / 1000;
        led_both((held_ms / 200) % 2 == 0 ? COLOR_WHITE : COLOR_OFF);
        if (held_ms >= REBOOT_HOLD_MS) {
            printf("Button held >3s — rebooting...\n");
            led_both(COLOR_WHITE);
            sleep_ms(300);
            led_off();
            ntrip_stop();
            watchdog_reboot(0, 0, 10);
            for (;;) tight_loop_contents();
        }
    } else if (btn_held) {
        printf("Button released after %lldms — ignoring\n",
               absolute_time_diff_us(btn_pressed_at, get_absolute_time()) / 1000);
        btn_held = false;
        status_restore_leds();
    }
}

// --- Factory reset: the button still held at boot ----------------------------
//
// Holding the button reboots the station after 3 s (check_button). Keeping
// it held through the reboot for RESET_HOLD_MS more erases the stored
// configuration (caster credentials, network settings, the last config's
// "issued") and reboots: the station then starts from the built-in defaults
// and downloads its config like a new unit. Firmware and update records stay.
static void check_factory_reset(void) {
    if (!gpio_get(BTN_USER_PIN)) return;
    printf("Button held at boot: keep holding %d s for a factory reset\n", RESET_HOLD_MS / 1000);
    absolute_time_t start = get_absolute_time();
    while (gpio_get(BTN_USER_PIN)) {
        int64_t held_ms = absolute_time_diff_us(start, get_absolute_time()) / 1000;
        if (held_ms >= RESET_HOLD_MS) {
            led_both(COLOR_RED);
            printf("Factory reset: erasing the stored configuration\n");
            bool ok = blob_erase(BLOB_CONFIG);
            printf(ok ? "✓ Configuration erased, rebooting\n" : "✗ Erase failed, rebooting\n");
            while (gpio_get(BTN_USER_PIN)) sleep_ms(10);  // reboot on release
            led_off();
            watchdog_reboot(0, 0, 10);
            for (;;) tight_loop_contents();
        }
        led_both((held_ms / 100) % 2 == 0 ? COLOR_RED : COLOR_OFF);
        sleep_ms(10);
    }
    printf("Button released: no factory reset\n");
    status_restore_leds();
}

// Background work while core 0 is busy elsewhere.
static bool background_net;

static void background(void) {
    cpu_load_tick();
    check_button();
    if (background_net) {
        net_poll();
        http_server_poll();
        ntp_server_poll();
    }
}

// --- Telemetry (fire-and-forget) --------------------------------------------

static int json_opt(char *buf, size_t size, size_t pos, const char *key, opt_float_t v, int decimals) {
    if (pos >= size) return (int)size;
    int n = v.valid ? snprintf(buf + pos, size - pos, ",\"%s\":%.*f", key, decimals, (double)v.value)
                    : snprintf(buf + pos, size - pos, ",\"%s\":null", key);
    return (int)pos + (n > 0 ? n : 0);
}

static void send_telemetry(opt_float_t temp, opt_float_t hum, opt_float_t l1, opt_float_t l2, opt_float_t l5) {
    if (!config.telemetry_url[0]) return;
    char body[768];
    int pos = snprintf(body, sizeof(body), "{\"hw\":\"%s\",\"fw\":\"%s\"", hardware_id(), FW_VERSION_STRING);
    pos = json_opt(body, sizeof(body), (size_t)pos, "rms_max_delta", app_status.rms_max_delta, 4);
    pos = json_opt(body, sizeof(body), (size_t)pos, "pitch_delta", app_status.pitch_delta, 4);
    pos = json_opt(body, sizeof(body), (size_t)pos, "roll_delta", app_status.roll_delta, 4);
    pos = json_opt(body, sizeof(body), (size_t)pos, "temperature", temp, 2);
    pos = json_opt(body, sizeof(body), (size_t)pos, "humidity", hum, 2);
    pos = json_opt(body, sizeof(body), (size_t)pos, "agc_l1", l1, 1);
    pos = json_opt(body, sizeof(body), (size_t)pos, "agc_l2", l2, 1);
    pos = json_opt(body, sizeof(body), (size_t)pos, "agc_l5", l5, 1);
    char ts[32];
    utc_now_iso(ts, sizeof(ts));
    if ((size_t)pos < sizeof(body))
        pos += snprintf(body + pos, sizeof(body) - (size_t)pos,
                        ",\"ts\":%s%s%s,\"pps\":%s,\"rtk_stat\":%d,\"um980_fw\":\"%s\",\"gnss_resets\":%lu",
                        ts[0] == '-' ? "" : "\"", ts[0] == '-' ? "null" : ts, ts[0] == '-' ? "" : "\"",
                        pps_fresh() ? "true" : "false", gnss_rtk_stat(), app_status.um980_firmware,
                        (unsigned long)gnss_watchdog_resets());
    // The station's address on its LAN: the claim page (same public IP) opens
    // the dashboard there to read the claim code.
    net_info_t ni;
    net_get_info(&ni);
    if ((size_t)pos < sizeof(body))
        pos += snprintf(body + pos, sizeof(body) - (size_t)pos, ",\"lan_ip\":\"%u.%u.%u.%u\"", ni.ip[0], ni.ip[1],
                        ni.ip[2], ni.ip[3]);
    // The reference point broadcast (self-surveyed or known), and signs that
    // the station moved.
    if (app_status.arp_valid && (size_t)pos < sizeof(body))
        pos += snprintf(body + pos, sizeof(body) - (size_t)pos, ",\"arp\":{\"lat\":%.9f,\"lon\":%.9f,\"h\":%.4f}",
                        app_status.arp_lat, app_status.arp_lon, app_status.arp_h);
    if (app_status.move[0] && (size_t)pos < sizeof(body)) {
        if (app_status.move_boot_m > 0)
            pos += snprintf(body + pos, sizeof(body) - (size_t)pos, ",\"move\":{\"boot_m\":%.1f}",
                            (double)app_status.move_boot_m);
        else
            pos += snprintf(body + pos, sizeof(body) - (size_t)pos, ",\"move\":{\"tilt_deg\":%.2f}",
                            (double)app_status.move_tilt_deg);
    }
    // Security event counters (sec_log.h), only the non-zero ones.
    int nsec = 0;
    for (unsigned t = 0; t < SEC_NTYPES; t++) {
        uint32_t n = sec_count((sec_type_t)t);
        if (!n || (size_t)pos >= sizeof(body)) continue;
        pos += snprintf(body + pos, sizeof(body) - (size_t)pos, "%s\"%s\":%lu", nsec++ ? "," : ",\"sec\":{",
                        sec_type_name((sec_type_t)t), (unsigned long)n);
    }
    if ((size_t)pos + 3 >= sizeof(body)) return;
    if (nsec) body[pos++] = '}';
    body[pos++] = '}';
    body[pos] = '\0';
    http_result_t res;
    // The device key lets the server trust the report (and its reply).
    if (http_post_json(config.telemetry_url, config_device_key_header(config.telemetry_url), body, &res, 5000)) {
        printf("✓ Telemetry sent\n");
        // The server names its current config: a new one is fetched at once
        // instead of at the next scheduled check.
        config_hint(res.config_etag);
    }
}

// --- IMU min/max tracking over the 5-minute window --------------------------

typedef struct {
    bool valid;
    float min, max;
} range_t;

static void range_add(range_t *r, float v) {
    if (!r->valid) {
        r->valid = true;
        r->min = r->max = v;
    } else {
        if (v < r->min) r->min = v;
        if (v > r->max) r->max = v;
    }
}

static opt_float_t range_delta(const range_t *r) {
    return r->valid ? opt_some(r->max - r->min) : opt_none();
}

// Query the UM980 satellite list (dashboard counts and sky plot).
static void update_sats(void) {
    uint64_t tag_us;
    const char *r = um980_query_log("SATSINFOA", "#SATSINFOA", 2500, &tag_us);
    app_status.sats_valid = r && satsinfo_parse(r, &app_status.sats);
    if (app_status.sats_valid) printf("Satellites tracked: %u\n", app_status.sats.total);
}

// --- Network bring-up ---------------------------------------------------------

static bool network_up(void) {
    net_tcp_set_mss_limit(config.tcp_mss > 0 ? (uint16_t)config.tcp_mss : 0);
    bool ok = net_start(config.dhcp, config.ip, config.subnet, config.gateway, config.dns, NET_LINK_TIMEOUT_S);
    if (ok) {
        background_net = true;
        net_print_status();
    }
    return ok;
}

static void fetch_config(void) {
    printf("\n[STEP 3] Downloading Remote Configuration...\n");
    printf("Hardware ID: %s\n", hardware_id());
    if (config_download()) {
        printf("✓ Configuration downloaded\n");
        config_print();
        if (config.claim_code[0])
            printf("Station %s is not claimed yet: claim code %s, %s\n", config.station_name[0] ? config.station_name : "-",
                   config.claim_code, config.claim_url[0] ? config.claim_url : "");
        status_set_led1(COLOR_GREEN);
        ota_mark_healthy();
    } else {
        printf("⚠ Using local configuration\n");
        status_set_led1(COLOR_YELLOW);
        // A refused config (unsigned, ...) still proves that this image
        // reaches its config server: no reason to roll the update back.
        if (str_starts_with(config_source(), "refused")) ota_mark_healthy();
    }
}

static bool start_um980(void) {
    printf("\n[STEP 4] Initializing UM980 Sensor...\n");
    status_set_led2(COLOR_YELLOW);
    if (!um980_start(app_status.um980_model, sizeof(app_status.um980_model), app_status.um980_firmware,
                     sizeof(app_status.um980_firmware))) {
        printf("✗ Failed to initialize UM980\n");
        status_set_led2(COLOR_RED);
        return false;
    }
    printf("✓ UM980 ready: %s, FW: %s\n", app_status.um980_model, app_status.um980_firmware);
    status_set_led2(COLOR_CYAN);
    return true;
}

// NTRIP settings from the config; all empty if one is missing.
static bool ntrip_params_from_config(ntrip_params_t *p) {
    memset(p, 0, sizeof(*p));
    if (!config.ntrip_server[0] || !config.ntrip_mountpoint[0] || !config.ntrip_user[0] ||
        !config.ntrip_password[0])
        return false;
    str_copy(p->server, sizeof(p->server), config.ntrip_server);
    p->port = (uint16_t)config.ntrip_port;
    str_copy(p->mountpoint, sizeof(p->mountpoint), config.ntrip_mountpoint);
    str_copy(p->user, sizeof(p->user), config.ntrip_user);
    str_copy(p->password, sizeof(p->password), config.ntrip_password);
    return true;
}

// Core 1 always runs (it also keeps the status page listening, see
// http_server_rearm); it streams once `stream` is true and the NTRIP
// settings are complete.
static void start_ntrip(bool stream) {
    printf("\n[STEP 6] Starting NTRIP Caster Thread...\n");
    ntrip_params_t p;
    if (!ntrip_params_from_config(&p)) {
        if (stream) {
            printf("⚠ Missing NTRIP configuration — not streaming\n");
            printf("  Required: ntrip_server, ntrip_mountpoint, ntrip_user, ntrip_password\n");
        }
        stream = false;
    }
    if (!stream) memset(&p, 0, sizeof(p));
    if (ntrip_started()) ntrip_update(&p);
    else ntrip_start(&p);
    printf("✓ NTRIP thread on core 1%s\n", stream ? "" : " (not streaming)");
}

// --- Remote config changes, applied without a reboot ----------------------------

static void note_change(const char *what) {
    str_copy(app_status.config_change, sizeof(app_status.config_change), what);
    utc_now_iso(app_status.config_change_at, sizeof(app_status.config_change_at));
    if (app_status.config_change_at[0] == '-')
        snprintf(app_status.config_change_at, sizeof(app_status.config_change_at), "uptime %lu s",
                 (unsigned long)(to_ms_since_boot(get_absolute_time()) / 1000));
    printf("Config change applied live: %s\n", what);
}

static void append(char *buf, size_t size, const char *item) {
    size_t n = strlen(buf);
    snprintf(buf + n, size - n, "%s%s", n ? ", " : "", item);
}

// --- Broadcast reference point check -------------------------------------------

#define ARP_TOLERANCE_M   0.002
#define ARP_SETTLE_MS     35000  // 1005/1006 come every 30 s
#define ARP_MAX_FIXES     3      // corrections per position change

static absolute_time_t base_applied_at;
static int arp_fixes;

static void tilt_reset(void);

static void base_applied(void) {
    base_applied_at = get_absolute_time();
    arp_fixes = 0;
    tilt_reset();  // learn the attitude at the new position
}

// A known position the station uses (not overridden by the boot check).
static bool fixed_wanted(void) {
    return strcmp(config.base_mode, "fixed") == 0 && !um980_moved(NULL);
}

// --- Antenna moved? Tilt watch ----------------------------------------------------

// With a known position, the IMU attitude (pitch/roll, averaged per minute)
// learnt after the position was set must hold. A lasting change means the
// mount was knocked or shifted: 0.5 deg at the top of a 2 m mast is 1.7 cm.
// (Less would be within the accelerometer's drift with temperature.)
#define TILT_LEARN_MIN   5
#define TILT_LIMIT_DEG   0.5f
#define TILT_PERSIST_MIN 3

static struct {
    double sum_p, sum_r;   // this minute
    int n;
    double ref_p, ref_r;   // learnt reference
    int learnt;            // minutes in the reference (TILT_LEARN_MIN: done)
    int off;               // consecutive minutes beyond the limit
} tilt;

static bool telemetry_now;

static void tilt_reset(void) {
    tilt.learnt = 0;
    tilt.ref_p = tilt.ref_r = 0;
    tilt.off = 0;
}

static void tilt_sample(const imu_check_t *c) {
    if (!c->level_valid || c->vibrating) return;
    tilt.sum_p += c->pitch_deg;
    tilt.sum_r += c->roll_deg;
    tilt.n++;
}

static void tilt_minute(void) {
    int n = tilt.n;
    double p = n ? tilt.sum_p / n : 0, r = n ? tilt.sum_r / n : 0;
    tilt.sum_p = tilt.sum_r = 0;
    tilt.n = 0;
    if (!fixed_wanted()) {
        tilt_reset();
        return;
    }
    if (n < 10) return;  // vibrating most of the minute
    if (tilt.learnt < TILT_LEARN_MIN) {
        tilt.ref_p = (tilt.ref_p * tilt.learnt + p) / (tilt.learnt + 1);
        tilt.ref_r = (tilt.ref_r * tilt.learnt + r) / (tilt.learnt + 1);
        tilt.learnt++;
        return;
    }
    double d = sqrt((p - tilt.ref_p) * (p - tilt.ref_p) + (r - tilt.ref_r) * (r - tilt.ref_r));
    tilt.off = d > TILT_LIMIT_DEG ? tilt.off + 1 : 0;
    if (tilt.off == TILT_PERSIST_MIN) {
        app_status.move_tilt_deg = (float)d;
        snprintf(app_status.move, sizeof(app_status.move), "antenna tilt changed by %.2f deg", d);
        printf("⚠ Station moved? %s\n", app_status.move);
        telemetry_now = true;
    }
}

// Compare the reference point actually broadcast (decoded by core 1 from
// the RTCM it sends) with the configured known position, and correct the
// receiver's height conversion if needed. Also shows a self-surveyed
// position. Called once a minute.
static void check_reference_point(bool um980_ok) {
    static uint32_t seen;
    if (!um980_ok || gnss_fw_busy()) return;
    // A known position the receiver couldn't take yet (no solution at boot
    // to convert the height): try again.
    if (fixed_wanted() && !um980_undulation_known()) {
        if (um980_apply_live(CFG_CHG_BASE)) base_applied();
        return;
    }
    int64_t e[3];
    uint32_t n = ntrip_last_arp(e);
    if (!n || n == seen) return;
    seen = n;
    double lat, lon, h;
    ecef_to_geodetic(e[0] * 1e-4, e[1] * 1e-4, e[2] * 1e-4, &lat, &lon, &h);
    app_status.arp_valid = true;
    app_status.arp_lat = lat;
    app_status.arp_lon = lon;
    app_status.arp_h = h;
    if (!fixed_wanted()) {
        str_copy(app_status.arp_check, sizeof(app_status.arp_check), "self-surveyed");
        return;
    }
    if (absolute_time_diff_us(base_applied_at, get_absolute_time()) < ARP_SETTLE_MS * 1000LL) return;
    double dn = (lat - config.base_lat) * 111320.0;
    double de = (lon - config.base_lon) * 111320.0 * cos(config.base_lat * M_PI / 180);
    double dh = h - config.base_alt;
    double horiz = sqrt(dn * dn + de * de);
    if (horiz <= ARP_TOLERANCE_M && fabs(dh) <= ARP_TOLERANCE_M) {
        snprintf(app_status.arp_check, sizeof(app_status.arp_check), "matches config (%.1f mm)",
                 sqrt(horiz * horiz + dh * dh) * 1000);
        return;
    }
    snprintf(app_status.arp_check, sizeof(app_status.arp_check), "off by %.3f m horizontally, %.3f m vertically",
             horiz, dh);
    printf("⚠ Broadcast reference point %s\n", app_status.arp_check);
    if (arp_fixes >= ARP_MAX_FIXES) return;
    arp_fixes++;
    // Right place, wrong height: the receiver's geoid differs from the
    // estimate. Its actual undulation is what it added to the height it got.
    if (horiz <= 0.01) um980_set_undulation(h - um980_commanded_alt());
    if (um980_apply_live(CFG_CHG_BASE)) {
        base_applied_at = get_absolute_time();
        note_change("base height corrected from the broadcast position");
    }
}

// Apply what the last config downloads changed. UM980 changes that can't be
// made now (receiver down, being flashed, or it refused) are retried a
// minute later.
#define DEFER_RETRY_MS 60000

static void apply_config_changes(bool *um980_ok, bool net_ok) {
    static unsigned deferred;
    static absolute_time_t retry_at;
    static unsigned seen_fetches;
    unsigned ch = config_take_changes();
    if (deferred && time_reached(retry_at)) {
        ch |= deferred;
        deferred = 0;
    }
    char what[80] = "";

    if (ch & CFG_CHG_MSS) {
        net_tcp_set_mss_limit(config.tcp_mss > 0 ? (uint16_t)config.tcp_mss : 0);
        append(what, sizeof(what), "TCP MSS");
    }
    if (ch & CFG_CHG_NET) append(what, sizeof(what), "network (at next boot)");

    // NTRIP: switch, start or stop the stream. After a fall back to the
    // previous settings, each new config download retries the new ones.
    ntrip_params_t p;
    bool have = ntrip_params_from_config(&p);
    bool retry = ntrip_on_fallback() && config_fetch_count() != seen_fetches;
    seen_fetches = config_fetch_count();
    if ((ch & CFG_CHG_NTRIP) || retry) {
        if (!have || (net_ok && *um980_ok)) {
            ntrip_update(&p);
            append(what, sizeof(what), !have ? "NTRIP stopped" : retry ? "NTRIP settings retried" : "NTRIP settings");
        }
    }
    if (ntrip_take_reverted()) {
        sec_event(SEC_CONFIG, "caster refused new NTRIP settings, reverted");
        append(what, sizeof(what), "NTRIP back to previous settings");
    }

    unsigned gnss = ch & (CFG_CHG_SIGNAL | CFG_CHG_BASE | CFG_CHG_RTCM | CFG_CHG_SBAS);
    if (gnss && (!*um980_ok || gnss_fw_busy())) {
        deferred |= gnss;
        retry_at = make_timeout_time_ms(DEFER_RETRY_MS);
    } else if (gnss & CFG_CHG_SIGNAL) {
        // The signal group restarts the receiver: hold the stream meanwhile.
        ntrip_pause(5000);
        *um980_ok = start_um980();
        ntrip_resume();
        base_applied();
        append(what, sizeof(what), "signal group (receiver restarted)");
    } else if (gnss) {
        if (!um980_apply_live(gnss)) {
            deferred |= gnss;
            retry_at = make_timeout_time_ms(DEFER_RETRY_MS);
        } else {
            if (gnss & CFG_CHG_BASE) {
                base_applied();
                // A new position from the server answers a "moved" report.
                app_status.move[0] = '\0';
                app_status.move_boot_m = app_status.move_tilt_deg = 0;
            }
            if (gnss & CFG_CHG_BASE)
                append(what, sizeof(what),
                       strcmp(config.base_mode, "fixed") == 0 ? "base position (known)" : "base mode (self-survey)");
            if (gnss & CFG_CHG_RTCM) append(what, sizeof(what), "RTCM rate");
            if (gnss & CFG_CHG_SBAS) append(what, sizeof(what), "SBAS");
        }
    }
    if (what[0]) note_change(what);
}

static float avg(const float *v, int n) {
    float s = 0;
    for (int i = 0; i < n; i++) s += v[i];
    return s / (float)n;
}

// Average AGC samples, skipping -1 (unknown).
static opt_float_t avg_agc(const agc_values_t *buf, int n, int band) {
    float s = 0;
    int k = 0;
    for (int i = 0; i < n; i++) {
        int v = band == 0 ? buf[i].l1 : band == 1 ? buf[i].l2 : buf[i].l5;
        if (v != -1) {
            s += (float)v;
            k++;
        }
    }
    return k ? opt_some(s / (float)k) : opt_none();
}

static int app_main(void);

int main(void) {
    // Don't let the pad's default pull-down hold the UM980 in reset.
    gpio_disable_pulls(GNSS_RESET_PIN);
    stack_run(app_main);  // core 0 continues on a 16 KB stack
}

static int app_main(void) {
    // Don't let the pad's default pull-down hold the UM980 in reset.
    gpio_disable_pulls(GNSS_RESET_PIN);
    stdio_init_all();
    led_init();
    status_set_led1(COLOR_ORANGE);
    status_set_led2(COLOR_ORANGE);
    gpio_init(BTN_USER_PIN);
    gpio_set_dir(BTN_USER_PIN, GPIO_IN);
    gpio_disable_pulls(BTN_USER_PIN);  // external 10K pull-down
    check_factory_reset();
    idle_set_handler(background);
    sleep_ms(1500);  // let the USB console enumerate

    printf("============================================================\n");
    printf("RTK BASE STATION  firmware %s\n", FW_VERSION_STRING);
    printf("============================================================\n");
    if (wdt_caused_reboot()) printf("⚠ Previous reset was caused by the watchdog\n");

    ota_boot_init();

    printf("\n[STEP 1] Loading Local Configuration...\n");
    config_set_defaults();
    config_load_local();
    if (config_ensure_device_key()) config_save_local();

    i2c_init(SENSOR_I2C, SENSOR_I2C_HZ);
    gpio_set_function(SENSOR_I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(SENSOR_I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(SENSOR_I2C_SDA_PIN);
    gpio_pull_up(SENSOR_I2C_SCL_PIN);
    um980_uart_init();
    gnss_io_init();

    printf("\n[STEP 2] Initializing Ethernet...\n");
    bool w5500_ok = net_hw_init();
    // OTA stage 1: the image boots, reads its config and talks to the
    // W5500. Accept it now, well within the bootrom's ~16.7 s window.
    if (w5500_ok) ota_buy();
    if (!ota_buy_pending()) {
        wdt_start();
    } else {
        // Not feeding a watchdog lets the bootrom's TBYB timer expire and
        // boot the previous image.
        printf("✗ Trial image not accepted, the bootrom will roll back\n");
    }

    bool net_ok = w5500_ok && network_up();
    if (!net_ok) {
        printf("✗ Failed to initialize network\n");
        status_set_led1(COLOR_RED);
    } else {
        status_set_led1(COLOR_CYAN);
        fetch_config();
    }

    bool um980_ok = start_um980();
    base_applied();
    double moved_m;
    if (um980_moved(&moved_m)) {
        app_status.move_boot_m = (float)moved_m;
        snprintf(app_status.move, sizeof(app_status.move), "%.0f m from its known position at boot", moved_m);
        telemetry_now = true;
    }

    printf("\n[STEP 5] Initializing Sensors...\n");
    static lsm6dsv_t imu_dev = {
        .addr = 0x6B, .tilt_threshold_deg = 2.0f, .vibration_threshold_dps = 0.5f, .vibration_window_ms = 1000};
    lsm6dsv_t *imu = NULL;
    if (lsm6dsv_init(&imu_dev)) {
        imu = &imu_dev;
        printf("✓ LSM6DSV16X ready\n");
    } else {
        printf("⚠ LSM6DSV16X init failed\n");
    }
    float t, h;
    if (sht40_read(&t, &h)) {
        printf("✓ SHT40 ready: %.1fC  %.1f%%\n", (double)t, (double)h);
        // Shown on the status page straight away (the regular sampling starts after 60 s).
        app_status.temperature = opt_some(t);
        app_status.humidity = opt_some(h);
    }
    else printf("⚠ SHT40 read failed\n");

    start_ntrip(um980_ok && net_ok);

    gnss_watchdog_init();
    gnss_fw_init();
    ntp_server_init();
    if (um980_ok) {
        printf("\n[STEP 6b] UTC from PPS...\n");
        char iso[32];
        if (utc_sync()) {
            utc_now_iso(iso, sizeof(iso));
            printf("✓ UTC %s\n", iso);
        } else {
            printf("⚠ UTC not available yet (PPS: %s)\n", pps_fresh() ? "yes" : "no");
        }
    }

    printf("\n[STEP 7] HTTP status server on port 80\n");
    printf("\n[STEP 8] Main Loop Running...\n");
    printf("============================================================\n");
    printf("Base station is operational!\n");
    printf("============================================================\n");

    float temp_buf[BUF_SAMPLES], hum_buf[BUF_SAMPLES];
    int env_n = 0;
    agc_values_t agc_buf[BUF_SAMPLES];
    int agc_n = 0;
    range_t r_rms = {0}, r_pitch = {0}, r_roll = {0};

    absolute_time_t next_sample = make_timeout_time_ms(SAMPLE_PERIOD_MS);
    absolute_time_t next_summary = make_timeout_time_ms(SUMMARY_PERIOD_MS);
    absolute_time_t next_hw_retry = make_timeout_time_ms(net_ok ? UM980_RETRY_MS : NET_RETRY_MS);
    bool ntrip_was_connected = false;

    // First MCU temperature and satellite readings now rather than after the
    // first 60 s period, so the status page has them right after boot. (AGC
    // stays on the regular cycle: it drives LED2 and the GNSS watchdog.)
    app_status.mcu_temp = opt_some(mcu_temp_read());
    if (um980_ok) update_sats();
    // The receiver and the stream started with the config fetched at boot.
    config_take_changes();

    for (;;) {
        idle_poll();
        if (background_net) {
            net_poll();
            http_server_poll();
            ntp_server_poll();
        }

        // --- Recover from boot-time failures --------------------------------
        if ((!net_ok || !um980_ok) && time_reached(next_hw_retry)) {
            next_hw_retry = make_timeout_time_ms(net_ok ? UM980_RETRY_MS : NET_RETRY_MS);
            if (!net_ok && w5500_ok) {
                net_ok = network_up();
                if (net_ok) {
                    status_set_led1(COLOR_CYAN);
                    fetch_config();
                }
            }
            if (!um980_ok) um980_ok = start_um980();
            if (um980_ok && net_ok && !ntrip_active()) start_ntrip(true);
        }

        // --- No-PPS alarm on LED2 (blinking red) ------------------------------
        // After 60 s without PPS (no satellite lock) while the receiver is up;
        // cold starts lock well within that. Cleared as soon as PPS returns.
        {
            static absolute_time_t pps_lost_since;
            bool alarm = false;
            if (um980_ok && !gnss_fw_busy() && !pps_fresh()) {
                if (is_nil_time(pps_lost_since)) pps_lost_since = get_absolute_time();
                alarm = absolute_time_diff_us(pps_lost_since, get_absolute_time()) >= 60 * 1000000LL;
            } else {
                pps_lost_since = nil_time;
            }
            if (alarm != app_status.led2_blink) printf("%s No PPS alarm %s\n", alarm ? "⚠" : "✓", alarm ? "on" : "cleared");
            status_set_pps_alarm(alarm);
        }

        // --- LED1 follows the NTRIP connection --------------------------------
        if (!ntrip_active()) {
            ntrip_was_connected = false;  // stopped by a config change
        } else {
            bool connected = app_status.ntrip_connected;
            if (connected) {
                if (!ntrip_was_connected) status_set_led1(COLOR_GREEN);
                ota_mark_healthy();
            } else if (ntrip_was_connected) {
                printf("⚠ NTRIP disconnected, reconnecting...\n");
                status_set_led1(COLOR_ORANGE);
            } else if (ntrip_failures() >= 3 && app_status.led1 != COLOR_RED) {
                printf("✗ NTRIP reconnect failing\n");
                status_set_led1(COLOR_RED);
            }
            ntrip_was_connected = connected;
        }

        // --- IMU check -> LED2 ----------------------------------------------------
        if (imu) {
            imu_check_t c;
            if (lsm6dsv_check(imu, &c)) {
                range_add(&r_rms, c.rms_max_dps);
                if (c.level_valid) {
                    range_add(&r_pitch, c.pitch_deg);
                    range_add(&r_roll, c.roll_deg);
                }
                tilt_sample(&c);
                if (c.level_valid) {
                    app_status.pitch = opt_some(c.pitch_deg);
                    app_status.roll = opt_some(c.roll_deg);
                }
                app_status.vibrating = c.vibrating;
                app_status.level_valid = c.level_valid;
                app_status.level = c.level;
                app_status.rms_max_delta = range_delta(&r_rms);
                app_status.pitch_delta = range_delta(&r_pitch);
                app_status.roll_delta = range_delta(&r_roll);
                if (c.vibrating || (c.level_valid && !c.level)) {
                    status_set_led2(COLOR_PINK);
                    if (c.vibrating) printf("⚠ Vibration: rms=%.3f dps\n", (double)c.rms_max_dps);
                    else printf("⚠ Tilt: pitch=%.2f  roll=%.2f\n", (double)c.pitch_deg, (double)c.roll_deg);
                }
            } else {
                printf("✗ IMU check error\n");
            }
        } else {
            idle_sleep_ms(1000);
        }

        // --- Every 60 s: SHT40 + AGC -> LED2 --------------------------------------
        if (time_reached(next_sample)) {
            next_sample = make_timeout_time_ms(SAMPLE_PERIOD_MS);

            if (sht40_read(&t, &h)) {
                if (env_n == BUF_SAMPLES) {
                    memmove(temp_buf, temp_buf + 1, sizeof(float) * (BUF_SAMPLES - 1));
                    memmove(hum_buf, hum_buf + 1, sizeof(float) * (BUF_SAMPLES - 1));
                    env_n--;
                }
                temp_buf[env_n] = t;
                hum_buf[env_n] = h;
                env_n++;
                app_status.temperature = opt_some(t);
                app_status.humidity = opt_some(h);
            } else {
                printf("⚠ SHT40 sample error\n");
            }

            agc_values_t agc;
            bool agc_ok = um980_ok && um980_get_agc(&agc);
            if (agc_ok) {
                if (agc_n == BUF_SAMPLES) {
                    memmove(agc_buf, agc_buf + 1, sizeof(agc_values_t) * (BUF_SAMPLES - 1));
                    agc_n--;
                }
                agc_buf[agc_n++] = agc;
                app_status.agc_l1 = opt_some((float)agc.l1);
                app_status.agc_l2 = opt_some((float)agc.l2);
                app_status.agc_l5 = opt_some((float)agc.l5);

                printf("\n=== AGC Status ===\n");
                const int vals[3] = {agc.l1, agc.l2, agc.l5};
                const char *names[3] = {"L1", "L2", "L5"};
                bool bad = false;
                for (int i = 0; i < 3; i++) {
                    agc_state_t s = um980_agc_state(vals[i]);
                    printf("%s: %s (value: %d)\n", names[i],
                           s == AGC_GOOD ? "good" : s == AGC_BAD ? "bad" : "unknown", vals[i]);
                    bad |= s == AGC_BAD;
                }
                // Don't override an IMU alarm seen during this window.
                bool antenna_ok = !imu || !((r_rms.valid && r_rms.max > 0.5f) || !r_pitch.valid);
                if (bad) {
                    printf("⚠ Poor AGC\n");
                    if (antenna_ok) status_set_led2(COLOR_BLUE);
                } else {
                    printf("✓ AGC status good\n");
                    if (antenna_ok) status_set_led2(COLOR_GREEN);
                }
            } else if (um980_ok) {
                printf("⚠ AGC sample error\n");
                status_set_led2(COLOR_RED);
            }

            // Satellites in view (dashboard sky plot), MCU temperature.
            if (um980_ok) update_sats();
            check_reference_point(um980_ok);
            tilt_minute();
            app_status.mcu_temp = opt_some(mcu_temp_read());

            // UTC label from PPS + RECTIMEA, then the GNSS watchdog.
            bool utc_ok = utc_sync();
            pps_info_t pps;
            pps_get(&pps);
            if (pps.dev_min_us <= pps.dev_max_us)
                printf("PPS: %lu edges, period dev %ld..%ld us, UTC %s\n", (unsigned long)pps.count,
                       (long)pps.dev_min_us, (long)pps.dev_max_us, utc_ok ? "synced" : "not synced");
            app_status.pps_dev_valid = pps.dev_min_us <= pps.dev_max_us;
            app_status.pps_dev_min_us = pps.dev_min_us;
            app_status.pps_dev_max_us = pps.dev_max_us;
            pps_reset_stats();
            bool com1_ok = utc_last_query_answered() || agc_ok;
            switch (gnss_watchdog_minute(com1_ok)) {
            case WDOG_RESET:
                gnss_reset_pulse(500);
                idle_sleep_ms(3000);
                um980_ok = start_um980();
                break;
            case WDOG_RECONFIGURE:
                um980_ok = start_um980();
                break;
            default:
                break;
            }
        }

        // --- Every 5 min: telemetry + summary ---------------------------------------
        // (at once when the station may have moved)
        if (time_reached(next_summary) || (telemetry_now && net_ok)) {
            telemetry_now = false;
            next_summary = make_timeout_time_ms(SUMMARY_PERIOD_MS);
            printf("\n=== 5 Minute Summary ===\n");
            net_print_status();

            opt_float_t avg_t = env_n ? opt_some(avg(temp_buf, env_n)) : opt_none();
            opt_float_t avg_h = env_n ? opt_some(avg(hum_buf, env_n)) : opt_none();
            if (avg_t.valid) printf("Temp: %.1fC  Humidity: %.1f%%\n", (double)avg_t.value, (double)avg_h.value);
            printf("NTRIP connected: %s  (%lu bytes total, %lu RTCM frames, %lu CRC errors)\n",
                   app_status.ntrip_connected ? "True" : "False", (unsigned long)app_status.ntrip_bytes_total,
                   (unsigned long)app_status.rtcm_frames, (unsigned long)app_status.rtcm_crc_errors);

            app_status.rms_max_delta = range_delta(&r_rms);
            app_status.pitch_delta = range_delta(&r_pitch);
            app_status.roll_delta = range_delta(&r_roll);
            if (net_ok) {
                send_telemetry(avg_t, avg_h, avg_agc(agc_buf, agc_n, 0), avg_agc(agc_buf, agc_n, 1),
                               avg_agc(agc_buf, agc_n, 2));
            }
            memset(&r_rms, 0, sizeof(r_rms));
            memset(&r_pitch, 0, sizeof(r_pitch));
            memset(&r_roll, 0, sizeof(r_roll));
        }

        ota_poll();
        gnss_fw_poll(&um980_ok);

        // --- New config: announced by the server, applied live -------------------
        {
            static absolute_time_t next_hint_fetch, next_claim_poll;
            if (net_ok && config_hint_pending() && time_reached(next_hint_fetch)) {
                next_hint_fetch = make_timeout_time_ms(HINT_MIN_SPACING_MS);
                printf("\nConfig server announced a new configuration\n");
                config_download();
            }
            // Waiting to be claimed: the caster settings arrive with the
            // config once someone claims the station, pick them up quickly.
            if (net_ok && config.claim_code[0]) {
                if (is_nil_time(next_claim_poll)) next_claim_poll = make_timeout_time_ms(CLAIM_POLL_MS);
                if (time_reached(next_claim_poll)) {
                    next_claim_poll = make_timeout_time_ms(CLAIM_POLL_MS);
                    printf("\nNot claimed yet: checking the config\n");
                    config_download();
                }
            }
        }
        apply_config_changes(&um980_ok, net_ok);
    }
    return 0;  // not reached
}
