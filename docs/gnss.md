# GNSS

## UM980 configuration

The firmware configures the receiver at every boot, so the receiver's saved
configuration doesn't matter.
- **COM1** is the control port: commands, logs and firmware updates.
- **COM2** carries the RTCM stream for the caster.
- Both run at 115200 baud.

It checks and, when needed, sets:
- **Base mode,** from `config.json`:
  - `time` runs a self-survey: `MODE BASE 1 TIME <base_duration> <base_pdop>`.
  - `fixed` uses the known position `base_lat`, `base_lon`, `base_alt`
    (see [Known position](#known-position)). Coordinates out of range fall
    back to self-survey.
  - The receiver's current mode is compared with the config, position
    included, so a new position is applied even when the receiver already
    is a base.
- **Signal group** (`signal_group`, default 2) and **SBAS**
  (`sbas_enabled`). Changing the signal group needs a receiver reboot, which
  is skipped when the value is already right.
- **PPS:** `CONFIG PPS ENABLE GPS POSITIVE 500000 1000 0 0`.
- **The RTCM 3 messages on COM2:**

| Messages | Content | Interval |
|---|---|---|
| 1005, 1006, 1033 | Station position and antenna/receiver description | 30 s, 30 s, 10 s |
| 1019, 1020, 1042, 1044, 1045, 1046 | Ephemerides: GPS, GLONASS, BeiDou, QZSS, Galileo (F/NAV, I/NAV) | 10 s |
| 1077, 1087, 1097, 1107, 1117, 1127 | MSM7 observations: GPS, GLONASS, Galileo, SBAS, QZSS, BeiDou | `rtcm_interval` (1 s) |

**RTCM checks:**
- The firmware checks the CRC of every RTCM frame it relays.
- Frame and CRC error counts are in `/status.json`.
- It decodes the reference point of each 1005/1006 it relays: `arp` in
  `/status.json`, "Broadcast position" on the dashboard. In self-survey
  mode this is the surveyed position.

## Known position

`base_alt` is the height above the ellipsoid: what RTCM 1005 carries, and
what GNSS surveys and PPP services give. The UM980's `MODE BASE` command
takes the height above its own geoid model instead (45 m less around
Paris), so the firmware converts:
1. It reads the receiver's geoid undulation at the base from `BESTNAVA` and
   sends `MODE BASE <lat> <lon> <base_alt - undulation>`. Without a position
   solution yet (just after a cold start), it keeps the receiver's mode and
   tries again every minute.
2. It checks the reference point the station actually broadcasts: about a
   minute after a change, the decoded 1005 must be within 2 mm of
   `base_lat`, `base_lon`, `base_alt`. If only the height is off, it takes
   the receiver's real undulation from the difference and sends the
   position again (at most 3 times per change). The result shows as
   `arp.check` in `/status.json`.

## Moved stations

A station with a known position checks that it is still where the config
says:
- **At boot** (moving a station means unplugging it): the receiver runs as
  a rover until it has a position fix (at most 90 s, usually seconds). More
  than 20 m from the known position, the station self-surveys instead,
  shows "Moved?" on the status pages and sends telemetry at once with
  `move.boot_m`. The next `config.json` with a new position ends this. In
  base mode the receiver only reports the known position, so the check
  can't run while streaming.
- **While running**, from the IMU: the pitch and roll averaged over 5
  minutes after the position was set are the reference. Three minutes in a
  row more than 0.5° away (1.7 cm at the top of a 2 m mast; less would be
  within the accelerometer's drift with temperature) shows "Moved?" and
  sends telemetry at once with `move.tilt_deg`. The known position is
  kept: a slightly moved antenna is still far better than a self-survey.
- Smaller moves are left to the position service watching the stream.

## Changing settings while streaming

A new `config.json` is applied without a reboot (see the README's notes on
`config.json`):
- **Base mode or position, RTCM interval, SBAS:** commands on COM1, then
  `SAVECONFIG`; COM2 keeps streaming. A switch to self-survey restarts the
  survey, so 1005/1006 pause for `base_duration` seconds.
- **Signal group:** the receiver restarts. NTRIP is paused for that time
  (about 10 s) and resumes.
- While the receiver is down or being flashed, the change waits and is
  retried every minute.

**AGC:**
- The receiver's AGC is queried once a minute on L1, L2 and L5.
- A degraded band turns LED2 blue.
- The values are sent with telemetry, so jamming or a failing antenna shows
  up.

**Satellites:**
- `SATSINFOA` is queried once a minute.
- It feeds the satellite counts, the sky plot and the signal-quality figure
  on the dashboard.
- The query is skipped while the UM980 is being flashed.

## Auxiliary signals

| GPIO | Signal | Use |
|---|---|---|
| GP2 | PPS | One pulse per second; the rising edge marks the start of the GNSS second (UM980: 20 ns RMS). Captured by interrupt. |
| GP3 | RTK_STAT | High only with an RTK *fixed* solution, so normally low on a base. Reported as is. |
| GP4 | RESET_N | Receiver reset, active low. High-Z normally; pulled low for 500 ms to reset. It must read high at boot, otherwise resets are disabled. |
| GP5 | EVENT | Unused, left high-Z. |

Wiring details are in [HARDWARE.md](../HARDWARE.md).

## UTC clock

**Synchronisation:** once a minute, the firmware:
1. waits for a PPS edge;
2. queries `RECTIMEA`;
3. labels the edge just before the `#RECTIMEA` line with its UTC second.

**Between syncs,** the time is extrapolated from the latest PPS edge. It
stays valid for 60 s without PPS.

**Where it is used:**
- the dashboard, `/status.json` (`utc`) and telemetry (`ts`, `null` when
  unknown);
- certificate date checks;
- the maintenance window;
- the NTP server.

Measured against an NTP-synced host, it agrees within the HTTP round-trip
time (< 10 ms).

## No PPS

**When it triggers:** the receiver answers, but there has been no PPS for
60 s. That means no satellite lock, so no corrections: the antenna is
disconnected, or has no sky view.

**What the station does:**
- LED2 blinks red at 1 Hz, and `led2` in `/status.json` reads `RED_BLINK`.
- This overrides green, blue and pink, but not solid red (receiver failure).
- It clears by itself when PPS returns.

## GNSS watchdog

The watchdog decides once a minute. The logic is in
`gnss_logic.c`/`wdog_step` and is host-tested.

- **Reset the UM980** only when it is hung:
  - no answer on COM1 for 3 consecutive minutes;
  - or no RTCM on COM2 for 5 minutes, with the receiver answering and PPS
    present, and still none 5 minutes after a configuration re-check.
- **Never** for a missing PPS alone: an unplugged antenna or no sky view is
  reported as `no PPS (antenna/sky?)`, not "fixed" by resets.
- **Anti-loop:**
  - no reset in the first 10 min after boot;
  - at least 15 min between resets;
  - at most 3 resets until the receiver has been healthy for 24 h.
  - The budget is stored in flash, so a reboot doesn't refill it. When it
    runs out, the state reads `gave up`.
- **`gnss_watchdog: false`** in `config.json` disables the resets. The state
  is still reported.
