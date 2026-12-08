// Device configuration, port of config_manager.py.
//
// Same keys as the Python config.json (plus the former .env URLs and the
// OTA settings), persisted as JSON in the Config flash partition.
#pragma once

#include <stdbool.h>

#define CFG_STR_SHORT 16
#define CFG_STR       64
#define CFG_URL       192

typedef struct {
    // Network
    bool dhcp;
    char ip[CFG_STR_SHORT];
    char subnet[CFG_STR_SHORT];
    char gateway[CFG_STR_SHORT];
    char dns[CFG_STR_SHORT];
    // Base
    char base_mode[8];  // "time" or "fixed"
    int base_duration;
    double base_pdop;
    double base_lat;
    double base_lon;
    double base_alt;
    int signal_group;
    bool sbas_enabled;
    int rtcm_interval;
    // NTRIP
    char ntrip_server[CFG_STR];
    int ntrip_port;
    char ntrip_mountpoint[CFG_STR];
    char ntrip_user[CFG_STR];
    char ntrip_password[CFG_STR];
    // Cloud (was .env)
    char config_url[CFG_URL];
    char telemetry_url[CFG_URL];
    // OTA
    char firmware_url[CFG_URL];  // firmware manifest, both chips (fw_manifest.h)
    int ota_interval_h;
    // Network tuning
    int tcp_mss;  // 0 = automatic
    // Set by the config server: the station's name on the network, and while
    // no one has claimed it, the code and page to claim it with (shown on the
    // status pages).
    char station_name[16];
    char claim_code[16];
    char claim_url[CFG_URL];
    // GNSS receiver
    bool gnss_watchdog;
    char maint_window[16];      // "HH:MM-HH:MM" UTC, for UM980 upgrades
    // Services
    bool ntp_server;
    int download_jitter_s;      // random delay before scheduled downloads
    // "issued" of the last accepted signed config: older ones are refused
    double config_issued;
    // Station secret: 32 random bytes (hex), made on first boot, sent as
    // X-Device-Key so the config server can tell this station from one
    // claiming its hardware ID. Erased by a factory reset.
    char device_key[65];
    // Not persisted
    bool loaded;
} app_config_t;

extern app_config_t config;

// Defaults + provisioning URLs baked in at build time.
void config_set_defaults(void);
// Load from flash. Returns false (keeping defaults) if nothing stored.
bool config_load_local(void);
bool config_save_local(void);
// Check and merge a remote JSON config: it must be signed (sigcheck.h), not
// be meant for another station ("hw") and not be older than the last one
// accepted ("issued"). Saves to flash only if something changed. Returns
// false if the config is invalid or refused.
bool config_apply_remote(const char *json, int len);
// Make the device key if the stored config has none. Returns true if it was
// made (the caller saves the config).
bool config_ensure_device_key(void);
// "X-Device-Key: <key>\r\n", for requests to the config server and
// telemetry; "" if url isn't https:// (the key never goes in clear text).
const char *config_device_key_header(const char *url);

// GET <config_url>?b=<hwid>&fw=<version> and merge. Returns true on success,
// including "unchanged" (HTTP 304 for the ETag of the config in use).
bool config_download(void);

// Settings groups a remote config changed, for applying them live
// (config_take_changes). Settings outside these groups are read where they
// are used.
#define CFG_CHG_NET    (1u << 0)  // dhcp, ip, subnet, gateway, dns: next boot
#define CFG_CHG_MSS    (1u << 1)  // tcp_mss: next TCP connection
#define CFG_CHG_BASE   (1u << 2)  // base_mode, base_lat/lon/alt, survey settings
#define CFG_CHG_RTCM   (1u << 3)  // rtcm_interval
#define CFG_CHG_SBAS   (1u << 4)  // sbas_enabled
#define CFG_CHG_SIGNAL (1u << 5)  // signal_group: restarts the UM980
#define CFG_CHG_NTRIP  (1u << 6)  // caster, mountpoint, credentials
// Groups changed since the last call (clears them).
unsigned config_take_changes(void);
// Successful config_download() calls so far (new config or unchanged).
unsigned config_fetch_count(void);

// A server's reply (X-Config-ETag on telemetry) naming its current config:
// if it isn't the one in use, config_hint_pending() turns true until the next
// config_download(). The hint is unsigned; it only triggers a download.
void config_hint(const char *server_etag);
bool config_hint_pending(void);
// The config in use has this ETag (quotes and W/ ignored).
bool config_etag_matches(const char *server_etag);
// Where the last remote config came from: "local" (none yet), "https", "http",
// or "http (HTTPS failed)" for the plain-HTTP fallback; "refused: <reason>"
// when the last download was rejected (the stored config stays in use).
const char *config_source(void);
void config_print(void);
