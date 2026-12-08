#include "ntrip.h"

#include <stdio.h>
#include <string.h>

#include "app_status.h"
#include "net.h"
#include "hardware/sync.h"
#include "pico/critical_section.h"
#include "pico/flash.h"
#include "pico/multicore.h"
#include "pico/time.h"
#include "rtcm.h"
#include "socket.h"
#include "wiz.h"
#include "http_server.h"
#include "um980.h"
#include "util.h"
#include "idle.h"
#include "wdt.h"

#define RETRY_DELAY_MS      7000
#define RETRY_DELAY_409_MS  60000
#define CONNECT_TIMEOUT_MS  10000
#define RESPONSE_TIMEOUT_MS 5000
// Reconnect when queued data gets no TCP ACK for this long (a dead path).
// The W5500's own retransmission timeout is ~31.8 s.
#define ACK_STALL_MS        10000
#define SUMMARY_PERIOD_MS   300000
// New settings: switch at the next RTCM frame boundary, or after this long.
#define SWITCH_WAIT_MS      2000
// Refusals of new settings before going back to the ones that last worked.
#define REVERT_AFTER        3

static ntrip_params_t params;  // core 1's copy; an empty server: not streaming
static volatile bool started;
static volatile bool stop_requested;
static volatile bool pause_requested;
static volatile bool paused_ack;
static volatile uint32_t failures;
static rtcm_parser_t parser;

// Settings handed from core 0 to core 1 (ntrip_update).
static critical_section_t handoff;
static ntrip_params_t requested;     // core 0: the settings last asked for
static ntrip_params_t next_params;   // under handoff
static volatile uint32_t next_seq, taken_seq;
// Core 1: the settings of the last session the caster accepted.
static ntrip_params_t last_good;
static bool have_last_good;
static uint32_t refusals;
static volatile bool on_fallback;    // running last_good instead of requested
// Last broadcast reference point, for core 0 (seqlock: odd while writing).
static volatile uint32_t arp_seq;
static volatile int64_t arp_pub[3];
static uint32_t arp_published;
static volatile bool reverted_flag;  // for ntrip_take_reverted()

typedef enum { CONNECT_OK, CONNECT_RETRY_409, CONNECT_REFUSED, CONNECT_FAIL } connect_result_t;

static bool settings_pending(void) {
    return next_seq != taken_seq;
}

static bool halted(void) {
    return stop_requested || pause_requested || settings_pending();
}

static bool same_params(const ntrip_params_t *a, const ntrip_params_t *b) {
    return a->port == b->port && !strcmp(a->server, b->server) && !strcmp(a->mountpoint, b->mountpoint) &&
           !strcmp(a->user, b->user) && !strcmp(a->password, b->password);
}

// Core 1: adopt the settings core 0 handed over, if any.
static void take_params(void) {
    if (!settings_pending()) return;
    critical_section_enter_blocking(&handoff);
    params = next_params;
    taken_seq = next_seq;
    critical_section_exit(&handoff);
    refusals = 0;
    on_fallback = false;
    if (params.server[0]) printf("NTRIP: new settings, mountpoint %s on %s\n", params.mountpoint, params.server);
    else printf("NTRIP: no settings, streaming stopped\n");
}

// Core 1's regular chores wherever it waits or loops: the watchdog
// heartbeat, and keeping the status page listening while core 0 is busy
// (http_server_rearm, at most every 10 ms).
static void tick(void) {
    static uint64_t last_us;
    wdt_core1_heartbeat();
    uint64_t now = time_us_64();
    if (now - last_us >= 10000) {
        last_us = now;
        http_server_rearm();
    }
}

// Sleep in 10 ms slices doing tick(); stop early if halted.
static void beat_sleep_ms(uint32_t ms) {
    while (ms) {
        uint32_t step = ms > 10 ? 10 : ms;
        tick();
        sleep_ms(step);
        ms -= step;
        if (halted()) return;
    }
}

// Same, whatever the state (paused, stopped, no settings).
static void idle_ms(uint32_t ms) {
    for (; ms >= 10; ms -= 10) {
        tick();
        sleep_ms(10);
    }
}

static void close_socket(void) {
    if (getSn_SR(SOCK_NTRIP) == SOCK_ESTABLISHED) wz_disconnect(SOCK_NTRIP);
    wz_close(SOCK_NTRIP);
    app_status.ntrip_connected = false;
}

static bool expired(absolute_time_t t) {
    return absolute_time_diff_us(get_absolute_time(), t) <= 0;
}

static connect_result_t connect_caster(void) {
    close_socket();
    printf("\n=== Connecting to NTRIP Caster ===\n");
    printf("Server: %s:%u\nMountpoint: %s\n", params.server, params.port, params.mountpoint);

    if (!net_is_up()) {
        printf("✗ Connection error: network down\n");
        return CONNECT_FAIL;
    }
    uint8_t ip[4];
    if (!net_resolve(params.server, ip)) {
        printf("✗ Connection error: DNS lookup failed\n");
        return CONNECT_FAIL;
    }
    printf("Resolved to: %d.%d.%d.%d\n", ip[0], ip[1], ip[2], ip[3]);

    uint16_t local_port = net_ephemeral_port();
    if (wz_socket(SOCK_NTRIP, Sn_MR_TCP, local_port, SF_IO_NONBLOCK) != SOCK_NTRIP) return CONNECT_FAIL;
    net_tcp_prepare(SOCK_NTRIP);
    printf("Local port: %u, MSS %u\n", local_port, net_tcp_mss());
    int8_t rc = wz_connect(SOCK_NTRIP, ip, params.port);
    if (rc != SOCK_OK && rc != SOCK_BUSY) {
        close_socket();
        return CONNECT_FAIL;
    }
    absolute_time_t deadline = make_timeout_time_ms(CONNECT_TIMEOUT_MS);
    while (getSn_SR(SOCK_NTRIP) != SOCK_ESTABLISHED) {
        if (getSn_SR(SOCK_NTRIP) == SOCK_CLOSED || expired(deadline)) {
            printf("✗ Connection error: TCP connect failed\n");
            close_socket();
            return CONNECT_FAIL;
        }
        tick();
        sleep_ms(5);
    }
    printf("✓ TCP connection established\n");
    net_note_internet_ok(ip);

    char cred[160], auth[220];
    snprintf(cred, sizeof(cred), "%s:%s", params.user, params.password);
    base64_encode((const uint8_t *)cred, strlen(cred), auth, sizeof(auth));
    memset(cred, 0, sizeof(cred));
    static char req[512];
    int n = snprintf(req, sizeof(req),
                     "POST /%s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Ntrip-Version: Ntrip/2.0\r\n"
                     "User-Agent: NTRIP RP2350 Base/" FW_VERSION_STRING "\r\n"
                     "Authorization: Basic %s\r\n"
                     "Connection: close\r\n\r\n",
                     params.mountpoint, params.server, auth);
    memset(auth, 0, sizeof(auth));
    printf("Sending source request for /%s\n", params.mountpoint);

    deadline = make_timeout_time_ms(RESPONSE_TIMEOUT_MS);
    int sent = 0;
    while (sent < n) {
        int32_t r = wz_send(SOCK_NTRIP, (uint8_t *)req + sent, (uint16_t)(n - sent));
        if (r == SOCK_BUSY && !expired(deadline)) {
            sleep_ms(1);
            continue;
        }
        if (r <= 0) {
            memset(req, 0, sizeof(req));
            printf("✗ Connection error: send failed\n");
            close_socket();
            return CONNECT_FAIL;
        }
        sent += r;
    }
    memset(req, 0, sizeof(req));

    char resp[257];
    size_t len = 0;
    while (!expired(deadline) && len < sizeof(resp) - 1) {
        uint16_t avail = getSn_RX_RSR(SOCK_NTRIP);
        if (avail) {
            int32_t r = wz_recv(SOCK_NTRIP, (uint8_t *)resp + len,
                             (uint16_t)(avail < sizeof(resp) - 1 - len ? avail : sizeof(resp) - 1 - len));
            if (r <= 0) break;
            len += (size_t)r;
            resp[len] = '\0';
            if (strstr(resp, "\r\n\r\n")) break;
        } else if (getSn_SR(SOCK_NTRIP) != SOCK_ESTABLISHED) {
            break;
        } else {
            tick();
            sleep_ms(5);
        }
    }
    resp[len] = '\0';
    char *eol = strpbrk(resp, "\r\n");
    printf("Received response: %.*s\n", eol ? (int)(eol - resp) : (int)len, resp);

    if (strstr(resp, "ICY 200 OK") || strstr(resp, "HTTP/1.1 200 OK") || strstr(resp, "HTTP/1.0 200 OK")) {
        printf("✓ Connected to NTRIP caster successfully\n");
        return CONNECT_OK;
    }
    close_socket();
    if (strstr(resp, " 409")) {
        printf("⚠ HTTP 409 Conflict — mountpoint busy, caster needs time to release\n");
        return CONNECT_RETRY_409;
    }
    printf("✗ Connection failed\n");
    // An answer other than 200 or 409: the caster refuses these settings
    // (unknown mountpoint, bad credentials), as opposed to a network failure.
    return len ? CONNECT_REFUSED : CONNECT_FAIL;
}

static void connect_with_retry(void) {
    uint32_t attempt = 0;
    while (!halted()) {
        attempt++;
        connect_result_t r = connect_caster();
        if (r == CONNECT_OK) {
            failures = 0;
            refusals = 0;
            last_good = params;
            have_last_good = true;
            app_status.ntrip_connects++;
            app_status.ntrip_connected = true;
            return;
        }
        failures++;
        // New settings the caster keeps refusing (account not created yet,
        // typo): back to the ones that worked, so a server-side mistake
        // doesn't take the station off the air. Core 0 hands the new ones
        // over again at the next config refresh.
        if (r == CONNECT_REFUSED && have_last_good && !same_params(&params, &last_good) &&
            ++refusals >= REVERT_AFTER) {
            printf("✗ Caster refused the new NTRIP settings %d times, back to the previous ones\n", REVERT_AFTER);
            params = last_good;
            refusals = 0;
            on_fallback = true;
            reverted_flag = true;
            continue;
        }
        if (r == CONNECT_RETRY_409) {
            printf("Mountpoint busy — waiting %ds for caster to release... (attempt %lu)\n",
                   RETRY_DELAY_409_MS / 1000, (unsigned long)attempt);
            beat_sleep_ms(RETRY_DELAY_409_MS);
        } else {
            printf("Retrying in %ds... (attempt %lu)\n", RETRY_DELAY_MS / 1000, (unsigned long)attempt);
            beat_sleep_ms(RETRY_DELAY_MS);
        }
    }
}

static void log_stream_end(const char *why, uint32_t session_bytes) {
    printf("NTRIP stream ended: %s (sent %lu bytes this session, SR=0x%02x, TX free %u/%u, IR=0x%02x, port %u)\n", why,
           (unsigned long)session_bytes, getSn_SR(SOCK_NTRIP), getSn_TX_FSR(SOCK_NTRIP), getSn_TxMAX(SOCK_NTRIP),
           getSn_IR(SOCK_NTRIP), getSn_PORT(SOCK_NTRIP));
}

static void stream(void) {
    static uint8_t chunk[2048];
    uint32_t bytes_window = 0, session_bytes = 0;
    absolute_time_t next_summary = make_timeout_time_ms(SUMMARY_PERIOD_MS);
    uint32_t overruns = app_status.rtcm_overruns;
    const uint16_t tx_max = getSn_TxMAX(SOCK_NTRIP);
    uint16_t prev_free = getSn_TX_FSR(SOCK_NTRIP);
    absolute_time_t last_ack = get_absolute_time();

    // Whatever piled up while disconnected is stale.
    um980_data_flush();
    absolute_time_t switch_by = nil_time;

    while (!stop_requested && !pause_requested) {
        tick();

        if (expired(next_summary)) {
            printf("NTRIP: %lu bytes sent in last 5min\n", (unsigned long)bytes_window);
            bytes_window = 0;
            next_summary = make_timeout_time_ms(SUMMARY_PERIOD_MS);
        }

        uint8_t sr = getSn_SR(SOCK_NTRIP);
        if (sr != SOCK_ESTABLISHED) {
            bool timeout = getSn_IR(SOCK_NTRIP) & Sn_IR_TIMEOUT;
            log_stream_end(timeout ? "TCP retransmission timeout" : "connection closed", session_bytes);
            if (timeout && prev_free < tx_max && tx_max - prev_free > net_tcp_mss()) net_tcp_mss_step_down();
            return;
        }

        // TX free space only grows when the caster ACKs data: use it to
        // detect a dead path instead of waiting for the W5500 timeout.
        uint16_t space = getSn_TX_FSR(SOCK_NTRIP);
        if (space > prev_free || space == tx_max) last_ack = get_absolute_time();
        prev_free = space;
        if (space < tx_max && absolute_time_diff_us(last_ack, get_absolute_time()) > ACK_STALL_MS * 1000LL) {
            log_stream_end("no TCP ACK from caster for 10 s", session_bytes);
            // Unacknowledged segments may be too big for the path.
            if (tx_max - space > (int)net_tcp_mss()) net_tcp_mss_step_down();
            return;
        }

        size_t avail = um980_data_available(&overruns);
        if (overruns != app_status.rtcm_overruns) {
            printf("⚠ RTCM ring overrun, data dropped\n");
            app_status.rtcm_overruns = overruns;
        }
        // New settings: hang up between two RTCM frames, so the caster
        // doesn't get a truncated one.
        if (settings_pending()) {
            if (is_nil_time(switch_by)) switch_by = make_timeout_time_ms(SWITCH_WAIT_MS);
            if (parser.have == 0 || expired(switch_by)) {
                log_stream_end("new NTRIP settings", session_bytes);
                return;
            }
        }
        if (!avail || !space) {
            sleep_ms(10);
            continue;
        }

        size_t n = avail;
        if (n > space) n = space;
        if (n > sizeof(chunk)) n = sizeof(chunk);
        n = um980_data_peek(chunk, n);
        int32_t sent = wz_send(SOCK_NTRIP, chunk, (uint16_t)n);
        if (sent == SOCK_BUSY) {
            sleep_ms(1);
            continue;
        }
        if (sent <= 0) {
            char why[32];
            snprintf(why, sizeof(why), "send error %ld", (long)sent);
            log_stream_end(why, session_bytes);
            return;
        }
        prev_free = getSn_TX_FSR(SOCK_NTRIP);
        um980_data_consume((size_t)sent);
        rtcm_parser_feed(&parser, chunk, (size_t)sent);
        if (parser.arp_count != arp_published) {
            arp_published = parser.arp_count;
            arp_seq++;
            __dmb();
            for (int i = 0; i < 3; i++) arp_pub[i] = parser.arp_ecef[i];
            __dmb();
            arp_seq++;
        }
        app_status.rtcm_frames = parser.frames;
        app_status.rtcm_crc_errors = parser.crc_errors;
        app_status.ntrip_bytes_total += (uint32_t)sent;
        bytes_window += (uint32_t)sent;
        session_bytes += (uint32_t)sent;
    }
}

static void core1_main(void) {
    flash_safe_execute_core_init();
    wdt_core1_heartbeat();
    printf("\n=== Starting NTRIP Thread ===\n");
    rtcm_parser_init(&parser);
    while (!stop_requested) {
        if (pause_requested) {
            if (!paused_ack) {
                close_socket();
                printf("NTRIP paused\n");
                paused_ack = true;
            }
            idle_ms(100);
            continue;
        }
        if (paused_ack) {
            paused_ack = false;
            printf("NTRIP resumed\n");
        }
        take_params();
        if (!params.server[0]) {
            if (getSn_SR(SOCK_NTRIP) != SOCK_CLOSED) close_socket();
            idle_ms(100);
            continue;
        }
        connect_with_retry();
        if (halted()) continue;
        stream();
        close_socket();
    }
    close_socket();
    printf("Disconnected from NTRIP caster\n");
    for (;;) idle_ms(500);
}

void ntrip_start(const ntrip_params_t *p) {
    critical_section_init(&handoff);
    params = *p;
    requested = *p;
    started = true;
    multicore_launch_core1(core1_main);
    // Flash writes from core 0 are only safe once core 1 can be locked out.
    absolute_time_t deadline = make_timeout_time_ms(1000);
    while (!multicore_lockout_victim_is_initialized(1) && !time_reached(deadline)) tight_loop_contents();
    printf("NTRIP thread started on core 1\n");
}

bool ntrip_started(void) { return started; }

bool ntrip_active(void) { return started && requested.server[0]; }

void ntrip_update(const ntrip_params_t *p) {
    if (!started) {
        if (p->server[0]) ntrip_start(p);
        return;
    }
    if (same_params(p, &requested) && !on_fallback) return;
    requested = *p;
    critical_section_enter_blocking(&handoff);
    next_params = *p;
    next_seq++;
    critical_section_exit(&handoff);
}

bool ntrip_on_fallback(void) { return on_fallback; }

uint32_t ntrip_last_arp(int64_t ecef[3]) {
    for (;;) {
        uint32_t s1 = arp_seq;
        __dmb();
        for (int i = 0; i < 3; i++) ecef[i] = arp_pub[i];
        __dmb();
        if (!(s1 & 1) && s1 == arp_seq) return s1 / 2;
    }
}

bool ntrip_take_reverted(void) {
    bool r = reverted_flag;
    reverted_flag = false;
    return r;
}

uint32_t ntrip_failures(void) { return failures; }

bool ntrip_pause(uint32_t timeout_ms) {
    if (!started) return true;
    pause_requested = true;
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    while (!paused_ack) {
        if (time_reached(deadline)) return false;
        idle_poll();
        sleep_ms(10);
    }
    return true;
}

void ntrip_resume(void) {
    pause_requested = false;
}

void ntrip_stop(void) {
    stop_requested = true;
}
