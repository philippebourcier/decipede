# Security policy

## Reporting a vulnerability

Please report vulnerabilities **privately**, through GitHub's private
vulnerability reporting:

**https://github.com/philippebourcier/decipede/security/advisories/new**

Don't open a public issue or pull request for a security problem.

A useful report says:
- the firmware version (dashboard header, or `fw` in `/status.json`);
- what an attacker needs: network position, LAN access, physical access;
- the steps to reproduce, and what happens;
- the impact as you see it.

## What happens next

| Step | Target |
|---|---|
| Acknowledgement | Within 5 working days |
| First assessment (confirmed or not, severity) | Within 10 working days |
| Fix or mitigation released | Within 90 days; sooner for severe or actively exploited issues |
| Public advisory | When the fix is released, or at 90 days, whichever comes first, unless we agree otherwise with you |

- Fixes are published as ordinary firmware releases. Stations install them
  automatically from their network's update server, free of charge.
- Each fixed vulnerability gets a GitHub Security Advisory (with a CVE where
  applicable), describing the issue, the affected versions and the fix.
  Release notes are in [CHANGELOG.md](CHANGELOG.md).
- We credit reporters who want to be credited.
- **Actively exploited vulnerabilities:** we inform the manufacturers that
  ship decipede in their products within 24 hours of learning about the
  exploitation, so that they can meet their own reporting obligations
  (EU Cyber Resilience Act, Article 14).

## Supported versions

| Version | Security fixes |
|---|---|
| Latest release | Yes |
| Older releases | No: update to the latest release |

Stations update themselves, so only the latest release is maintained.
Security updates will be provided for **at least 10 years after the last
unit running decipede is placed on the market.**

## Scope

**In scope:** the firmware in this repository, its build tools, and the
signing tools in `tools/`.

**Out of scope:**
- the Unicore UM980 receiver firmware: report to Unicore;
- a network's own servers (config, firmware, telemetry, NTRIP caster):
  report to that network's operator;
- attacks that need physical access to the board (see the known limits in
  [docs/security.md](docs/security.md)).

The security model is described in [docs/security.md](docs/security.md).
