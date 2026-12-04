// Password hashes for the web page: PBKDF2-HMAC-SHA256 with a random salt,
// stored as "pbkdf2-sha256$<iterations>$<salt hex>$<hash hex>". Portable
// (mbedTLS only), tested on Linux.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UB_PWHASH_LEN 160
#define UB_PWHASH_ITER 10000

// One 32 byte block of PBKDF2-HMAC-SHA256. Returns 0 or -1.
int ub_pbkdf2_sha256(const uint8_t *pw, size_t pwlen, const uint8_t *salt, size_t saltlen, unsigned iter,
                     uint8_t out[32]);

// Hashes pw with a fresh salt. Returns 0 or -1.
int ub_pwhash_make(const char *pw, char out[UB_PWHASH_LEN]);

// 1 when pw matches stored, else 0 (also for a malformed stored value).
int ub_pwhash_check(const char *pw, const char *stored);

#ifdef __cplusplus
}
#endif
