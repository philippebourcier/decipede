#!/usr/bin/env python3
"""Sign or verify the JSON documents the firmware downloads (config.json and
the firmware manifest).

    sign_json.py keygen KEY.pem
    sign_json.py sign -k KEY.pem [--hw ID] [--issued N|none] IN.json [-o OUT.json]
    sign_json.py verify -p KEY.pub.pem [--hw ID] FILE.json

A signed document is ordinary JSON with two top-level members, both required
by the firmware:
  "sig"     ECDSA P-384 signature (base64 DER)
  "sig_pq"  SLH-DSA-SHA2-192s signature (FIPS 205, base64): post-quantum,
            and safe as long as SHA-2 is, whatever happens to elliptic curves
Both sign the SHA-384 digest of the file's exact bytes with the two values
emptied ("sig":"", "sig_pq":""). The firmware checks it the same way, so the
file must be served byte for byte as written here: edit the unsigned source,
then sign again.

sign adds two members the firmware checks in config.json:
  "issued"  Unix time (default: now). A station refuses a config older than
            the last one it accepted, so an old config can't be replayed.
  "hw"      only with --hw: the config is accepted by that station only.

keygen writes KEY.pem (both private keys, mode 600: keep it offline and backed
up) and KEY.pub.pem, the two public keys a build embeds (UPDATE_PUBKEY in
provision/*.env).

Only the openssl command-line tool (3.5 or later, for SLH-DSA) is needed.
"""
import argparse
import base64
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

SIG_MEMBERS = ("sig", "sig_pq")
SLH_ALG = "SLH-DSA-SHA2-192s"
SLH_SPKI_PREFIX = bytes.fromhex("3040300b0609608648016503040316033100")


def openssl(*args: str, data: bytes | None = None) -> bytes:
    r = subprocess.run(["openssl", *args], input=data, capture_output=True)
    if r.returncode != 0:
        sys.exit(f"openssl {args[0]} failed: {r.stderr.decode(errors='replace').strip()}")
    return r.stdout


def sig_spans(text: str) -> dict[str, tuple[int, int]]:
    """Start and end of the top-level "sig" and "sig_pq" string values (inside
    the quotes), found the way the firmware's JSON parser sees them."""
    spans = {}
    i, depth, n = 0, 0, len(text)
    expect_key = False
    while i < n:
        c = text[i]
        if c == '"':
            j = i + 1
            while j < n and text[j] != '"':
                j += 2 if text[j] == "\\" else 1
            name = text[i + 1:j]
            if depth == 1 and expect_key and name in SIG_MEMBERS:
                k = j + 1
                while k < n and text[k] in " \t\r\n:":
                    k += 1
                if k < n and text[k] == '"':
                    e = k + 1
                    while e < n and text[e] != '"':
                        e += 2 if text[e] == "\\" else 1
                    spans.setdefault(name, (k + 1, e))
                    i = e + 1
                    expect_key = False
                    continue
            expect_key = False
            i = j + 1
            continue
        if c in "{[":
            depth += 1
            expect_key = c == "{" and depth == 1
        elif c in "}]":
            depth -= 1
        elif c == "," and depth == 1:
            expect_key = True
        i += 1
    return spans


def pem_blocks(path: str, kind: str) -> list[str]:
    text = pathlib.Path(path).read_text()
    return re.findall(rf"-----BEGIN {kind}-----.*?-----END {kind}-----\n?", text, re.S)


def is_slh(spki_der: bytes) -> bool:
    return spki_der.startswith(SLH_SPKI_PREFIX)


def split_keys(path: str, private: bool, tmp: pathlib.Path) -> tuple[str, str]:
    """Write the ECDSA and SLH-DSA keys of a key file to separate files in
    tmp; return their paths (ECDSA, SLH-DSA)."""
    kind = "PRIVATE KEY" if private else "PUBLIC KEY"
    files = {}
    for n, block in enumerate(pem_blocks(path, kind)):
        f = tmp / f"k{n}.pem"
        f.write_text(block)
        args = ["pkey", "-in", str(f), "-pubout", "-outform", "DER"] if private else \
               ["pkey", "-pubin", "-in", str(f), "-outform", "DER"]
        files["slh" if is_slh(openssl(*args)) else "ec"] = str(f)
    if set(files) != {"ec", "slh"}:
        sys.exit(f"{path}: needs an ECDSA P-384 and an {SLH_ALG} {kind.lower()} (sign_json.py keygen)")
    return files["ec"], files["slh"]


def cmd_keygen(a: argparse.Namespace) -> None:
    key = pathlib.Path(a.key)
    pub = key.with_suffix(".pub.pem")
    if key.exists():
        sys.exit(f"{key} exists: not overwriting a signing key")
    ec = openssl("genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-384")
    slh = openssl("genpkey", "-algorithm", SLH_ALG)
    old = os.umask(0o077)
    try:
        key.write_bytes(ec + slh)
    finally:
        os.umask(old)
    ec_pub = openssl("pkey", "-pubout", data=ec)
    slh_pub = openssl("pkey", "-pubout", data=slh)
    pub.write_bytes(ec_pub + slh_pub)
    der = openssl("pkey", "-pubout", "-outform", "DER", data=ec) + \
        openssl("pkey", "-pubout", "-outform", "DER", data=slh)
    print(f"private key: {key} (ECDSA P-384 + {SLH_ALG}; keep it offline, with a backup)")
    print(f"public key:  {pub} (UPDATE_PUBKEY={pub} in provision/device.env)")
    print(f"key id:      {hashlib.sha256(der).hexdigest()[:8]} (\"security.keys\" in /status.json)")


def cmd_sign(a: argparse.Namespace) -> None:
    src = pathlib.Path(a.input)
    try:
        doc = json.loads(src.read_text())
    except ValueError as e:
        sys.exit(f"{src}: invalid JSON: {e}")
    if not isinstance(doc, dict):
        sys.exit(f"{src}: the top level must be an object")
    for m in SIG_MEMBERS:
        doc.pop(m, None)
    if a.hw:
        doc["hw"] = a.hw.lower()
    if a.issued != "none":
        doc["issued"] = int(time.time()) if a.issued is None else int(a.issued)
    for m in SIG_MEMBERS:
        doc[m] = ""  # last members, signed empty
    text = json.dumps(doc, indent=2) + "\n"
    digest = hashlib.sha384(text.encode()).digest()
    with tempfile.TemporaryDirectory() as d:
        tmp = pathlib.Path(d)
        ec, slh = split_keys(a.key, True, tmp)
        (tmp / "digest").write_bytes(digest)
        sigs = {
            "sig": openssl("dgst", "-sha384", "-sign", ec, data=text.encode()),
            "sig_pq": openssl("pkeyutl", "-sign", "-rawin", "-inkey", slh, "-in", str(tmp / "digest")),
        }
    spans = sig_spans(text)
    for m in sorted(SIG_MEMBERS, key=lambda m: spans[m][0], reverse=True):
        start, end = spans[m]
        text = text[:start] + base64.b64encode(sigs[m]).decode() + text[end:]
    out = pathlib.Path(a.output or a.input)
    out.write_text(text)
    print(f"signed {out}" + (f" for {doc['hw']}" if a.hw else "") +
          (f", issued {doc['issued']}" if "issued" in doc else ""))


def cmd_verify(a: argparse.Namespace) -> None:
    text = pathlib.Path(a.input).read_bytes().decode()
    spans = sig_spans(text)
    missing = [m for m in SIG_MEMBERS if m not in spans]
    if missing:
        sys.exit(f"{a.input}: no top-level " + " or ".join(f'"{m}"' for m in missing) + " string")
    (s0, e0), (s1, e1) = sorted(spans.values())
    body = (text[:s0] + text[e0:s1] + text[e1:]).encode()
    with tempfile.TemporaryDirectory() as d:
        tmp = pathlib.Path(d)
        ec, slh = split_keys(a.pub, False, tmp)
        for m in SIG_MEMBERS:
            start, end = spans[m]
            (tmp / m).write_bytes(base64.b64decode(text[start:end], validate=True))
        (tmp / "digest").write_bytes(hashlib.sha384(body).digest())
        ok_ec = subprocess.run(["openssl", "dgst", "-sha384", "-verify", ec, "-signature", str(tmp / "sig")],
                               input=body, capture_output=True).returncode == 0
        ok_pq = subprocess.run(["openssl", "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey", slh,
                                "-in", str(tmp / "digest"), "-sigfile", str(tmp / "sig_pq")],
                               capture_output=True).returncode == 0
    if not (ok_ec and ok_pq):
        bad = [n for n, ok in (("ECDSA", ok_ec), ("SLH-DSA", ok_pq)) if not ok]
        sys.exit(f"{a.input}: BAD signature ({', '.join(bad)})")
    doc = json.loads(text)
    if a.hw and doc.get("hw", a.hw.lower()) != a.hw.lower():
        sys.exit(f"{a.input}: signed for station {doc['hw']}, not {a.hw}")
    print(f"{a.input}: signatures OK" + (f", hw {doc['hw']}" if "hw" in doc else "") +
          (f", issued {doc['issued']}" if "issued" in doc else ""))


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    k = sub.add_parser("keygen", help="create a signing key pair (ECDSA P-384 + SLH-DSA)")
    k.add_argument("key", help="private key file to create (KEY.pem); the public keys go to KEY.pub.pem")
    s = sub.add_parser("sign", help="sign a JSON document")
    s.add_argument("-k", "--key", required=True, help="private key file (KEY.pem)")
    s.add_argument("--hw", help="station hardware ID the config is for")
    s.add_argument("--issued", help="Unix time to record (default: now), or 'none'")
    s.add_argument("-o", "--output", help="output file (default: overwrite the input)")
    s.add_argument("input")
    v = sub.add_parser("verify", help="check a signed JSON document")
    v.add_argument("-p", "--pub", required=True, help="public key file (KEY.pub.pem)")
    v.add_argument("--hw", help="also check the document is for this station")
    v.add_argument("input")
    a = p.parse_args()
    {"keygen": cmd_keygen, "sign": cmd_sign, "verify": cmd_verify}[a.cmd](a)


if __name__ == "__main__":
    main()
