// NTRIP caster (source) client on core 1, port of ntrip_caster.py.
// Streams the UM980 COM2 RTCM bytes to the caster, reconnecting forever.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char server[64];
    uint16_t port;
    char mountpoint[64];
    char user[64];
    char password[64];
} ntrip_params_t;

// Launch core 1. Params are copied.
void ntrip_start(const ntrip_params_t *params);
bool ntrip_started(void);
// Started, with settings (not stopped by an empty server).
bool ntrip_active(void);
// Core 0: switch to new settings without a reboot. Starts core 1 if needed;
// an empty server stops streaming. Core 1 hangs up between two RTCM frames
// and reconnects at once. If the caster refuses the new settings 3 times
// while the previous ones worked, it goes back to those
// (ntrip_on_fallback); calling ntrip_update again retries the new ones.
void ntrip_update(const ntrip_params_t *params);
bool ntrip_on_fallback(void);
// True once after each fall back to the previous settings.
bool ntrip_take_reverted(void);
// Reference point (ECEF, 0.1 mm) of the last 1005/1006 sent to the caster;
// returns how many were sent so far (0: none yet, ecef unset).
uint32_t ntrip_last_arp(int64_t ecef[3]);
// Consecutive failed connection attempts (0 while connected).
uint32_t ntrip_failures(void);
// Close the caster session and hold streaming (e.g. during a UM980
// firmware upgrade). Waits until core 1 has let go of the socket.
bool ntrip_pause(uint32_t timeout_ms);
void ntrip_resume(void);
// Close the connection and stop streaming (before an OTA reboot).
void ntrip_stop(void);
