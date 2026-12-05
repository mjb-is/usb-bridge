// Node key, certificate, fingerprints, pairing codes and proofs.
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "mbedtls/asn1.h"
#include "mbedtls/ecp.h"
#include "mbedtls/md.h"
#include "mbedtls/oid.h"
#include "mbedtls/sha256.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"
#include "ub_pairing.h"

// ---- random numbers ----

static pthread_mutex_t rng_lock = PTHREAD_MUTEX_INITIALIZER;
static mbedtls_entropy_context entropy;
static mbedtls_ctr_drbg_context drbg;
static int rng_ready;

int ub_rng_init(void)
{
    pthread_mutex_lock(&rng_lock);
    int ret = 0;
    if (!rng_ready) {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        static const char pers[] = "usb-bridge-esp32";
        ret = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, (const unsigned char *)pers,
                                    sizeof(pers) - 1);
        if (ret == 0) {
            // TLS 1.3 in mbedTLS 3.x runs on PSA crypto.
            ret = psa_crypto_init() == PSA_SUCCESS ? 0 : -1;
        }
        rng_ready = ret == 0;
    }
    pthread_mutex_unlock(&rng_lock);
    return ret;
}

int ub_rng(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    pthread_mutex_lock(&rng_lock);
    int ret = mbedtls_ctr_drbg_random(&drbg, out, len);
    pthread_mutex_unlock(&rng_lock);
    return ret;
}

// ---- fingerprints ----

void ub_fp_from_spki(const uint8_t *spki, size_t len, char out[UB_FP_LEN])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t sum[32];
    mbedtls_sha256(spki, len, sum, 0);
    memcpy(out, "sha256:", 7);
    for (int i = 0; i < 32; i++) {
        out[7 + 2 * i] = hex[sum[i] >> 4];
        out[8 + 2 * i] = hex[sum[i] & 15];
    }
    out[7 + 64] = 0;
}

void ub_short_fp(const char *fp, char out[20])
{
    const char *h = strncmp(fp, "sha256:", 7) == 0 ? fp + 7 : fp;
    size_t n = strnlen(h, 16);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && i % 4 == 0) {
            out[o++] = '-';
        }
        out[o++] = h[i];
    }
    out[o] = 0;
}

// ---- identity ----

static int is_p256(mbedtls_pk_context *pk)
{
    return mbedtls_pk_get_type(pk) == MBEDTLS_PK_ECKEY &&
           mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(*pk)) == MBEDTLS_ECP_DP_SECP256R1;
}

int ub_identity_generate(ub_identity_t *id)
{
    memset(id, 0, sizeof(*id));
    mbedtls_pk_init(&id->key);
    mbedtls_x509_crt_init(&id->cert);
    int ret = mbedtls_pk_setup(&id->key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (ret != 0) {
        return ret;
    }
    return mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(id->key), ub_rng, NULL);
}

int ub_identity_load_key(ub_identity_t *id, const uint8_t *der, size_t len)
{
    memset(id, 0, sizeof(*id));
    mbedtls_pk_init(&id->key);
    mbedtls_x509_crt_init(&id->cert);
    int ret = mbedtls_pk_parse_key(&id->key, der, len, NULL, 0, ub_rng, NULL);
    if (ret != 0) {
        return ret;
    }
    if (!is_p256(&id->key)) {
        return MBEDTLS_ERR_PK_KEY_INVALID_FORMAT;
    }
    return 0;
}

int ub_identity_key_der(ub_identity_t *id, uint8_t *out, size_t cap)
{
    int n = mbedtls_pk_write_key_der(&id->key, out, cap);
    if (n <= 0) {
        return n < 0 ? n : -1;
    }
    // mbedTLS writes at the end of the buffer.
    memmove(out, out + cap - (size_t)n, (size_t)n);
    return n;
}

int ub_identity_make_cert(ub_identity_t *id, const char *name)
{
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509_crt_free(&id->cert);
    mbedtls_x509_crt_init(&id->cert);
    char dn[128];
    snprintf(dn, sizeof(dn), "CN=%s,O=usb-bridge node", name);
    uint8_t serial[15];
    int ret = ub_rng(NULL, serial, sizeof(serial));
    serial[0] &= 0x7f; // positive
    serial[0] |= 0x01; // and no leading zero byte
    if (ret == 0) {
        mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_subject_key(&w, &id->key);
        mbedtls_x509write_crt_set_issuer_key(&w, &id->key);
        ret = mbedtls_x509write_crt_set_subject_name(&w, dn);
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_issuer_name(&w, dn);
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof(serial));
    }
    if (ret == 0) {
        // The clock may not be set on the device; peers ignore the dates.
        ret = mbedtls_x509write_crt_set_validity(&w, "20250101000000", "20491231235959");
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1);
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_DIGITAL_SIGNATURE);
    }
    if (ret == 0) {
        mbedtls_asn1_sequence client = {0}, server = {0};
        server.buf.tag = MBEDTLS_ASN1_OID;
        server.buf.p = (unsigned char *)MBEDTLS_OID_SERVER_AUTH;
        server.buf.len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH);
        server.next = &client;
        client.buf.tag = MBEDTLS_ASN1_OID;
        client.buf.p = (unsigned char *)MBEDTLS_OID_CLIENT_AUTH;
        client.buf.len = MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH);
        ret = mbedtls_x509write_crt_set_ext_key_usage(&w, &server);
    }
    static uint8_t buf[1024];
    static pthread_mutex_t buf_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&buf_lock);
    if (ret == 0) {
        ret = mbedtls_x509write_crt_der(&w, buf, sizeof(buf), ub_rng, NULL);
        if (ret > 0) {
            ret = mbedtls_x509_crt_parse_der(&id->cert, buf + sizeof(buf) - ret, (size_t)ret);
        }
    }
    pthread_mutex_unlock(&buf_lock);
    mbedtls_x509write_crt_free(&w);
    if (ret == 0) {
        ub_fp_from_spki(id->cert.pk_raw.p, id->cert.pk_raw.len, id->fp);
    }
    return ret;
}

int ub_identity_web_cert(ub_identity_t *id, const char *name, const char *const *dns, int ndns,
                         const uint8_t (*ips)[4], int nips, uint8_t *out, size_t cap, char sha256_hex[65])
{
    static const char hex[] = "0123456789abcdef";
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    char dn[128];
    snprintf(dn, sizeof(dn), "CN=%s,O=usb-bridge web page", name);
    uint8_t serial[15];
    int ret = ub_rng(NULL, serial, sizeof(serial));
    serial[0] &= 0x7f;
    serial[0] |= 0x01;
    mbedtls_x509_san_list sans[8];
    if (ndns > 8) {
        ndns = 8;
    }
    if (nips < 0 || ndns + nips > 8) {
        nips = 8 - ndns;
    }
    memset(sans, 0, sizeof(sans));
    int ns = 0;
    for (int i = 0; i < ndns; i++, ns++) {
        sans[ns].node.type = MBEDTLS_X509_SAN_DNS_NAME;
        sans[ns].node.san.unstructured_name.p = (unsigned char *)dns[i];
        sans[ns].node.san.unstructured_name.len = strlen(dns[i]);
    }
    for (int i = 0; i < nips; i++, ns++) {
        sans[ns].node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
        sans[ns].node.san.unstructured_name.p = (unsigned char *)ips[i];
        sans[ns].node.san.unstructured_name.len = 4;
    }
    for (int i = 0; i + 1 < ns; i++) {
        sans[i].next = &sans[i + 1];
    }
    ndns = ns; // used below as "any SAN at all"
    if (ret == 0) {
        mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_subject_key(&w, &id->key);
        mbedtls_x509write_crt_set_issuer_key(&w, &id->key);
        ret = mbedtls_x509write_crt_set_subject_name(&w, dn);
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_issuer_name(&w, dn);
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof(serial));
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_validity(&w, "20250101000000", "20491231235959");
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1);
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_DIGITAL_SIGNATURE);
    }
    if (ret == 0) {
        mbedtls_asn1_sequence server = {0};
        server.buf.tag = MBEDTLS_ASN1_OID;
        server.buf.p = (unsigned char *)MBEDTLS_OID_SERVER_AUTH;
        server.buf.len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH);
        ret = mbedtls_x509write_crt_set_ext_key_usage(&w, &server);
    }
    if (ret == 0 && ndns > 0) {
        ret = mbedtls_x509write_crt_set_subject_alternative_name(&w, sans);
    }
    if (ret == 0) {
        ret = mbedtls_x509write_crt_der(&w, out, cap, ub_rng, NULL);
        if (ret > 0) {
            memmove(out, out + cap - (size_t)ret, (size_t)ret);
            uint8_t sum[32];
            mbedtls_sha256(out, (size_t)ret, sum, 0);
            for (int i = 0; i < 32; i++) {
                sha256_hex[2 * i] = hex[sum[i] >> 4];
                sha256_hex[2 * i + 1] = hex[sum[i] & 15];
            }
            sha256_hex[64] = 0;
        } else if (ret == 0) {
            ret = -1;
        }
    }
    mbedtls_x509write_crt_free(&w);
    return ret; // length (>0) or a negative error
}

static long long days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400;
    long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static long long x509_epoch(const mbedtls_x509_time *t)
{
    return days_from_civil(t->year, t->mon, t->day) * 86400LL + t->hour * 3600 + t->min * 60 + t->sec;
}

static void cn_of(const mbedtls_x509_name *n, char *out, size_t cap)
{
    out[0] = 0;
    for (; n; n = n->next) {
        if (MBEDTLS_OID_CMP(MBEDTLS_OID_AT_CN, &n->oid) == 0) {
            snprintf(out, cap, "%.*s", (int)n->val.len, (const char *)n->val.p);
            return;
        }
    }
}

int ub_check_cert_key(const uint8_t *cert, size_t cert_len, const uint8_t *key, size_t key_len, long long now,
                      ub_cert_info_t *info, char *err, size_t errcap)
{
    memset(info, 0, sizeof(*info));
    mbedtls_x509_crt crt;
    mbedtls_pk_context pk;
    mbedtls_x509_crt_init(&crt);
    mbedtls_pk_init(&pk);
    int rc = -1;
    if (mbedtls_x509_crt_parse(&crt, cert, cert_len) != 0) {
        snprintf(err, errcap, "the certificate does not parse (PEM, the device's certificate first, then its chain)");
        goto out;
    }
    if (mbedtls_pk_parse_key(&pk, key, key_len, NULL, 0, ub_rng, NULL) != 0) {
        snprintf(err, errcap, "the key does not parse (PEM, without a password)");
        goto out;
    }
    if (mbedtls_pk_check_pair(&crt.pk, &pk, ub_rng, NULL) != 0) {
        snprintf(err, errcap, "the key does not belong to the certificate");
        goto out;
    }
    long long from = x509_epoch(&crt.valid_from), to = x509_epoch(&crt.valid_to);
    if (now > 0 && now > to) {
        snprintf(err, errcap, "the certificate has expired (%04d-%02d-%02d)", crt.valid_to.year, crt.valid_to.mon,
                 crt.valid_to.day);
        goto out;
    }
    if (now > 0 && now + 86400 < from) {
        snprintf(err, errcap, "the certificate is not valid yet");
        goto out;
    }
    cn_of(&crt.subject, info->subject, sizeof(info->subject));
    cn_of(&crt.issuer, info->issuer, sizeof(info->issuer));
    snprintf(info->expires, sizeof(info->expires), "%04d-%02d-%02d", crt.valid_to.year, crt.valid_to.mon,
             crt.valid_to.day);
    info->expires_epoch = to;
    uint8_t sum[32];
    static const char hex[] = "0123456789abcdef";
    mbedtls_sha256(crt.raw.p, crt.raw.len, sum, 0);
    for (int i = 0; i < 32; i++) {
        info->sha256[2 * i] = hex[sum[i] >> 4];
        info->sha256[2 * i + 1] = hex[sum[i] & 15];
    }
    info->sha256[64] = 0;
    rc = 0;
out:
    mbedtls_x509_crt_free(&crt);
    mbedtls_pk_free(&pk);
    return rc;
}

int ub_check_ca(const uint8_t *pem, size_t len, long long now, ub_ca_info_t *info, char *err, size_t errcap)
{
    memset(info, 0, sizeof(*info));
    if (len < 2 || pem[len - 1] != 0 || strstr((const char *)pem, "-----BEGIN CERTIFICATE-----") == NULL) {
        snprintf(err, errcap, "that is not a PEM certificate (it starts with -----BEGIN CERTIFICATE-----)");
        return -1;
    }
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    int rc = -1;
    if (mbedtls_x509_crt_parse(&crt, pem, len) != 0) {
        snprintf(err, errcap, "the certificate does not parse (PEM text, only certificates, no keys)");
        goto out;
    }
    long long first_to = 0;
    for (const mbedtls_x509_crt *c = &crt; c; c = c->next) {
        long long from = x509_epoch(&c->valid_from), to = x509_epoch(&c->valid_to);
        info->count++;
        if (now > 0 && now > to) {
            snprintf(err, errcap, "a certificate has expired (%04d-%02d-%02d)", c->valid_to.year, c->valid_to.mon,
                     c->valid_to.day);
            goto out;
        }
        if (now > 0 && now + 86400 < from) {
            snprintf(err, errcap, "a certificate is not valid yet");
            goto out;
        }
        if (info->count == 1 || to < first_to) {
            first_to = to;
            snprintf(info->expires, sizeof(info->expires), "%04d-%02d-%02d", c->valid_to.year, c->valid_to.mon,
                     c->valid_to.day);
        }
        if (info->count == 1) {
            cn_of(&c->subject, info->subject, sizeof(info->subject));
            if (!info->subject[0]) {
                mbedtls_x509_dn_gets(info->subject, sizeof(info->subject), &c->subject);
            }
        }
    }
    rc = 0;
out:
    mbedtls_x509_crt_free(&crt);
    return rc;
}

int ub_identity_secret(ub_identity_t *id, const char *label, char *out, int groups)
{
    // Lower case letters and digits that cannot be mistaken for each other.
    static const char alpha[] = "23456789abcdefghjkmnpqrstuvwxyz";
    uint8_t der[256], mac[32];
    int dl = ub_identity_key_der(id, der, sizeof(der));
    if (dl <= 0 || groups < 1 || groups > 6) {
        return -1;
    }
    int r = mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), der, (size_t)dl,
                            (const unsigned char *)label, strlen(label), mac);
    memset(der, 0, sizeof(der));
    if (r != 0) {
        return -1;
    }
    int o = 0;
    for (int i = 0; i < groups * 4; i++) {
        if (i > 0 && i % 4 == 0) {
            out[o++] = '-';
        }
        out[o++] = alpha[mac[i] % (sizeof(alpha) - 1)];
    }
    out[o] = 0;
    memset(mac, 0, sizeof(mac));
    return 0;
}

void ub_identity_free(ub_identity_t *id)
{
    mbedtls_x509_crt_free(&id->cert);
    mbedtls_pk_free(&id->key);
}

// ---- pairing ----

static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

int ub_pair_normalize(const char *s, char out[UB_CODE_CHARS + 1])
{
    size_t n = 0;
    for (; *s; s++) {
        char c = *s;
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        if (c == '-' || c == ' ' || c == '\t') {
            continue;
        }
        if (c == 'I' || c == 'L') {
            c = '1';
        } else if (c == 'O') {
            c = '0';
        }
        if (c == 0 || strchr(alphabet, c) == NULL || n >= UB_CODE_CHARS) {
            return -1;
        }
        out[n++] = c;
    }
    if (n != UB_CODE_CHARS) {
        return -1;
    }
    out[n] = 0;
    return 0;
}

int ub_pair_proof(const char *code, const char *role, const char *server_fp, const char *client_fp, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    char norm[UB_CODE_CHARS + 1];
    if (ub_pair_normalize(code, norm) != 0) {
        return -1;
    }
    char msg[256];
    int n = snprintf(msg, sizeof(msg), "usb-bridge-pair-v1|%s|%s|%s", role, server_fp, client_fp);
    if (n < 0 || (size_t)n >= sizeof(msg)) {
        return -1;
    }
    uint8_t mac[32];
    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)norm, UB_CODE_CHARS,
                        (const unsigned char *)msg, (size_t)n, mac) != 0) {
        return -1;
    }
    for (int i = 0; i < 32; i++) {
        out[2 * i] = hex[mac[i] >> 4];
        out[2 * i + 1] = hex[mac[i] & 15];
    }
    out[64] = 0;
    return 0;
}

int ub_pair_equal(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) {
        return 0;
    }
    unsigned char d = 0;
    for (size_t i = 0; i < la; i++) {
        d |= (unsigned char)(a[i] ^ b[i]);
    }
    return d == 0;
}
