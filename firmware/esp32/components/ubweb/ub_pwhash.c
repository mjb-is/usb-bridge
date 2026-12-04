// Web page password hashes, see ub_pwhash.h.
#include "ub_pwhash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/md.h"
#include "ub_pairing.h"

int ub_pbkdf2_sha256(const uint8_t *pw, size_t pwlen, const uint8_t *salt, size_t saltlen, unsigned iter,
                     uint8_t out[32])
{
    if (iter == 0) {
        return -1;
    }
    mbedtls_md_context_t md;
    mbedtls_md_init(&md);
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t u[32];
    static const uint8_t block1[4] = {0, 0, 0, 1};
    int rc = -1;
    if (info == NULL || mbedtls_md_setup(&md, info, 1) != 0 || mbedtls_md_hmac_starts(&md, pw, pwlen) != 0) {
        goto out;
    }
    // U1 = HMAC(pw, salt || INT(1)); Ui = HMAC(pw, Ui-1); T = U1 ^ ... ^ Uc
    if (mbedtls_md_hmac_update(&md, salt, saltlen) != 0 || mbedtls_md_hmac_update(&md, block1, 4) != 0 ||
        mbedtls_md_hmac_finish(&md, u) != 0) {
        goto out;
    }
    memcpy(out, u, 32);
    for (unsigned i = 1; i < iter; i++) {
        if (mbedtls_md_hmac_reset(&md) != 0 || mbedtls_md_hmac_update(&md, u, 32) != 0 ||
            mbedtls_md_hmac_finish(&md, u) != 0) {
            goto out;
        }
        for (int j = 0; j < 32; j++) {
            out[j] ^= u[j];
        }
    }
    rc = 0;
out:
    memset(u, 0, sizeof(u));
    mbedtls_md_free(&md);
    return rc;
}

static void to_hex(const uint8_t *b, size_t n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[b[i] >> 4];
        out[2 * i + 1] = hx[b[i] & 15];
    }
    out[2 * n] = 0;
}

static int from_hex(const char *s, size_t n, uint8_t *out)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) {
            return -1;
        }
        out[i] = (uint8_t)v;
    }
    return 0;
}

int ub_pwhash_make(const char *pw, char out[UB_PWHASH_LEN])
{
    uint8_t salt[16], dk[32];
    if (ub_rng(NULL, salt, sizeof(salt)) != 0 ||
        ub_pbkdf2_sha256((const uint8_t *)pw, strlen(pw), salt, sizeof(salt), UB_PWHASH_ITER, dk) != 0) {
        return -1;
    }
    char sh[33], dh[65];
    to_hex(salt, sizeof(salt), sh);
    to_hex(dk, sizeof(dk), dh);
    memset(dk, 0, sizeof(dk));
    snprintf(out, UB_PWHASH_LEN, "pbkdf2-sha256$%u$%s$%s", (unsigned)UB_PWHASH_ITER, sh, dh);
    return 0;
}

int ub_pwhash_check(const char *pw, const char *stored)
{
    const char *p = stored;
    const char *prefix = "pbkdf2-sha256$";
    if (strncmp(p, prefix, strlen(prefix)) != 0) {
        return 0;
    }
    p += strlen(prefix);
    char *end;
    unsigned long iter = strtoul(p, &end, 10);
    if (*end != '$' || iter == 0 || iter > 1000000) {
        return 0;
    }
    p = end + 1;
    const char *d = strchr(p, '$');
    if (d == NULL || (d - p) != 32 || strlen(d + 1) != 64) {
        return 0;
    }
    uint8_t salt[16], want[32], got[32];
    if (from_hex(p, 16, salt) != 0 || from_hex(d + 1, 32, want) != 0) {
        return 0;
    }
    if (ub_pbkdf2_sha256((const uint8_t *)pw, strlen(pw), salt, sizeof(salt), (unsigned)iter, got) != 0) {
        return 0;
    }
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) {
        diff |= (uint8_t)(got[i] ^ want[i]);
    }
    memset(got, 0, sizeof(got));
    return diff == 0;
}
