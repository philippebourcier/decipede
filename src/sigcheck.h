// Signed JSON documents (config.json, firmware manifest).
//
// A signed document has two top-level string members, both required:
//   "sig"     ECDSA P-384 signature (base64 DER)
//   "sig_pq"  SLH-DSA-SHA2-192s signature (FIPS 205, base64), post-quantum
// Both sign the SHA-384 digest of the document's exact bytes with the two
// values emptied ("sig":"", "sig_pq":""), with the same key pair: a forger
// has to break both. tools/sign_json.py writes and checks them. The key pairs
// are embedded at build time from provision/*.env:
//   UPDATE_PUBKEY  (up to 2, for rotation) sign firmware manifests and configs;
//   CONFIG_PUBKEY  (optional, up to 2) sign configs only, so a config server
//                  can hold one online without being able to sign firmware.
// UPDATE_PUBKEY=insecure-none turns the check off (development only).
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "json_util.h"

// Largest signed document the firmware downloads: the SLH-DSA signature
// alone is 21.6 KB of base64.
#define SIGNED_DOC_MAX (24 * 1024)

typedef enum {
    SIG_FOR_CONFIG,    // config.json: update or config keys
    SIG_FOR_MANIFEST,  // firmware manifest: update keys only
} sig_use_t;

typedef enum {
    SIG_OK,       // valid signatures from an embedded key pair
    SIG_OFF,      // signing disabled in this build: accepted unchecked
    SIG_MISSING,  // no top-level "sig" or "sig_pq" string
    SIG_BAD,      // signatures don't verify with any embedded key pair
} sig_result_t;

// doc must have been parsed from js[0..len). Core 0 only.
sig_result_t sig_check_json(const char *js, size_t len, const json_doc_t *doc, sig_use_t use);
const char *sig_result_name(sig_result_t r);
// "on" or "off" (UPDATE_PUBKEY=insecure-none).
const char *sig_mode(void);
// First 8 hex digits of the SHA-256 of each key pair's two public keys (DER,
// ECDSA then SLH-DSA), comma-separated (tools/sign_json.py keygen prints the
// same id).
const char *sig_key_ids(void);
// Same for the config-only keys ("" without CONFIG_PUBKEY).
const char *sig_config_key_ids(void);
