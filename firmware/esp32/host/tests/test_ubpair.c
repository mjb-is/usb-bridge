// Unit tests for components/ubpair (identity, fingerprints, pairing codes
// and proofs) and the address helper of components/ubnode.
// Run: test_ubpair path/to/go_vectors.txt
#include "mbedtls/ecp.h"
#include "mbedtls/pem.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "testutil.h"
#include "ub_node.h"
#include "ub_pairing.h"
#include "ub_pwhash.h"

static const char *vectors;

// Splits `"a" "b"` into a and b.
static int two_quoted(const char *s, char *a, char *b)
{
    const char *p = strchr(s, '"');
    if (!p) {
        return -1;
    }
    const char *q = strchr(p + 1, '"');
    if (!q) {
        return -1;
    }
    memcpy(a, p + 1, (size_t)(q - p - 1));
    a[q - p - 1] = 0;
    p = strchr(q + 1, '"');
    if (!p) {
        return -1;
    }
    q = strchr(p + 1, '"');
    if (!q) {
        return -1;
    }
    memcpy(b, p + 1, (size_t)(q - p - 1));
    b[q - p - 1] = 0;
    return 0;
}

static void test_normalize_against_go(void)
{
    int n = 0;
    for (int i = 0;; i++) {
        const char *v = t_vector(vectors, "NORM", i);
        if (!v) {
            break;
        }
        char in[64], want[64], got[UB_CODE_CHARS + 1];
        CHECK_EQ(two_quoted(v, in, want), 0);
        int r = ub_pair_normalize(in, got);
        if (want[0] == 0) {
            CHECK_EQ(r, -1);
        } else {
            CHECK_EQ(r, 0);
            CHECK_STR(got, want);
        }
        n++;
    }
    CHECK_EQ(n, 6);
    char got[UB_CODE_CHARS + 1];
    CHECK_EQ(ub_pair_normalize("", got), -1);
    CHECK_EQ(ub_pair_normalize("7KQD-9MXA-3TRW-", got), 0);
    CHECK_EQ(ub_pair_normalize("7KQD-9MXA-3TR!", got), -1);
}

static void test_proofs_against_go(void)
{
    const char *sfp = "sha256:1111111111111111111111111111111111111111111111111111111111111111";
    const char *cfp = "sha256:2222222222222222222222222222222222222222222222222222222222222222";
    char p[65];
    CHECK_EQ(ub_pair_proof("7KQD-9MXA-3TRW", "client", sfp, cfp, p), 0);
    const char *want = t_vector(vectors, "CLIENT", 0);
    CHECK(want != NULL);
    if (want) {
        CHECK_STR(p, want);
    }
    CHECK_EQ(ub_pair_proof("7kqd9mxa3trw", "server", sfp, cfp, p), 0);
    want = t_vector(vectors, "SERVER", 0);
    CHECK(want != NULL);
    if (want) {
        CHECK_STR(p, want);
        CHECK(ub_pair_equal(p, want));
    }
    CHECK(!ub_pair_equal(p, "00"));
    CHECK(!ub_pair_equal(p, ""));
    CHECK_EQ(ub_pair_proof("short", "client", sfp, cfp, p), -1);
}

static void test_identity(void)
{
    CHECK_EQ(ub_rng_init(), 0);
    ub_identity_t id;
    CHECK_EQ(ub_identity_generate(&id), 0);
    CHECK_EQ(ub_identity_make_cert(&id, "espfake"), 0);
    CHECK_EQ(strlen(id.fp), 71);
    CHECK(strncmp(id.fp, "sha256:", 7) == 0);
    // The fingerprint is the SHA-256 of the 91 byte P-256 SubjectPublicKeyInfo.
    uint8_t spki[200];
    int n = mbedtls_pk_write_pubkey_der(&id.key, spki, sizeof(spki));
    CHECK_EQ(n, 91);
    char fp[UB_FP_LEN];
    ub_fp_from_spki(spki + sizeof(spki) - n, (size_t)n, fp);
    CHECK_STR(fp, id.fp);
    CHECK_EQ(id.cert.pk_raw.len, 91);
    char sfp[20];
    ub_short_fp(id.fp, sfp);
    CHECK_EQ(strlen(sfp), 19);
    CHECK_EQ(sfp[4], '-');
    // The certificate says what Go expects.
    char dn[128];
    mbedtls_x509_dn_gets(dn, sizeof(dn), &id.cert.subject);
    CHECK_STR(dn, "CN=espfake, O=usb-bridge node");
    CHECK_EQ(id.cert.version, 3);

    // Key round trip through DER keeps the fingerprint.
    uint8_t der[256];
    int dl = ub_identity_key_der(&id, der, sizeof(der));
    CHECK(dl > 0);
    ub_identity_t id2;
    CHECK_EQ(ub_identity_load_key(&id2, der, (size_t)dl), 0);
    CHECK_EQ(ub_identity_make_cert(&id2, "espfake"), 0);
    CHECK_STR(id2.fp, id.fp);

    // Derived secrets: stable per key, formatted, different per label.
    char s1[32], s2[32], s3[32];
    CHECK_EQ(ub_identity_secret(&id, "usb-bridge setup network v1", s1, 3), 0);
    CHECK_EQ(ub_identity_secret(&id2, "usb-bridge setup network v1", s2, 3), 0);
    CHECK_EQ(ub_identity_secret(&id, "other", s3, 3), 0);
    CHECK_STR(s1, s2);
    CHECK(strcmp(s1, s3) != 0);
    CHECK_EQ(strlen(s1), 14);
    CHECK(s1[4] == '-' && s1[9] == '-');
    for (int i = 0; s1[i]; i++) {
        CHECK(s1[i] == '-' || strchr("23456789abcdefghjkmnpqrstuvwxyz", s1[i]) != NULL);
    }

    // The web page certificate: same key, names as SANs, parses.
    uint8_t wc[1024];
    char sha[65];
    const char *names[] = {"espfake", "espfake.local", "usb-bridge-a1b2c3.local"};
    const uint8_t ips[2][4] = {{192, 168, 0, 85}, {192, 168, 4, 1}};
    int wl = ub_identity_web_cert(&id, "espfake", names, 3, ips, 2, wc, sizeof(wc), sha);
    CHECK(wl > 0);
    CHECK_EQ(strlen(sha), 64);
    mbedtls_x509_crt wcrt;
    mbedtls_x509_crt_init(&wcrt);
    CHECK_EQ(mbedtls_x509_crt_parse_der(&wcrt, wc, (size_t)wl), 0);
    char wfp[UB_FP_LEN];
    ub_fp_from_spki(wcrt.pk_raw.p, wcrt.pk_raw.len, wfp);
    CHECK_STR(wfp, id.fp);
    int sans = 0, found_local = 0;
    for (mbedtls_x509_sequence *s = &wcrt.subject_alt_names; s && s->buf.p; s = s->next) {
        sans++;
        found_local |= s->buf.len == strlen("espfake.local") && memcmp(s->buf.p, "espfake.local", s->buf.len) == 0;
    }
    CHECK_EQ(sans, 5);
    CHECK(found_local);
    // The IP addresses parse back as IP SANs.
    int found_ip = 0;
    for (mbedtls_x509_sequence *s = &wcrt.subject_alt_names; s && s->buf.p; s = s->next) {
        mbedtls_x509_subject_alternative_name san;
        if (mbedtls_x509_parse_subject_alt_name(&s->buf, &san) == 0) {
            if (san.type == MBEDTLS_X509_SAN_IP_ADDRESS && san.san.unstructured_name.len == 4 &&
                memcmp(san.san.unstructured_name.p, ips[0], 4) == 0) {
                found_ip = 1;
            }
            mbedtls_x509_free_subject_alt_name(&san);
        }
    }
    CHECK(found_ip);

    // Checking a certificate and key for the page.
    uint8_t kder[256];
    int kl = ub_identity_key_der(&id, kder, sizeof(kder));
    ub_cert_info_t ci;
    char cerr[160];
    CHECK_EQ(ub_check_cert_key(wc, (size_t)wl, kder, (size_t)kl, 1767225600LL /* 2026 */, &ci, cerr, sizeof(cerr)), 0);
    CHECK_STR(ci.subject, "espfake");
    CHECK_STR(ci.expires, "2049-12-31");
    CHECK_STR(ci.sha256, sha);
    CHECK_EQ(ub_check_cert_key(wc, (size_t)wl, kder, (size_t)kl, 0, &ci, cerr, sizeof(cerr)), 0); // clock unknown
    CHECK_EQ(ub_check_cert_key(wc, (size_t)wl, kder, (size_t)kl, 2556144000LL /* 2051 */, &ci, cerr, sizeof(cerr)), -1);
    CHECK(strstr(cerr, "expired") != NULL);
    ub_identity_t other;
    CHECK_EQ(ub_identity_generate(&other), 0);
    uint8_t oder[256];
    int ol = ub_identity_key_der(&other, oder, sizeof(oder));
    CHECK_EQ(ub_check_cert_key(wc, (size_t)wl, oder, (size_t)ol, 0, &ci, cerr, sizeof(cerr)), -1);
    CHECK(strstr(cerr, "does not belong") != NULL);
    CHECK_EQ(ub_check_cert_key((const uint8_t *)"junk", 5, kder, (size_t)kl, 0, &ci, cerr, sizeof(cerr)), -1);
    ub_identity_free(&other);
    mbedtls_x509_crt_free(&wcrt);

    // A CA certificate for MQTT over TLS: PEM only, dates checked.
    {
        char pem[1024];
        size_t pl = 0;
        CHECK_EQ(mbedtls_pem_write_buffer("-----BEGIN CERTIFICATE-----\n", "-----END CERTIFICATE-----\n", wc, (size_t)wl,
                                          (unsigned char *)pem, sizeof(pem), &pl), 0);
        ub_ca_info_t ca;
        CHECK_EQ(ub_check_ca((const uint8_t *)pem, pl, 1767225600LL, &ca, cerr, sizeof(cerr)), 0); // pl counts the NUL
        CHECK_STR(ca.subject, "espfake");
        CHECK_STR(ca.expires, "2049-12-31");
        CHECK_EQ(ca.count, 1);
        CHECK_EQ(ub_check_ca((const uint8_t *)pem, pl, 0, &ca, cerr, sizeof(cerr)), 0); // clock unknown
        CHECK_EQ(ub_check_ca((const uint8_t *)pem, pl, 2556144000LL, &ca, cerr, sizeof(cerr)), -1);
        CHECK(strstr(cerr, "expired") != NULL);
        CHECK_EQ(ub_check_ca((const uint8_t *)"junk", 5, 0, &ca, cerr, sizeof(cerr)), -1);
        CHECK(strstr(cerr, "not a PEM") != NULL);
        // The text without its NUL counted is refused, not read past its end.
        CHECK_EQ(ub_check_ca((const uint8_t *)pem, pl - 1, 0, &ca, cerr, sizeof(cerr)), -1);
        // A key is not a certificate.
        static const char keytxt[] = "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n";
        CHECK_EQ(ub_check_ca((const uint8_t *)keytxt, sizeof(keytxt), 0, &ca, cerr, sizeof(cerr)), -1);
    }

    ub_identity_free(&id2);
    ub_identity_free(&id);

    // Another curve is refused.
    mbedtls_pk_context k;
    mbedtls_pk_init(&k);
    CHECK_EQ(mbedtls_pk_setup(&k, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)), 0);
    CHECK_EQ(mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP384R1, mbedtls_pk_ec(k), ub_rng, NULL), 0);
    dl = mbedtls_pk_write_key_der(&k, der, sizeof(der));
    CHECK(dl > 0);
    ub_identity_t id3;
    CHECK(ub_identity_load_key(&id3, der + sizeof(der) - dl, (size_t)dl) != 0);
    ub_identity_free(&id3);
    mbedtls_pk_free(&k);
    // Garbage is refused.
    memset(der, 0x30, 40);
    CHECK(ub_identity_load_key(&id3, der, 40) != 0);
    ub_identity_free(&id3);
}

static void test_split_host_port(void)
{
    char h[64];
    int p;
    CHECK_EQ(ub_split_host_port("home", 3241, h, sizeof(h), &p), 0);
    CHECK_STR(h, "home");
    CHECK_EQ(p, 3241);
    CHECK_EQ(ub_split_host_port("192.0.2.10:3251", 3241, h, sizeof(h), &p), 0);
    CHECK_STR(h, "192.0.2.10");
    CHECK_EQ(p, 3251);
    CHECK_EQ(ub_split_host_port("[fe80::1]:99", 3241, h, sizeof(h), &p), 0);
    CHECK_STR(h, "fe80::1");
    CHECK_EQ(p, 99);
    CHECK_EQ(ub_split_host_port("fe80::1", 3241, h, sizeof(h), &p), 0);
    CHECK_STR(h, "fe80::1");
    CHECK_EQ(p, 3241);
    CHECK_EQ(ub_split_host_port("home:0", 3241, h, sizeof(h), &p), -1);
    CHECK_EQ(ub_split_host_port("home:70000", 3241, h, sizeof(h), &p), -1);
    CHECK_EQ(ub_split_host_port("home:x", 3241, h, sizeof(h), &p), -1);
    CHECK_EQ(ub_split_host_port(":3241", 3241, h, sizeof(h), &p), -1);
    CHECK_EQ(ub_split_host_port("[::1", 3241, h, sizeof(h), &p), -1);
    CHECK_EQ(ub_split_host_port("[::1]x", 3241, h, sizeof(h), &p), -1);
}

static int64_t fake_clock;
static int64_t fake_now(void) { return fake_clock; }

// Issued codes follow Go's pairing.Codes rules.
static void test_codes(void)
{
    CHECK_EQ(ub_rng_init(), 0);
    const char *sfp = "sha256:1111111111111111111111111111111111111111111111111111111111111111";
    const char *cfp = "sha256:2222222222222222222222222222222222222222222222222222222222222222";
    ub_codes_t c;
    ub_codes_init(&c);
    c.now = fake_now;
    fake_clock = 1000;
    char disp[UB_CODE_DISPLAY], code[UB_CODE_CHARS + 1], norm[UB_CODE_CHARS + 1], good[65];
    int valid;
    const char *err = NULL;
    CHECK_EQ(ub_codes_active(&c, disp, &valid), 0);
    CHECK_EQ(ub_codes_check(&c, "10.0.0.1", "x", sfp, cfp, code, &err), -1);
    CHECK(strstr(err, "no active pairing code") != NULL);

    CHECK_EQ(ub_codes_issue(&c, disp, &valid), 0);
    CHECK_EQ(valid, 600);
    CHECK_EQ(strlen(disp), 14);
    CHECK(disp[4] == '-' && disp[9] == '-');
    CHECK_EQ(ub_pair_normalize(disp, norm), 0);
    ub_pair_proof(norm, "client", sfp, cfp, good);

    // Three wrong proofs from one address use up that address only.
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(ub_codes_check(&c, "10.0.0.1", "00", sfp, cfp, code, &err), -1);
        CHECK_STR(err, "pairing code does not match");
    }
    CHECK_EQ(ub_codes_check(&c, "10.0.0.1", good, sfp, cfp, code, &err), -1);
    CHECK_STR(err, "too many wrong pairing attempts from this address");
    // Another address still can, and the code is then used up.
    fake_clock += 599;
    CHECK_EQ(ub_codes_active(&c, disp, &valid), 1);
    CHECK_EQ(valid, 1);
    CHECK_EQ(ub_codes_check(&c, "10.0.0.2", good, sfp, cfp, code, &err), 0);
    CHECK_STR(code, norm);
    CHECK_EQ(ub_codes_check(&c, "10.0.0.2", good, sfp, cfp, code, &err), -1);

    // Expiry, and ten failures in total burn the code.
    CHECK_EQ(ub_codes_issue(&c, disp, &valid), 0);
    fake_clock += 601;
    CHECK_EQ(ub_codes_active(&c, disp, &valid), 0);
    CHECK_EQ(ub_codes_issue(&c, disp, &valid), 0);
    CHECK_EQ(ub_pair_normalize(disp, norm), 0);
    ub_pair_proof(norm, "client", sfp, cfp, good);
    for (int i = 0; i < 10; i++) {
        char ip[16];
        snprintf(ip, sizeof(ip), "10.0.1.%d", i);
        CHECK_EQ(ub_codes_check(&c, ip, "00", sfp, cfp, code, &err), -1);
    }
    CHECK_EQ(ub_codes_check(&c, "10.0.2.1", good, sfp, cfp, code, &err), -1);
    CHECK(strstr(err, "no active pairing code") != NULL);
}

static void hex32(const uint8_t *b, char out[65])
{
    for (int i = 0; i < 32; i++) {
        snprintf(out + 2 * i, 3, "%02x", b[i]);
    }
}

// PBKDF2 against RFC 7914 section 11 (first 32 bytes), and the stored form.
static void test_pwhash(void)
{
    uint8_t dk[32];
    char hx[65];
    CHECK_EQ(ub_pbkdf2_sha256((const uint8_t *)"passwd", 6, (const uint8_t *)"salt", 4, 1, dk), 0);
    hex32(dk, hx);
    CHECK_STR(hx, "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc");
    CHECK_EQ(ub_pbkdf2_sha256((const uint8_t *)"Password", 8, (const uint8_t *)"NaCl", 4, 80000, dk), 0);
    hex32(dk, hx);
    CHECK_STR(hx, "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56");

    char h1[UB_PWHASH_LEN], h2[UB_PWHASH_LEN];
    CHECK_EQ(ub_pwhash_make("correct horse", h1), 0);
    CHECK_EQ(ub_pwhash_make("correct horse", h2), 0);
    CHECK(strncmp(h1, "pbkdf2-sha256$10000$", 20) == 0);
    CHECK(strcmp(h1, h2) != 0); // salted
    CHECK_EQ(ub_pwhash_check("correct horse", h1), 1);
    CHECK_EQ(ub_pwhash_check("correct horsf", h1), 0);
    CHECK_EQ(ub_pwhash_check("", h1), 0);
    CHECK_EQ(ub_pwhash_check("correct horse", "pbkdf2-sha256$0$00$00"), 0);
    CHECK_EQ(ub_pwhash_check("correct horse", "garbage"), 0);
    h1[strlen(h1) - 1] ^= 1;
    CHECK_EQ(ub_pwhash_check("correct horse", h1), 0);
}

int main(int argc, char **argv)
{
    vectors = argc > 1 ? argv[1] : "go_vectors.txt";
    RUN(test_normalize_against_go);
    RUN(test_proofs_against_go);
    RUN(test_identity);
    RUN(test_split_host_port);
    RUN(test_codes);
    RUN(test_pwhash);
    return t_summary("test_ubpair");
}
