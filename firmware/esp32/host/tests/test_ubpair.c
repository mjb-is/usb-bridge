// Unit tests for components/ubpair (identity, fingerprints, pairing codes
// and proofs) and the address helper of components/ubnode.
// Run: test_ubpair path/to/go_vectors.txt
#include "mbedtls/ecp.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "testutil.h"
#include "ub_node.h"
#include "ub_pairing.h"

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

int main(int argc, char **argv)
{
    vectors = argc > 1 ? argv[1] : "go_vectors.txt";
    RUN(test_normalize_against_go);
    RUN(test_proofs_against_go);
    RUN(test_identity);
    RUN(test_split_host_port);
    return t_summary("test_ubpair");
}
