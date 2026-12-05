// Node identity, pairing proofs and the TLS client, with mbedTLS. Matches Go
// packages internal/identity, internal/pairing and internal/wire. See
// PROTOCOL.md sections 1, 2 and 4.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#ifdef __cplusplus
extern "C" {
#endif

// "sha256:" + 64 hex + NUL
#define UB_FP_LEN 72
#define UB_CODE_CHARS 12

// ---- random numbers ----

// One process wide DRBG, seeded from the platform entropy source. Safe to
// call from several threads.
int ub_rng_init(void);
int ub_rng(void *ctx, unsigned char *out, size_t len); // mbedTLS f_rng signature

// ---- identity ----

typedef struct {
    mbedtls_pk_context key;
    mbedtls_x509_crt cert;
    char fp[UB_FP_LEN];
} ub_identity_t;

// Generates a new P-256 key. Returns 0 or an mbedTLS error.
int ub_identity_generate(ub_identity_t *id);
// Loads a key from DER (PKCS#8 or SEC1) and refuses anything but P-256.
int ub_identity_load_key(ub_identity_t *id, const uint8_t *der, size_t len);
// Writes the key as DER (SEC1). Returns the length or a negative error.
int ub_identity_key_der(ub_identity_t *id, uint8_t *out, size_t cap);
// Builds the self signed certificate for name (and computes id->fp).
int ub_identity_make_cert(ub_identity_t *id, const char *name);
void ub_identity_free(ub_identity_t *id);
// A certificate for the web page with the node's key: CN name, the DNS
// names and IPv4 addresses as subject alternative names (8 in all), server
// use only. Writes DER to the start of out and its SHA-256 (what browsers
// show) as hex. Returns the length or a negative error.
int ub_identity_web_cert(ub_identity_t *id, const char *name, const char *const *dns, int ndns,
                         const uint8_t (*ips)[4], int nips, uint8_t *out, size_t cap, char sha256_hex[65]);
typedef struct {
    char subject[96];   // CN of the device's certificate
    char issuer[96];    // CN of its issuer
    char expires[12];   // YYYY-MM-DD
    long long expires_epoch;
    char sha256[65];    // of the device's certificate (what browsers show)
} ub_cert_info_t;

// Checks a certificate chain and key for the web page (PEM with the
// terminating NUL counted in the lengths, or DER): both parse, the key
// matches the first certificate, and it is valid at now (seconds since
// 1970; 0 when the clock is not known: dates are then not checked).
// Returns 0 and fills info, or -1 with a reason in err.
int ub_check_cert_key(const uint8_t *cert, size_t cert_len, const uint8_t *key, size_t key_len, long long now,
                      ub_cert_info_t *info, char *err, size_t errcap);

typedef struct {
    char subject[96];   // CN (or the whole name) of the first certificate
    char expires[12];   // YYYY-MM-DD, the earliest of them
    int count;          // certificates in the text
} ub_ca_info_t;

// Checks a CA certificate (or several) in PEM, the terminating NUL counted
// in len, for the broker trust of MQTT over TLS: every certificate parses
// and none has expired (dates are not checked while now is 0). Returns 0
// and fills info, or -1 with a reason in err.
int ub_check_ca(const uint8_t *pem, size_t len, long long now, ub_ca_info_t *info, char *err, size_t errcap);

// A secret derived from the node key for label (HMAC-SHA256): groups of 4
// lower case letters and digits joined by '-' (out needs groups * 5 bytes).
// Stays the same as long as the key does. Returns 0 or -1.
int ub_identity_secret(ub_identity_t *id, const char *label, char *out, int groups);

// "sha256:<hex>" of a SubjectPublicKeyInfo.
void ub_fp_from_spki(const uint8_t *spki, size_t len, char out[UB_FP_LEN]);
// First 16 hex digits in groups of 4.
void ub_short_fp(const char *fp, char out[20]);

// ---- pairing ----

// Canonical 12 character code, or -1 when s cannot be a code.
int ub_pair_normalize(const char *s, char out[UB_CODE_CHARS + 1]);
// HMAC-SHA256 proofs as lowercase hex (65 bytes with NUL). role is "client"
// or "server". Returns 0 or -1 for an invalid code.
int ub_pair_proof(const char *code, const char *role, const char *server_fp, const char *client_fp, char out[65]);
// Constant time comparison of two proofs.
int ub_pair_equal(const char *a, const char *b);

// ---- TLS client ----

typedef struct {
    int fd;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    const char *want_fp;      // pin, or NULL while pairing
    char peer_fp[UB_FP_LEN];  // set during the handshake
    int bad_key_type;         // the peer key was not P-256
    int pin_mismatch;         // the peer key was not the pinned one
    int nonblock;             // socket in non blocking mode
} ub_tls_t;

// ub_tls_read result in non blocking mode when no data is ready yet.
#define UB_TLS_AGAIN (-0x10000)

// Connects to host:port, completes a TLS 1.3 handshake with id's
// certificate, and checks the peer key (P-256, and equal to want_fp unless
// that is NULL or empty). Returns 0, or a negative value; err gets a short
// reason for logs.
int ub_tls_dial(ub_tls_t *t, ub_identity_t *id, const char *host, int port, const char *want_fp, char *err,
                size_t errcap);
// Server side of the same (Go's listener): takes over the accepted socket
// fd, requires a client certificate with a P-256 key (fingerprint in
// t->peer_fp) and completes the handshake within timeout_s. On failure fd
// is closed. Returns 0 or -1 with a reason in err.
int ub_tls_accept(ub_tls_t *t, ub_identity_t *id, int fd, int timeout_s, char *err, size_t errcap);
// Read up to n bytes: >0 bytes, 0 on orderly close, <0 error. Handles
// session tickets and other non data records transparently.
int ub_tls_read(ub_tls_t *t, uint8_t *buf, size_t n);
// Writes all n bytes; 0 or <0.
int ub_tls_write(ub_tls_t *t, const uint8_t *buf, size_t n);
// Bytes already decrypted and buffered (select would not show them).
int ub_tls_pending(ub_tls_t *t);
// Blocking reads give up after seconds (0: wait for ever).
void ub_tls_set_timeout(ub_tls_t *t, int seconds);
// Non blocking mode: reads return UB_TLS_AGAIN instead of waiting; writes
// still complete (waiting up to 120 s for room, like TCP_USER_TIMEOUT).
void ub_tls_set_nonblock(ub_tls_t *t, int on);
// Closes the socket without close_notify (like Go's hardClose) when hard,
// otherwise sends close_notify first. Frees everything.
void ub_tls_close(ub_tls_t *t, int hard);
// Makes a blocked read return (from another thread): shuts the socket down.
void ub_tls_shutdown(ub_tls_t *t);

// Read one line (without the newline) one byte at a time, so nothing after
// it is consumed. Returns the length, or -1 on error, close or a line
// longer than cap - 1.
int ub_tls_read_line(ub_tls_t *t, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
