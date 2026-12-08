# Security

This page describes how a decipede station protects itself and the network
it serves, what the operator has to do, and where the limits are. To
report a vulnerability, see [SECURITY.md](../SECURITY.md).

## Intended use

A decipede station is an unattended RTK base station:
- it sits on a LAN, behind a router or firewall, and needs outbound
  Internet access (config, updates, NTRIP caster, telemetry);
- it is **not meant to be reachable from the Internet**: don't forward its
  TCP port 80 (or UDP 123) through the router;
- it belongs to an RTK network, whose operator runs the config and update
  servers and holds the signing key.

## Threat model

| Who | Can | Protection |
|---|---|---|
| Someone on the network path (ISP, hostile Wi-Fi, DNS spoofing) | Read and change traffic, block HTTPS | `config.json` and the firmware manifest are **signed**: a forged or modified file is refused, whatever the transport. Images are bound to the signed manifest by SHA-256. HTTPS with certificate checks for confidentiality. |
| Someone who controls the web server | Serve any file | Same: without the offline private key, they can't produce a file the stations accept. At worst they stop serving files (no updates). |
| Someone replaying old files | Serve an older signed `config.json` | Refused if older than the stored one (`issued`). Old manifests can't trigger downgrades: only newer versions are installed. |
| Someone serving one station's config to another | Swap per-station files | Refused when the file is signed for a given station (`hw`). |
| A malicious web page opened on the LAN | Make the browser send requests to the station | The only action (update check) refuses cross-site requests and runs at most once a minute. Everything else is read-only. |
| A user on the LAN | Read the status pages | Accepted: they show no credentials (see [Data on the station](#data-on-the-station)). |
| Someone with physical access | Open the box, connect USB | **Out of scope** (see [Known limits](#known-limits)). |

## Signing

### Keys

Every signed file carries two signatures, and the station requires both:
- **ECDSA P-384**, a classical elliptic-curve signature;
- **SLH-DSA-SHA2-192s** (FIPS 205), a post-quantum signature whose security
  rests only on the SHA-2 hash functions.

A forger has to break both. This hybrid follows the ANSSI and BSI advice for
post-quantum migration. It also covers the 2026 doubts about 256-bit
elliptic curves, which is why the classical half is P-384, and about
structured lattices, which is why the post-quantum half is hash-based and
not ML-DSA. Stations will run for the 10-year support period, so their
update signatures have to last that long.

The network operator creates one key pair, holding both keys:

```sh
tools/sign_json.py keygen ../keys/update.pem
```

This writes:
- `update.pem`: the **private keys** (ECDSA and SLH-DSA). They sign configs
  and manifests. Keep the file off the repository and off any server, with
  at least one offline backup.
- `update.pub.pem`: the two public keys. Copy it into `provision/` and set
  `UPDATE_PUBKEY` in `provision/device.env`. The build embeds it.

The tool also prints the key id (the first 8 hex digits of the SHA-256 of
the two public keys). The dashboard and `/status.json` (`security.keys`)
show the ids built into a station.

The tool only needs Python 3 and the `openssl` command, version 3.5 or later
(for SLH-DSA).

### What is signed

| File | Signed with | The station refuses |
|---|---|---|
| `config.json` | `tools/sign_json.py sign -k update.pem [--hw ID] config.json` | unsigned or tampered files, files signed with another key, files for another station (`hw`), files older than the stored one (`issued`) |
| Firmware manifest | `tools/sign_json.py sign -k update.pem manifest.json` | unsigned or tampered files, files signed with another key |
| Firmware images | Not signed themselves: their SHA-256 is in the signed manifest | images whose SHA-256 or size doesn't match |

**Format:** two top-level members, both required:
- `"sig"`: the ECDSA P-384 signature, base64 DER;
- `"sig_pq"`: the SLH-DSA-SHA2-192s signature, base64 (21.6 KB of text).

Both sign the SHA-384 digest of the file's exact bytes with the two values
emptied (`"sig": ""`, `"sig_pq": ""`), and both must come from the same key
pair. A signed file is about 22 KB; the station accepts up to 24 KB.
Checking both takes about 0.1 s on the station. Consequences:
- Serve the files **byte for byte** as `sign_json.py` wrote them. A server
  that re-formats JSON breaks the signature.
- To change a file, edit the unsigned source and sign it again. Each
  signature records a new `issued` time.
- Stations older than 1.9.0 can't read signed files, which are too big for
  them. Until none remain, the server serves them unsigned copies, chosen by
  the request's `fw=` parameter
  ([firmware-updates.md](firmware-updates.md#publishing-a-release)).
- A server that answers per station (`?b=<hardware id>`) either picks
  between pre-signed files, or signs with a config key (below). Never put
  the update key on a server.

`tools/sign_json.py verify -p update.pub.pem FILE` checks a file the same
way the station does.

**Builds without a key:** a build with `CONFIG_URL` but no `UPDATE_PUBKEY`
fails. `UPDATE_PUBKEY=insecure-none` builds firmware that accepts unsigned
files, for development only. It shows `signing off` on the dashboard.

### Config server keys

A config server that builds each station's `config.json` itself has to sign
online. It gets its own key pair, built into the firmware with
`CONFIG_PUBKEY`:
- A station accepts `config.json` signed with an update key **or** a config
  key, but a firmware manifest only with an update key.
- Whoever takes over the config server can change station settings (caster,
  telemetry, firmware URL), but can't make a station install firmware: the
  manifest and, through its hashes, the images still need the offline
  update key. A new config signed with the right key undoes the damage.
- Create the pair on the config server (`tools/sign_json.py keygen
  config.pem`), copy only `config.pub.pem` to `provision/`, and keep
  `config.pem` readable by the signing process alone.
- `/status.json` shows the config key ids as `security.config_keys`.
- Rotation works as for the update key, with at most two config keys.

### Rotating the key

A station accepts files signed by any key built into it (at most two). To
move to a new key:
1. Create the new pair. Set `UPDATE_PUBKEY=provision/old.pub.pem,provision/new.pub.pem`.
2. Release that firmware, with a manifest signed by the **old** key. Wait
   until the fleet runs it (telemetry `fw`).
3. Sign configs and manifests with the **new** key from then on.
4. In a later release, drop the old key from `UPDATE_PUBKEY`.

### If the private key is lost

Stations keep working with their stored configuration, but can no longer
receive a new config or an update. The only recovery is reflashing each
station over USB with a build that carries a new key. Keep backups.

### If the private key leaks

Whoever has it can configure the stations and install firmware on them.
1. Create a new key immediately.
2. Release firmware that trusts **only** the new key, signed with the old one
   (the only one the stations accept), and publish it before the attacker
   can act.
3. Re-sign every config with the new key.
4. Tell the manufacturer and the users. Under the EU Cyber Resilience Act, a
   compromise that is exploited is a severe incident to report.

## Interfaces and ports

| Interface | Direction | Purpose | Notes |
|---|---|---|---|
| TCP 80 (HTTP) | Inbound, LAN | Dashboard, `/basic`, `/status.json`, update button | Read-only, apart from `POST /ota/check`: same origin only, once a minute. No login, no settings. |
| UDP 123 (NTP) | Inbound, LAN | Stratum-1 time server | **Off by default** (`ntp_server` in `config.json`). Answers are no larger than requests. |
| HTTPS / HTTP | Outbound | `config.json`, firmware manifest and images, telemetry | Certificates are verified against the built-in trust store ([https.md](https.md)). |
| NTRIP (TCP) | Outbound | RTCM corrections to the caster | Plain TCP: see [Known limits](#known-limits). |
| DHCP, DNS | Outbound | Network setup | DNS answers are only accepted from the server asked, with the query's random id and port. |
| USB | Local | Console output (read-only), firmware flashing (BOOTSEL) | The console accepts no commands. |
| Button | Local | Reboot, factory reset | |

The station runs no remote shell and no other services, and has no default
password.

## Data on the station

| Data | Where | Notes |
|---|---|---|
| Configuration: caster address, mountpoint, **caster login and password**, URLs, network settings, base position | Config partition (flash) | Plain JSON. The password is never shown on the status pages or telemetry, and is masked on the USB console. |
| Last accepted config time (`issued`) | Config partition | Replay protection. |
| Device key: 32 random bytes from the RP2350's hardware random generator, made on first boot | Config partition | Sent as `X-Device-Key` with config requests and telemetry, over HTTPS only (never to an `http://` URL or in the HTTP fallback), so the config server can tell the station from someone who only knows its hardware ID. Never shown on the status pages, masked on the USB console, can't be set by `config.json`. A factory reset makes a new one. |
| Update records (last attempted and failed versions) | Config partition | Kept by a factory reset. |
| Hardware ID | RP2350 chip | Sent with every config, manifest and telemetry request; shown on the status pages. |

The station handles no personal data. Its precise position is part of the
corrections it broadcasts (RTCM 1005), and appears on the status pages.

**Telemetry** (`telemetry_url`) sends every 5 minutes: hardware ID, firmware
versions, sensor and GNSS health values, and security event counters. The
full list is in the [README](../README.md#telemetry). Leaving
`telemetry_url` empty turns it off.

## Security events

The station records security-relevant events in RAM: the last 16, and a
count per type since boot. Identical repeats are folded into one entry.

| Type | Recorded when |
|---|---|
| `signature` | `config.json` or the manifest has no valid signature |
| `config` | a signed `config.json` is for another station, or older than the stored one |
| `tls` | a server certificate is rejected |
| `http_fallback` | `config.json` had to be fetched over plain HTTP after HTTPS failed |
| `image` | a downloaded image doesn't match the manifest's SHA-256 |
| `rollback` | a firmware update was rolled back |
| `web` | an update check was refused: cross-site or too frequent |

They appear:
- on the dashboard (System card: the count and the latest event);
- in `/status.json` (`security.counts`, `security.events`);
- on the USB console, as `[SECURITY] <type>: <detail>`;
- in telemetry, as counters (`sec`), so the network operator can watch the
  whole fleet.

A reboot clears the record. Lasting traces, such as a rolled-back version,
are kept in the update records.

## Factory reset and decommissioning

**Factory reset:** hold the button. The station reboots after 3 s; keep
holding through the reboot. After 5 more seconds both LEDs turn red: the
stored configuration (credentials, network settings, `issued`, device key)
is erased.
Release the button, and the station restarts with its built-in defaults,
then downloads its config again like a new unit.

**Decommissioning:**
1. Factory-reset the station, so it no longer holds the caster
   credentials.
2. Remove it from the network's configs, and revoke its caster login on the
   caster.
3. To erase everything, firmware included: hold BOOTSEL while powering up,
   then run `picotool erase` over USB.

## Updates

- **Automatic by default:** stations check for updates shortly after boot
  and every `ota_interval_h` hours, and install newer firmware for both
  chips. Security fixes are delivered this way, free of charge.
- **Opting out:** leave `firmware_url` empty in `config.json` (no checks at
  all), or set `ota_interval_h` to 0 (only the button triggers checks).
- **Visible state:** the dashboard shows the update state of both chips.
- **Safe:** a failed RP2350 update is rolled back automatically
  ([firmware-updates.md](firmware-updates.md)).

## Support period

Security updates will be provided for **at least 10 years after the last
unit running decipede is placed on the market.** Vulnerability handling is
described in [SECURITY.md](../SECURITY.md).

## Software Bill of Materials

Each build writes `build/decipede-<version>.cdx.json` (CycloneDX 1.5). It
lists:
- the components compiled into the firmware, with versions, commits,
  licenses and package URLs: Pico SDK, Mbed TLS, TinyUSB, WIZnet ioLibrary,
  jsmn, slhdsa-c;
- the TLS root certificates;
- the SHA-256 of the image.

Feed it to a vulnerability scanner that reads CycloneDX to track known
vulnerabilities in these components. Publish it with each release.

## Known limits

- **Physical access is out of scope.** With the board in hand, anyone can:
  - read the flash, including the caster password, over USB (BOOTSEL) or
    SWD;
  - install any firmware the same way.

  RP2350 secure boot and debug locking would close this. They aren't used:
  they are irreversible per board (OTP), and would lock the hardware to one
  key holder. Put stations in a closed enclosure, in a place with restricted
  access.
- **NTRIP is unencrypted.** The caster protocol sends the login with HTTP
  Basic authentication over plain TCP. Someone on the path can read it, and
  could stream to that mountpoint. Use a separate login per station, so one
  can be revoked on its own.
- **Certificate dates** are checked against GNSS time. Until the receiver
  has a fix after boot, validity dates are not checked; signatures,
  hostnames and the trust chain always are.
- **Status pages are open on the LAN.** They show the station's IP address,
  mountpoint, caster host and position, but no credentials. Keep the
  station on a trusted LAN.
- **Plain-HTTP URLs** in `config.json` (telemetry, firmware) are allowed.
  The signatures protect what is installed, but telemetry sent over HTTP
  can be read on the path. Prefer `https://`.
