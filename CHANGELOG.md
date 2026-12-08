# Changelog

Security fixes are also published as
[GitHub Security Advisories](https://github.com/philippebourcier/decipede/security/advisories).
Releases before 1.9.0 are described in the git history.

## 1.9.0 (unreleased)

### Security

- **Signed configuration and firmware manifest.** Stations only accept a
  `config.json` and a firmware manifest signed with the network's offline
  key pair (`UPDATE_PUBKEY`, `tools/sign_json.py`): a hybrid of ECDSA P-384
  and the post-quantum SLH-DSA-SHA2-192s (FIPS 205), both required. Before 1.9.0, an
  attacker on the network path could block HTTPS and serve a config over the
  plain-HTTP fallback. Someone who controlled the web server didn't even
  need that. Either way they could make a station install arbitrary
  firmware, or send its caster credentials to another host.
- **Config-only signing keys** (`CONFIG_PUBKEY`, optional): a config server
  can sign each station's `config.json` online with its own key pair, which
  stations refuse for firmware manifests. The update key stays offline.
- **Device key:** 32 random bytes made on first boot, sent as
  `X-Device-Key` with config requests and telemetry, over HTTPS only (not
  in the plain-HTTP config fallback). A config server can check it before
  handing out a station's credentials; the hardware ID alone isn't secret.
  A factory reset makes a new one.
- **Replay and cross-station protection** for `config.json`: `issued`
  (older files are refused) and `hw` (files for one station only).
- **Update button:** cross-site requests are refused (403), and checks are
  limited to one a minute (429). The path must now match exactly.
- **Security event record:** refused documents, certificate errors,
  rollbacks and refused web requests, shown on the dashboard and in
  `/status.json`, and counted in telemetry.
- **Factory reset:** keep the button held through the reboot to erase the
  stored configuration and credentials.
- **DNS:** answers are only accepted from the server that was asked.
- **Config request:** carries `&fw=<version>`, so the server can tell
  stations that read signed configs from older ones.
- **TLS:** P-384 is offered first for the key exchange. X25519 and P-256
  remain as fallbacks for servers that offer nothing stronger.
- **HTTP responses** carry `X-Content-Type-Options`, `X-Frame-Options` and
  `Referrer-Policy` headers.
- **Software Bill of Materials:** every build writes
  `build/decipede-<version>.cdx.json` (CycloneDX 1.5).
- **New documents:** [SECURITY.md](SECURITY.md) (vulnerability reporting,
  support period) and [docs/security.md](docs/security.md) (threat model,
  keys, data, interfaces, known limits).

### Added

- **Config changes apply without a reboot.** New caster settings reconnect
  the stream between two RTCM frames (about 0.3 s); new settings on a
  station that had none start the stream; removed ones stop it. A new base
  mode or position goes to the receiver while it keeps streaming. If the
  caster refuses new credentials 3 times while the old ones worked, the
  station goes back to the old ones and retries at the next refresh. The
  dashboard shows the last change applied.
- **Station name and claim code:** `station_name`, `claim_code` and
  `claim_url` from `config.json` are shown on the dashboard (with a "Claim
  it" link), `/basic` and `/status.json`. While a claim code is set, the
  station checks its config every 5 minutes. Opened as `/#claim` by a page
  of the claim site, the dashboard hands it the code and closes, so the
  owner can claim the station without typing it. Telemetry carries the
  station's LAN address (`lan_ip`).
- **Faster config pickup:** config requests carry `If-None-Match` (304:
  nothing downloaded or checked), and a telemetry reply's `X-Config-ETag`
  header makes the station fetch a new config at once.
- **Moved station detection:** with a known position, the station checks
  at boot that a rover fix agrees with it (else it self-surveys), and
  watches the antenna's tilt while running. Either sends telemetry at once
  (`move`). Telemetry also carries the broadcast reference point (`arp`).
- **Broadcast position check:** the reference point of every relayed
  1005/1006 is decoded, shown on the dashboard, and compared with a
  configured known position.

### Changed

- **`base_alt` is the height above the ellipsoid** (as RTCM 1005, GNSS
  surveys and PPP give it). The UM980 takes heights above its geoid model,
  so before 1.9.0 a known position was broadcast about 45 m too high
  around Paris. The firmware now converts with the receiver's own geoid
  undulation and checks the broadcast 1005 ([docs/gnss.md](docs/gnss.md#known-position)).

### Fixed

- **The status page stopped answering during HTTPS requests.** A TLS
  handshake held core 0 for up to 1.8 s (P-384 certificate checks), and
  closed listeners were only reopened by core 0. Elliptic-curve work now
  runs in slices of 20-40 ms (TLS and signed files), a third listener was
  added, and core 1 also reopens listeners. Under load during update
  checks: no refused connection, answers within 180 ms.
- An idle port-80 listener was closed and reopened every 2 s (it was
  handled as a closing socket), leaving moments with fewer listeners.
- **Builds weren't reproducible from one day to the next:** the image
  carried its build date. It no longer does, so the same commit and
  `device.env` give the same `rtkbase.uf2`.

- A new `base_mode` or base position was never applied to a UM980 that
  already was a base: the receiver keeps its mode across reboots, and only
  "is it a base" was checked.

### Upgrading

1. Create a signing key (`tools/sign_json.py keygen`) and set
   `UPDATE_PUBKEY` in `provision/device.env`. The build refuses a
   `CONFIG_URL` without it.
2. Sign `config.json` and the firmware manifest. Older stations can't read
   signed files (they're too big for them), so the server must serve the
   signed files to 1.9.0 and later and keep the unsigned ones for older
   stations, chosen by the request's `fw=` parameter
   ([docs/firmware-updates.md](docs/firmware-updates.md#publishing-a-release)).
   Set this up **before** rolling out 1.9.0.
3. Publish 1.9.0 in the legacy manifest.

A 1.9.0 station that receives an unsigned config keeps its stored one, and
shows `refused: missing signature` as its config source.
