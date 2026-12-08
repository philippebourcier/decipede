#!/usr/bin/env python3
"""Write the firmware's Software Bill of Materials (CycloneDX 1.5 JSON).

    gen_sbom.py --root REPO --firmware build/rtkbase.uf2 OUT.cdx.json CA.pem...

Lists what is compiled into the firmware, with versions, commits, licenses
and package URLs / CPEs for vulnerability matching:
  - the Raspberry Pi Pico SDK and, from it, mbedTLS and TinyUSB;
  - the WIZnet ioLibrary (W5500 driver, DHCP client);
  - jsmn and slhdsa-c (third_party/*/SOURCE);
  - the TLS trust anchors (third_party/certs, provision/ca.pem).
Build tools (compiler, picotool) are not part of the image and are not listed.
The output is deterministic: no timestamp, and the serial number is derived
from the content.
"""
import argparse
import base64
import hashlib
import json
import pathlib
import re
import subprocess
import uuid


def git(path: pathlib.Path, *args: str) -> str | None:
    try:
        r = subprocess.run(["git", "-C", str(path), *args], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return r.stdout.strip() if r.returncode == 0 and r.stdout.strip() else None


def grab(path: pathlib.Path, pattern: str) -> str:
    m = re.search(pattern, path.read_text(errors="replace"))
    if not m:
        raise SystemExit(f"ERROR: {path}: version not found ({pattern})")
    return m.group(1)


def component(name, version, license_id, purl=None, cpe=None, commit=None, url=None, supplier=None, ref=None):
    c = {"type": "library", "bom-ref": ref or name, "name": name, "version": version,
         "licenses": [{"expression": license_id}]}
    if supplier:
        c["supplier"] = {"name": supplier}
    if purl:
        c["purl"] = purl
    if cpe:
        c["cpe"] = cpe
    refs = []
    if url:
        refs.append({"type": "vcs", "url": url})
    if refs:
        c["externalReferences"] = refs
    if commit:
        c["properties"] = [{"name": "git:commit", "value": commit}]
    return c


def cert_components(files: list[pathlib.Path]) -> list[dict]:
    out = []
    for f in files:
        if not f.exists():
            continue
        for b64 in re.findall(r"-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----", f.read_text(), re.S):
            der = base64.b64decode("".join(b64.split()))
            fp = hashlib.sha256(der).hexdigest()
            out.append({"type": "data", "bom-ref": f"cert-{fp[:16]}", "name": f.stem,
                        "description": "TLS trust anchor (root certificate) built into the firmware",
                        "hashes": [{"alg": "SHA-256", "content": fp}]})
    return out


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--root", type=pathlib.Path, required=True)
    p.add_argument("--firmware", type=pathlib.Path, help="built image to hash (rtkbase.uf2)")
    p.add_argument("out", type=pathlib.Path)
    p.add_argument("certs", nargs="*", type=pathlib.Path)
    a = p.parse_args()
    root = a.root
    sdk = root / "lib/pico-sdk"
    mbed = sdk / "lib/mbedtls"
    tusb = sdk / "lib/tinyusb"
    iolib = root / "lib/ioLibrary_Driver"

    version = (root / "VERSION").read_text().strip()
    sdk_v = ".".join(grab(sdk / "pico_sdk_version.cmake", rf"set\(PICO_SDK_VERSION_{k} (\d+)\)")
                     for k in ("MAJOR", "MINOR", "REVISION"))
    mbed_v = grab(mbed / "include/mbedtls/build_info.h", r'#define MBEDTLS_VERSION_STRING\s+"([^"]+)"')
    tusb_v = ".".join(grab(tusb / "src/tusb_option.h", rf"#define TUSB_VERSION_{k}\s+(\d+)")
                      for k in ("MAJOR", "MINOR", "REVISION"))
    io_commit = git(iolib, "rev-parse", "HEAD")
    io_v = git(iolib, "describe", "--tags", "--always") or (io_commit or "unknown")[:7]
    def source(name: str) -> dict:
        return dict(line.split(": ", 1) for line in (root / "third_party" / name / "SOURCE").read_text().splitlines()
                    if ": " in line)

    jsmn = source("jsmn")
    slh = source("slhdsa-c")

    components = [
        component("pico-sdk", sdk_v, "BSD-3-Clause", f"pkg:github/raspberrypi/pico-sdk@{sdk_v}",
                  commit=git(sdk, "rev-parse", "HEAD"), url="https://github.com/raspberrypi/pico-sdk",
                  supplier="Raspberry Pi Ltd"),
        component("mbedtls", mbed_v, "Apache-2.0 OR GPL-2.0-or-later", f"pkg:github/Mbed-TLS/mbedtls@v{mbed_v}",
                  cpe=f"cpe:2.3:a:arm:mbed_tls:{mbed_v}:*:*:*:*:*:*:*", commit=git(mbed, "rev-parse", "HEAD"),
                  url="https://github.com/Mbed-TLS/mbedtls", supplier="Mbed TLS project"),
        component("tinyusb", tusb_v, "MIT", f"pkg:github/hathach/tinyusb@{tusb_v}",
                  commit=git(tusb, "rev-parse", "HEAD"), url="https://github.com/hathach/tinyusb"),
        component("ioLibrary_Driver", io_v, "MIT", f"pkg:github/Wiznet/ioLibrary_Driver@{io_commit or io_v}",
                  commit=io_commit, url="https://github.com/Wiznet/ioLibrary_Driver", supplier="WIZnet"),
        component("jsmn", jsmn["version"], jsmn["license"], f"pkg:github/zserge/jsmn@{jsmn['commit']}",
                  commit=jsmn["commit"], url=jsmn["url"]),
        component("slhdsa-c", slh["version"], slh["license"], f"pkg:github/pq-code-package/slhdsa-c@{slh['commit']}",
                  commit=slh["commit"], url=slh["url"], supplier="PQ Code Package"),
    ] + cert_components(a.certs)

    fw = {"type": "firmware", "bom-ref": "decipede", "name": "decipede", "version": version,
          "description": "RTK base station firmware for the RP2350 (W5500-EVB-Pico2) and the Unicore UM980",
          "licenses": [{"license": {"id": "BSD-3-Clause"}}],
          "purl": f"pkg:github/philippebourcier/decipede@{version}",
          "externalReferences": [{"type": "vcs", "url": "https://github.com/philippebourcier/decipede"},
                                 {"type": "security-contact",
                                  "url": "https://github.com/philippebourcier/decipede/security/advisories/new"}]}
    commit = git(root, "rev-parse", "HEAD")
    if commit:
        fw["properties"] = [{"name": "git:commit", "value": commit}]
    if a.firmware and a.firmware.exists():
        fw["hashes"] = [{"alg": "SHA-256", "content": hashlib.sha256(a.firmware.read_bytes()).hexdigest()}]

    bom = {"bomFormat": "CycloneDX", "specVersion": "1.5", "version": 1,
           "metadata": {"component": fw}, "components": components,
           "dependencies": [{"ref": "decipede", "dependsOn": [c["bom-ref"] for c in components]}]}
    text = json.dumps(bom, indent=2, sort_keys=False)
    bom = {"bomFormat": "CycloneDX", "specVersion": "1.5",
           "serialNumber": f"urn:uuid:{uuid.uuid5(uuid.NAMESPACE_URL, hashlib.sha256(text.encode()).hexdigest())}",
           **{k: v for k, v in bom.items() if k not in ("bomFormat", "specVersion")}}
    a.out.write_text(json.dumps(bom, indent=2) + "\n")
    print(f"SBOM: {a.out} ({len(components)} components)")


if __name__ == "__main__":
    main()
