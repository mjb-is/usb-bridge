// TLS 1.3 client with a pinned ECDSA P-256 peer key (Go: wire.ClientTLS and
// wire.Dial). See PROTOCOL.md section 2.
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "ub_log.h"
#include "ub_pairing.h"
#include "ub_wire.h"

#define DIAL_TIMEOUT_S 15
#define HANDSHAKE_TIMEOUT_S 20
// Keepalive as in Go's wire.KeepAlive.
#define KEEPIDLE_S 20
#define KEEPINTVL_S 10
#define KEEPCNT 10

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// Handshakes run one at a time: cheap insurance for PSA key slots on builds
// without MBEDTLS_THREADING_C.
static pthread_mutex_t handshake_lock = PTHREAD_MUTEX_INITIALIZER;

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    ub_tls_t *t = ctx;
    ssize_t r = send(t->fd, buf, len, MSG_NOSIGNAL);
    if (r < 0) {
        if (errno == EINTR || (t->nonblock && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        }
        return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return (int)r;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    ub_tls_t *t = ctx;
    ssize_t r = recv(t->fd, buf, len, 0);
    if (r < 0) {
        if (errno == EINTR) {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            // Non blocking: try later. Blocking: SO_RCVTIMEO expired.
            return t->nonblock ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_TIMEOUT;
        }
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    return (int)r;
}

// Waits until the socket can take more data. 0, or -1 after timeout_s.
static int wait_writable(int fd, int timeout_s)
{
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval tv = {.tv_sec = timeout_s, .tv_usec = 0};
    return select(fd + 1, NULL, &wfds, NULL, &tv) == 1 ? 0 : -1;
}

static int wait_readable(int fd, int timeout_s)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv = {.tv_sec = timeout_s, .tv_usec = 0};
    return select(fd + 1, &rfds, NULL, NULL, &tv) == 1 ? 0 : -1;
}

static void set_rcvtimeo(int fd, int seconds)
{
    struct timeval tv = {.tv_sec = seconds, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static void tune_socket(int fd)
{
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    int v = KEEPIDLE_S;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &v, sizeof(v));
    v = KEEPINTVL_S;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &v, sizeof(v));
    v = KEEPCNT;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &v, sizeof(v));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
#ifdef TCP_USER_TIMEOUT
    unsigned int ut = 120 * 1000;
    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &ut, sizeof(ut));
#endif
}

// Connects with a timeout. Returns the socket or -1.
static int dial_tcp(const char *host, int port, char *err, size_t errcap)
{
    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%d", port);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0 || res == NULL) {
        snprintf(err, errcap, "cannot resolve %s", host);
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        int fl = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (r != 0 && errno == EINPROGRESS) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct timeval tv = {.tv_sec = DIAL_TIMEOUT_S, .tv_usec = 0};
            r = select(fd + 1, NULL, &wfds, NULL, &tv);
            if (r == 1) {
                int soerr = 0;
                socklen_t sl = sizeof(soerr);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                r = soerr == 0 ? 0 : -1;
                errno = soerr;
            } else {
                errno = r == 0 ? ETIMEDOUT : errno;
                r = -1;
            }
        }
        if (r == 0) {
            fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
            break;
        }
        snprintf(err, errcap, "connect: %s", errno == ETIMEDOUT ? "i/o timeout" : strerror(errno));
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) {
        tune_socket(fd);
    }
    return fd;
}

static int verify_cb(void *p, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    ub_tls_t *t = p;
    if (depth == 0) {
        if (mbedtls_pk_get_type(&crt->pk) != MBEDTLS_PK_ECKEY ||
            mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(crt->pk)) != MBEDTLS_ECP_DP_SECP256R1) {
            t->bad_key_type = 1;
            return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
        }
        ub_fp_from_spki(crt->pk_raw.p, crt->pk_raw.len, t->peer_fp);
        if (t->want_fp && t->want_fp[0] && strcmp(t->peer_fp, t->want_fp) != 0) {
            t->pin_mismatch = 1;
            return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
        }
    }
    // Self signed by design: the key checks above are the whole policy.
    *flags = 0;
    return 0;
}

static const char *alpn_list[] = {UB_ALPN, NULL};

static int setup(ub_tls_t *t, ub_identity_t *id, int endpoint);
static void handshake_error(ub_tls_t *t, int ret, const char *want_fp, char *err, size_t errcap);

int ub_tls_dial(ub_tls_t *t, ub_identity_t *id, const char *host, int port, const char *want_fp, char *err,
                size_t errcap)
{
    memset(t, 0, sizeof(*t));
    t->fd = -1;
    t->want_fp = want_fp;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    err[0] = 0;

    t->fd = dial_tcp(host, port, err, errcap);
    if (t->fd < 0) {
        mbedtls_ssl_free(&t->ssl);
        mbedtls_ssl_config_free(&t->conf);
        return -1;
    }
    int ret = setup(t, id, MBEDTLS_SSL_IS_CLIENT);
    if (ret == 0) {
        mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
        set_rcvtimeo(t->fd, HANDSHAKE_TIMEOUT_S);
        pthread_mutex_lock(&handshake_lock);
        do {
            ret = mbedtls_ssl_handshake(&t->ssl);
        } while (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE);
        pthread_mutex_unlock(&handshake_lock);
        set_rcvtimeo(t->fd, 0);
    }
    if (ret != 0) {
        handshake_error(t, ret, want_fp, err, errcap);
        ub_tls_close(t, 1);
        return -1;
    }
    const char *alpn = mbedtls_ssl_get_alpn_protocol(&t->ssl);
    UB_LOGD("tls: %s, %s, alpn %s, peer key %.23s", mbedtls_ssl_get_version(&t->ssl),
            mbedtls_ssl_get_ciphersuite(&t->ssl), alpn ? alpn : "none", t->peer_fp);
    return 0;
}

// Incoming handshakes run one at a time (and apart from outgoing ones, so a
// slow stranger cannot hold up the reverse connections).
static pthread_mutex_t accept_lock = PTHREAD_MUTEX_INITIALIZER;

int ub_tls_accept(ub_tls_t *t, ub_identity_t *id, int fd, int timeout_s, char *err, size_t errcap)
{
    memset(t, 0, sizeof(*t));
    t->fd = fd;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    err[0] = 0;
    tune_socket(fd);
    int ret = setup(t, id, MBEDTLS_SSL_IS_SERVER);
    if (ret == 0) {
        mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
        set_rcvtimeo(t->fd, timeout_s);
        struct timespec start, now;
        clock_gettime(CLOCK_MONOTONIC, &start);
        pthread_mutex_lock(&accept_lock);
        // Step by step, so a peer that trickles bytes still meets the
        // overall limit (SO_RCVTIMEO only bounds each read).
        while (!mbedtls_ssl_is_handshake_over(&t->ssl)) {
            ret = mbedtls_ssl_handshake_step(&t->ssl);
            if (ret != 0 && ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
                break;
            }
            ret = 0;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - start.tv_sec > timeout_s) {
                ret = MBEDTLS_ERR_SSL_TIMEOUT;
                break;
            }
        }
        pthread_mutex_unlock(&accept_lock);
    }
    if (ret != 0) {
        handshake_error(t, ret, NULL, err, errcap);
        ub_tls_close(t, 1);
        return -1;
    }
    return 0;
}

static int setup(ub_tls_t *t, ub_identity_t *id, int endpoint)
{
    int ret = mbedtls_ssl_config_defaults(&t->conf, endpoint, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret == 0) {
        mbedtls_ssl_conf_min_tls_version(&t->conf, MBEDTLS_SSL_VERSION_TLS1_3);
        mbedtls_ssl_conf_max_tls_version(&t->conf, MBEDTLS_SSL_VERSION_TLS1_3);
        mbedtls_ssl_conf_rng(&t->conf, ub_rng, NULL);
        mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        // A CA chain is required for VERIFY_REQUIRED; our own certificate is a
        // harmless placeholder (it never signs the peer's), and verify_cb
        // decides.
        mbedtls_ssl_conf_ca_chain(&t->conf, &id->cert, NULL);
        mbedtls_ssl_conf_verify(&t->conf, verify_cb, t);
        ret = mbedtls_ssl_conf_own_cert(&t->conf, &id->cert, &id->key);
    }
    if (ret == 0) {
        ret = mbedtls_ssl_conf_alpn_protocols(&t->conf, alpn_list);
    }
    if (ret == 0) {
        ret = mbedtls_ssl_setup(&t->ssl, &t->conf);
    }
    if (ret == 0 && endpoint == MBEDTLS_SSL_IS_CLIENT) {
        // No host name check: peers are recognised by key (mbedTLS 3.6.3+
        // insists this is said explicitly).
        ret = mbedtls_ssl_set_hostname(&t->ssl, NULL);
    }
    return ret;
}

static void handshake_error(ub_tls_t *t, int ret, const char *want_fp, char *err, size_t errcap)
{
    if (t->bad_key_type) {
        snprintf(err, errcap, "the other node uses an unsupported key type (only ECDSA P-256 is accepted)");
    } else if (t->pin_mismatch) {
        char got[20], want[20];
        ub_short_fp(t->peer_fp, got);
        ub_short_fp(want_fp, want);
        snprintf(err, errcap, "server key changed: got %s, paired with %s", got, want);
    } else {
        char e[96];
        mbedtls_strerror(ret, e, sizeof(e));
        snprintf(err, errcap, "tls handshake: %s (-0x%04x)", e, (unsigned)-ret);
    }
}

int ub_tls_read(ub_tls_t *t, uint8_t *buf, size_t n)
{
    for (;;) {
        int r = mbedtls_ssl_read(&t->ssl, buf, n);
        if (r > 0) {
            return r;
        }
#ifdef MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
        if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
            continue; // Go sends tickets after the handshake: not data
        }
#endif
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (t->nonblock) {
                return UB_TLS_AGAIN;
            }
            continue;
        }
        if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == MBEDTLS_ERR_SSL_CONN_EOF) {
            return 0;
        }
        return r < 0 ? r : -1;
    }
}

int ub_tls_write(ub_tls_t *t, const uint8_t *buf, size_t n)
{
    while (n > 0) {
        int r = mbedtls_ssl_write(&t->ssl, buf, n);
        if (r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ) {
            if (t->nonblock) {
                int ok = r == MBEDTLS_ERR_SSL_WANT_WRITE ? wait_writable(t->fd, 120) : wait_readable(t->fd, 120);
                if (ok != 0) {
                    return -1;
                }
            }
            continue;
        }
        if (r <= 0) {
            return r < 0 ? r : -1;
        }
        buf += r;
        n -= (size_t)r;
    }
    return 0;
}

int ub_tls_pending(ub_tls_t *t) { return (int)mbedtls_ssl_get_bytes_avail(&t->ssl); }

void ub_tls_set_timeout(ub_tls_t *t, int seconds) { set_rcvtimeo(t->fd, seconds); }

void ub_tls_set_nonblock(ub_tls_t *t, int on)
{
    int fl = fcntl(t->fd, F_GETFL, 0);
    fcntl(t->fd, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
    t->nonblock = on;
}

void ub_tls_shutdown(ub_tls_t *t)
{
    if (t->fd >= 0) {
        shutdown(t->fd, SHUT_RDWR);
    }
}

void ub_tls_close(ub_tls_t *t, int hard)
{
    if (t->fd >= 0) {
        if (!hard) {
            set_rcvtimeo(t->fd, 2);
            mbedtls_ssl_close_notify(&t->ssl);
        }
        close(t->fd);
        t->fd = -1;
    }
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
}

int ub_tls_read_line(ub_tls_t *t, char *buf, size_t cap)
{
    size_t n = 0;
    for (;;) {
        uint8_t c;
        int r = ub_tls_read(t, &c, 1);
        if (r <= 0) {
            return -1;
        }
        if (c == '\n') {
            buf[n] = 0;
            return (int)n;
        }
        if (n + 1 >= cap) {
            return -1;
        }
        buf[n++] = (char)c;
    }
}
