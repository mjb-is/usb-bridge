// The node: pairing, reverse connect slots, and serving list and usbip
// requests on offered connections. See ub_node.h and PROTOCOL.md 4 to 6.
#include "ub_node.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef ESP_PLATFORM
#include "esp_vfs_eventfd.h"
#else
#include <sys/eventfd.h>
#endif

#include "ub_log.h"
#include "ub_session.h"
#include "ub_usbip.h"

#define KEY_NODEKEY "nodekey"
#define KEY_PEER "peer"
#define KEY_SHARE "sharekey"

// Go daemon backoff: 1, 2, 4, 8, 15, 30 s.
static const int backoff_s[] = {1, 2, 4, 8, 15, 30};

typedef struct ub_active {
    ub_tls_t *conn;
} ub_active_t;

// ---- helpers ----

static void sleep_interruptible(ub_node_t *n, int seconds)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += seconds;
    pthread_mutex_lock(&n->lock);
    while (n->running) {
        if (pthread_cond_timedwait(&n->cond, &n->lock, &ts) == ETIMEDOUT) {
            break;
        }
    }
    pthread_mutex_unlock(&n->lock);
}

static int start_thread(void *(*fn)(void *), void *arg)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, UB_THREAD_STACK);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int r = pthread_create(&th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return r == 0 ? 0 : -1;
}

int ub_split_host_port(const char *addr, int def_port, char *host, size_t hostcap, int *port)
{
    const char *colon = NULL;
    size_t hlen;
    if (addr[0] == '[') {
        const char *end = strchr(addr, ']');
        if (end == NULL) {
            return -1;
        }
        hlen = (size_t)(end - addr - 1);
        if (hlen >= hostcap) {
            return -1;
        }
        memcpy(host, addr + 1, hlen);
        host[hlen] = 0;
        if (end[1] == ':') {
            colon = end + 1;
        } else if (end[1] != 0) {
            return -1;
        }
    } else {
        const char *c = strchr(addr, ':');
        if (c && strchr(c + 1, ':') == NULL) {
            colon = c;
            hlen = (size_t)(c - addr);
        } else {
            hlen = strlen(addr); // a bare IPv6 address or no port
        }
        if (hlen == 0 || hlen >= hostcap) {
            return -1;
        }
        memcpy(host, addr, hlen);
        host[hlen] = 0;
    }
    *port = def_port;
    if (colon) {
        char *e;
        long p = strtol(colon + 1, &e, 10);
        if (*e != 0 || p < 1 || p > 65535) {
            return -1;
        }
        *port = (int)p;
    }
    return 0;
}

// ---- storage ----

static int store_peer(ub_node_t *n)
{
    char buf[400];
    int len;
    if (!n->have_peer) {
        return n->store.erase ? n->store.erase(n->store.ctx, KEY_PEER) : 0;
    }
    len = snprintf(buf, sizeof(buf), "%s\n%s\n%s\n%d\n%d\n", n->peer.name, n->peer.fp, n->peer.host, n->peer.port,
                   n->peer.reverse);
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        return -1;
    }
    return n->store.set(n->store.ctx, KEY_PEER, (const uint8_t *)buf, (size_t)len);
}

static void load_peer(ub_node_t *n)
{
    char buf[400];
    size_t len = 0;
    if (n->store.get(n->store.ctx, KEY_PEER, (uint8_t *)buf, sizeof(buf) - 1, &len) != 0) {
        return;
    }
    buf[len] = 0;
    ub_peer_t p = {0};
    char *save = NULL;
    char *f[5] = {0};
    char *tok = strtok_r(buf, "\n", &save);
    for (int i = 0; i < 5 && tok; i++) {
        f[i] = tok;
        tok = strtok_r(NULL, "\n", &save);
    }
    if (!f[4] || !ub_valid_name(f[0]) || strncmp(f[1], "sha256:", 7) != 0 || strlen(f[1]) != 71) {
        UB_LOGW("stored peer is unreadable, ignoring it");
        return;
    }
    snprintf(p.name, sizeof(p.name), "%s", f[0]);
    snprintf(p.fp, sizeof(p.fp), "%s", f[1]);
    snprintf(p.host, sizeof(p.host), "%s", f[2]);
    p.port = atoi(f[3]);
    p.reverse = atoi(f[4]);
    n->peer = p;
    n->have_peer = 1;
}

int ub_node_init(ub_node_t *n, const char *name, ub_store_t store, ub_backend_t *backend)
{
    memset(n, 0, sizeof(*n));
    if (!ub_valid_name(name)) {
        UB_LOGE("invalid node name %s", name);
        return -1;
    }
    snprintf(n->name, sizeof(n->name), "%s", name);
    n->store = store;
    n->backend = backend;
    pthread_mutex_init(&n->lock, NULL);
    pthread_cond_init(&n->cond, NULL);
    if (ub_rng_init() != 0) {
        UB_LOGE("random number generator failed");
        return -1;
    }
    uint8_t der[256];
    size_t len = 0;
    int loaded = 0;
    if (store.get(store.ctx, KEY_NODEKEY, der, sizeof(der), &len) == 0) {
        if (ub_identity_load_key(&n->id, der, len) == 0) {
            loaded = 1;
        } else {
            // Not P-256 or damaged: like the Go node, replace it (peers must
            // pair again).
            UB_LOGW("stored node key unusable, creating a new one");
            ub_identity_free(&n->id);
        }
    }
    if (!loaded) {
        if (ub_identity_generate(&n->id) != 0) {
            UB_LOGE("key generation failed");
            return -1;
        }
        int dl = ub_identity_key_der(&n->id, der, sizeof(der));
        if (dl <= 0 || store.set(store.ctx, KEY_NODEKEY, der, (size_t)dl) != 0) {
            UB_LOGE("cannot store the node key");
            return -1;
        }
        UB_LOGI("created a new node key");
    }
    memset(der, 0, sizeof(der));
    if (ub_identity_make_cert(&n->id, n->name) != 0) {
        UB_LOGE("certificate creation failed");
        return -1;
    }
    load_peer(n);
    size_t kl = 0;
    if (store.get(store.ctx, KEY_SHARE, (uint8_t *)n->share_key, sizeof(n->share_key) - 1, &kl) == 0) {
        n->share_key[kl] = 0;
    }
    char sfp[20];
    ub_short_fp(n->id.fp, sfp);
    UB_LOGI("node %s key %s", n->name, sfp);
    if (n->have_peer) {
        ub_short_fp(n->peer.fp, sfp);
        UB_LOGI("paired with %s at %s:%d (%s), reverse %s", n->peer.name, n->peer.host, n->peer.port, sfp,
                n->peer.reverse ? "on" : "off");
    }
    return 0;
}

// ---- pairing ----

static int write_line(ub_tls_t *t, const char *line, int len)
{
    return len < 0 ? -1 : ub_tls_write(t, (const uint8_t *)line, (size_t)len);
}

int ub_node_pair(ub_node_t *n, const char *addr, const char *code, int reverse, char *err, size_t errcap)
{
    char norm[UB_CODE_CHARS + 1];
    if (ub_pair_normalize(code, norm) != 0) {
        snprintf(err, errcap, "that does not look like a pairing code (expected XXXX-XXXX-XXXX)");
        return -1;
    }
    char host[128];
    int port;
    if (ub_split_host_port(addr, UB_DEFAULT_PORT, host, sizeof(host), &port) != 0) {
        snprintf(err, errcap, "bad address %s", addr);
        return -1;
    }
    ub_tls_t t;
    if (ub_tls_dial(&t, &n->id, host, port, NULL, err, errcap) != 0) {
        return -1;
    }
    char server_fp[UB_FP_LEN];
    memcpy(server_fp, t.peer_fp, sizeof(server_fp));
    char proof[65], want[65];
    ub_pair_proof(norm, "client", server_fp, n->id.fp, proof);
    char line[UB_MAX_LINE];
    int rc = -1;
    ub_tls_set_timeout(&t, 30);
    if (write_line(&t, line, ub_hello_encode(line, sizeof(line), UB_OP_PAIR, n->name, proof)) != 0) {
        snprintf(err, errcap, "sending the pairing request failed");
        goto out;
    }
    int l = ub_tls_read_line(&t, line, sizeof(line));
    ub_reply_t r;
    if (l < 0 || ub_reply_parse(line, (size_t)l, &r) != 0) {
        snprintf(err, errcap, "no valid answer from %s", addr);
        goto out;
    }
    if (!r.ok) {
        snprintf(err, errcap, "peer: %s", r.err);
        goto out;
    }
    ub_pair_proof(norm, "server", server_fp, n->id.fp, want);
    if (!ub_pair_equal(r.proof, want)) {
        snprintf(err, errcap, "server could not prove it knows the code: possible interception, not paired");
        goto out;
    }
    if (!ub_valid_name(r.name)) {
        snprintf(err, errcap, "server sent an invalid name");
        goto out;
    }
    pthread_mutex_lock(&n->lock);
    memset(&n->peer, 0, sizeof(n->peer));
    snprintf(n->peer.name, sizeof(n->peer.name), "%s", r.name);
    memcpy(n->peer.fp, server_fp, sizeof(n->peer.fp));
    snprintf(n->peer.host, sizeof(n->peer.host), "%s", host);
    n->peer.port = port;
    n->peer.reverse = reverse;
    n->have_peer = 1;
    int st = store_peer(n);
    pthread_cond_broadcast(&n->cond);
    pthread_mutex_unlock(&n->lock);
    if (st != 0) {
        snprintf(err, errcap, "paired, but storing the peer failed");
        goto out;
    }
    char sfp[20];
    ub_short_fp(server_fp, sfp);
    UB_LOGI("paired with %s at %s:%d (%s), reverse %s", r.name, host, port, sfp, reverse ? "on" : "off");
    rc = 0;
out:
    memset(norm, 0, sizeof(norm));
    ub_tls_close(&t, rc != 0);
    return rc;
}

int ub_node_unpair(ub_node_t *n)
{
    pthread_mutex_lock(&n->lock);
    n->have_peer = 0;
    memset(&n->peer, 0, sizeof(n->peer));
    int r = store_peer(n);
    for (int i = 0; i < UB_STANDBY_SLOTS; i++) {
        if (n->slot_conn[i]) {
            ub_tls_shutdown(n->slot_conn[i]);
        }
    }
    if (n->active) {
        ub_tls_shutdown(n->active->conn);
    }
    pthread_mutex_unlock(&n->lock);
    return r;
}

// ---- serving requests ----

static int send_reply(ub_node_t *n, ub_tls_t *t, int ok, const char *err)
{
    char line[512];
    return write_line(t, line, ub_reply_encode(line, sizeof(line), ok, err, n->name));
}

// Reads exactly len bytes (blocking). 0 or -1.
static int read_full(ub_tls_t *t, uint8_t *buf, size_t len)
{
    while (len > 0) {
        int r = ub_tls_read(t, buf, len);
        if (r <= 0) {
            return -1;
        }
        buf += r;
        len -= (size_t)r;
    }
    return 0;
}

// Devices the backend has now (the ESP shares whatever is plugged in).
static int list_devices(ub_node_t *n, ub_devinfo_t *out, int max)
{
    if (n->backend == NULL) {
        return 0;
    }
    int c = n->backend->ops->list(n->backend, out, max);
    if (c < 0) {
        return 0;
    }
    if (c > 0) {
        char key[128];
        ub_device_key(&out[0], key, sizeof(key));
        pthread_mutex_lock(&n->lock);
        int changed = strcmp(key, n->share_key) != 0;
        if (changed) {
            snprintf(n->share_key, sizeof(n->share_key), "%s", key);
        }
        pthread_mutex_unlock(&n->lock);
        if (changed) {
            n->store.set(n->store.ctx, KEY_SHARE, (const uint8_t *)key, strlen(key));
        }
    }
    return c;
}

static void serve_list(ub_node_t *n, ub_tls_t *t)
{
    ub_devinfo_t devs[2];
    int c = list_devices(n, devs, 2);
    ub_wire_device_t w[2] = {0};
    int nw = 0;
    pthread_mutex_lock(&n->lock);
    int busy = n->active != NULL;
    char key[128];
    snprintf(key, sizeof(key), "%s", n->share_key);
    pthread_mutex_unlock(&n->lock);
    if (c > 0) {
        w[0].info = &devs[0];
        w[0].in_use = busy;
        w[0].in_use_by = "you"; // the one peer is the only possible user
        nw = 1;
    } else if (key[0]) {
        w[0].share_key = key;
        nw = 1;
    }
    char *line = malloc(UB_MAX_LINE);
    if (line == NULL) {
        return;
    }
    write_line(t, line, ub_reply_list_encode(line, UB_MAX_LINE, n->name, w, nw));
    free(line);
}

static void wake(void *arg)
{
    int fd = (int)(intptr_t)arg;
    uint64_t one = 1;
    ssize_t r = write(fd, &one, sizeof(one));
    (void)r;
}

static int session_write(void *io, const uint8_t *p, size_t len) { return ub_tls_write(io, p, len); }

// Runs an imported device until the connection ends.
static void run_session(ub_node_t *n, ub_tls_t *t, ub_session_t *s, int wakefd)
{
    uint8_t *buf = malloc(4096);
    if (buf == NULL) {
        return;
    }
    ub_tls_set_nonblock(t, 1);
    int reads = 0; // reads since the last flush
    for (;;) {
        // Commands usually come in bursts (a driver resubmitting its URBs):
        // take in what is already here before answering, so the replies go
        // out in one write. Bounded, so a busy peer still gets answers.
        if (reads == 0 || reads >= 32) {
            if (ub_session_flush(s) != UB_OK) {
                UB_LOGW("session: write failed");
                break;
            }
            reads = 0;
        }
        if (ub_session_device_gone(s)) {
            UB_LOGI("session: device unplugged, ending");
            break;
        }
        if (reads > 0 && ub_tls_pending(t) == 0) {
            // Anything more already in the socket? If not, flush first.
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(t->fd, &rfds);
            struct timeval zero = {0, 0};
            if (select(t->fd + 1, &rfds, NULL, NULL, &zero) != 1) {
                reads = 0;
                continue;
            }
        } else if (ub_tls_pending(t) == 0) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(t->fd, &rfds);
            FD_SET(wakefd, &rfds);
            int maxfd = t->fd > wakefd ? t->fd : wakefd;
            int r = select(maxfd + 1, &rfds, NULL, NULL, NULL);
            if (r < 0) {
                if (errno == EINTR) {
                    continue;
                }
                UB_LOGW("session: select failed (%d)", errno);
                break;
            }
            if (FD_ISSET(wakefd, &rfds)) {
                uint64_t v;
                ssize_t rr = read(wakefd, &v, sizeof(v));
                (void)rr;
            }
            if (!FD_ISSET(t->fd, &rfds)) {
                continue;
            }
        }
        int r = ub_tls_read(t, buf, 4096);
        if (r == UB_TLS_AGAIN) {
            reads = 0; // flush before waiting
            continue;
        }
        if (r <= 0) {
            UB_LOGI("session: connection closed (%d)", r);
            break;
        }
        int fr = ub_session_feed(s, buf, (size_t)r);
        if (fr != UB_OK) {
            UB_LOGW("session: protocol error %d, ending", fr);
            break;
        }
        reads++;
    }
    free(buf);
    (void)n;
}

// Ends a session the same peer still holds (its old connection must be
// dead, or it would not import again) and waits up to 5 s for it to go.
static int take_over(ub_node_t *n, ub_active_t *mine)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&n->lock);
    if (n->active) {
        UB_LOGI("device asked for again: ending the old session");
        ub_tls_shutdown(n->active->conn);
        while (n->active) {
            if (pthread_cond_timedwait(&n->cond, &n->lock, &ts) == ETIMEDOUT) {
                break;
            }
        }
    }
    int ok = n->active == NULL;
    if (ok) {
        n->active = mine;
    }
    pthread_mutex_unlock(&n->lock);
    return ok ? 0 : -1;
}

static void serve_import(ub_node_t *n, ub_tls_t *t)
{
    uint8_t body[UB_OP_HEADER_SIZE + UB_BUSID_SIZE];
    // The header was read by the caller; rebuild the request for the decoder.
    ub_op_header_encode(body, sizeof(body), UB_OP_REQ_IMPORT, 0);
    if (read_full(t, body + UB_OP_HEADER_SIZE, UB_BUSID_SIZE) != 0) {
        return;
    }
    char busid[UB_BUSID_SIZE];
    ub_req_import_decode(body, sizeof(body), busid);
    uint8_t rep[UB_OP_HEADER_SIZE + UB_DEVICE_SIZE];
    ub_devinfo_t devs[2];
    int c = list_devices(n, devs, 2);
    int found = 0;
    for (int i = 0; i < c; i++) {
        if (strcmp(devs[i].dev.busid, busid) == 0) {
            found = 1;
        }
    }
    if (!found) {
        // Same answer for "not shared" and "not there".
        UB_LOGW("import of %s refused: no such device", busid);
        int l = ub_rep_import_encode(rep, sizeof(rep), UB_ST_NODEV, NULL);
        ub_tls_write(t, rep, (size_t)l);
        return;
    }
    ub_active_t mine = {.conn = t};
    if (take_over(n, &mine) != 0) {
        int l = ub_rep_import_encode(rep, sizeof(rep), UB_ST_DEV_BUSY, NULL);
        ub_tls_write(t, rep, (size_t)l);
        return;
    }
    int wakefd = eventfd(0, 0);
    ub_session_t *s = wakefd >= 0 ? ub_session_new(n->backend, session_write, t, wake, (void *)(intptr_t)wakefd) : NULL;
    int st = UB_ST_ERROR;
    ub_devinfo_t info;
    if (s) {
        st = n->backend->ops->open(n->backend, busid, &info, ub_session_complete, s);
    }
    if (st == UB_ST_OK) {
        ub_session_opened(s, ub_devid(&info.dev));
        int l = ub_rep_import_encode(rep, sizeof(rep), UB_ST_OK, &info.dev);
        if (l > 0 && ub_tls_write(t, rep, (size_t)l) == 0) {
            ub_tls_set_timeout(t, 0);
            UB_LOGI("export started: %s (%04x:%04x)", busid, info.dev.id_vendor, info.dev.id_product);
            run_session(n, t, s, wakefd);
            ub_session_stats_t stats;
            ub_session_get_stats(s, &stats);
            UB_LOGI("export ended: %u submits, %u unlinks, %u errors", (unsigned)stats.submits,
                    (unsigned)stats.unlinks, (unsigned)stats.errors);
        }
    } else {
        UB_LOGW("import of %s failed: status %d", busid, st);
        int l = ub_rep_import_encode(rep, sizeof(rep), (uint32_t)st, NULL);
        ub_tls_write(t, rep, (size_t)l);
    }
    ub_session_free(s); // closes the backend: every URB is finished after this
    if (wakefd >= 0) {
        close(wakefd);
    }
    pthread_mutex_lock(&n->lock);
    if (n->active == &mine) {
        n->active = NULL;
    }
    pthread_cond_broadcast(&n->cond);
    pthread_mutex_unlock(&n->lock);
}

static void serve_usbip(ub_node_t *n, ub_tls_t *t)
{
    // 30 s for the management request, as on the Go side.
    ub_tls_set_timeout(t, 30);
    uint8_t hb[UB_OP_HEADER_SIZE];
    if (read_full(t, hb, sizeof(hb)) != 0) {
        return;
    }
    ub_op_header_t h;
    ub_op_header_decode(hb, sizeof(hb), &h);
    switch (h.code) {
    case UB_OP_REQ_DEVLIST: {
        ub_devinfo_t devs[2];
        ub_usb_device_t recs[2];
        int c = list_devices(n, devs, 2);
        for (int i = 0; i < c; i++) {
            recs[i] = devs[i].dev;
        }
        size_t sz = ub_rep_devlist_size(recs, c);
        uint8_t *out = malloc(sz);
        if (out) {
            int l = ub_rep_devlist_encode(out, sz, recs, c);
            if (l > 0) {
                ub_tls_write(t, out, (size_t)l);
            }
            free(out);
        }
        break;
    }
    case UB_OP_REQ_IMPORT:
        serve_import(n, t);
        break;
    default:
        UB_LOGW("unexpected usbip op 0x%04x", h.code);
    }
}

typedef struct {
    ub_node_t *node;
    ub_tls_t *conn;
    ub_hello_t hello;
} serve_arg_t;

// Answers one request the peer sent on a connection we offered (Go:
// serveReverse).
static void *serve_thread(void *p)
{
    serve_arg_t *a = p;
    ub_node_t *n = a->node;
    ub_tls_t *t = a->conn;
    ub_tls_set_timeout(t, 30);
    pthread_mutex_lock(&n->lock);
    int ok = n->have_peer && n->peer.reverse && strcmp(t->peer_fp, n->peer.fp) == 0;
    pthread_mutex_unlock(&n->lock);
    if (!ok) {
        send_reply(n, t, 0, "this node no longer offers devices to you");
    } else if (a->hello.v != UB_WIRE_VERSION) {
        char e[64];
        snprintf(e, sizeof(e), "unsupported protocol version %d", a->hello.v);
        send_reply(n, t, 0, e);
    } else if (strcmp(a->hello.op, UB_OP_LIST) == 0) {
        serve_list(n, t);
    } else if (strcmp(a->hello.op, UB_OP_USBIP) == 0) {
        if (n->backend == NULL) {
            send_reply(n, t, 0, "sharing is not supported on this platform");
        } else if (send_reply(n, t, 1, NULL) == 0) {
            serve_usbip(n, t);
        }
    } else {
        char e[64];
        snprintf(e, sizeof(e), "unknown op %.32s", a->hello.op);
        send_reply(n, t, 0, e);
    }
    ub_tls_close(t, 1);
    free(t);
    pthread_mutex_lock(&n->lock);
    n->serving--;
    pthread_mutex_unlock(&n->lock);
    free(a);
    return NULL;
}

// ---- reverse connect (Go: offerLoop) ----

typedef struct {
    ub_node_t *node;
    int slot;
} slot_arg_t;

static void set_err(ub_node_t *n, const char *e)
{
    pthread_mutex_lock(&n->lock);
    snprintf(n->last_err, sizeof(n->last_err), "%s", e);
    pthread_mutex_unlock(&n->lock);
}

// One offer: returns 0 once a request arrived (and was handed on), or -1
// with err set.
static int offer_once(ub_node_t *n, int slot, char *err, size_t errcap)
{
    pthread_mutex_lock(&n->lock);
    ub_peer_t peer = n->peer;
    int have = n->have_peer && n->peer.reverse;
    pthread_mutex_unlock(&n->lock);
    if (!have) {
        snprintf(err, errcap, "not paired");
        return -1;
    }
    ub_tls_t *t = calloc(1, sizeof(*t));
    if (t == NULL) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    if (ub_tls_dial(t, &n->id, peer.host, peer.port, peer.fp, err, errcap) != 0) {
        free(t);
        return -1;
    }
    // On the heap: thread stacks are small on the ESP.
    char *line = malloc(UB_MAX_LINE);
    if (line == NULL) {
        snprintf(err, errcap, "out of memory");
        ub_tls_close(t, 1);
        free(t);
        return -1;
    }
    ub_tls_set_timeout(t, 30);
    int l = ub_hello_encode(line, UB_MAX_LINE, UB_OP_OFFER, NULL, NULL);
    ub_reply_t r;
    if (write_line(t, line, l) != 0 || (l = ub_tls_read_line(t, line, UB_MAX_LINE)) < 0 ||
        ub_reply_parse(line, (size_t)l, &r) != 0) {
        snprintf(err, errcap, "offer: no valid answer");
        goto fail;
    }
    if (!r.ok) {
        snprintf(err, errcap, "peer: %s", r.err);
        goto fail;
    }
    set_err(n, "");
    // Idle: no timeout, the peer sends nothing until it wants something.
    ub_tls_set_timeout(t, 0);
    pthread_mutex_lock(&n->lock);
    n->idle++;
    n->slot_conn[slot] = t;
    int running = n->running;
    pthread_mutex_unlock(&n->lock);
    l = running ? ub_tls_read_line(t, line, UB_MAX_LINE) : -1;
    pthread_mutex_lock(&n->lock);
    n->idle--;
    n->slot_conn[slot] = NULL;
    running = n->running;
    pthread_mutex_unlock(&n->lock);
    if (!running) {
        snprintf(err, errcap, "stopped");
        goto fail;
    }
    if (l < 0) {
        snprintf(err, errcap, "waiting connection lost");
        goto fail;
    }
    serve_arg_t *a = calloc(1, sizeof(*a));
    if (a == NULL || ub_hello_parse(line, (size_t)l, &a->hello) != 0) {
        free(a);
        snprintf(err, errcap, "bad request from peer");
        goto fail;
    }
    free(line);
    line = NULL;
    a->node = n;
    a->conn = t;
    pthread_mutex_lock(&n->lock);
    int full = n->serving >= UB_MAX_SERVING;
    if (!full) {
        n->serving++;
    }
    pthread_mutex_unlock(&n->lock);
    if (full) {
        send_reply(n, t, 0, "too many sessions");
        free(a);
        ub_tls_close(t, 1);
        free(t);
        return 0;
    }
    UB_LOGD("request %s from %s", a->hello.op, peer.name);
    if (start_thread(serve_thread, a) != 0) {
        pthread_mutex_lock(&n->lock);
        n->serving--;
        pthread_mutex_unlock(&n->lock);
        free(a);
        snprintf(err, errcap, "cannot start a thread");
        goto fail;
    }
    return 0;
fail:
    free(line);
    ub_tls_close(t, 1);
    free(t);
    return -1;
}

static void *slot_thread(void *p)
{
    slot_arg_t *a = p;
    ub_node_t *n = a->node;
    int slot = a->slot;
    free(a);
    int fail = 0;
    for (;;) {
        pthread_mutex_lock(&n->lock);
        int running = n->running;
        int have = n->have_peer && n->peer.reverse;
        pthread_mutex_unlock(&n->lock);
        if (!running) {
            break;
        }
        if (!have) {
            sleep_interruptible(n, 1);
            continue;
        }
        char err[160];
        if (offer_once(n, slot, err, sizeof(err)) == 0) {
            fail = 0;
            continue;
        }
        pthread_mutex_lock(&n->lock);
        running = n->running;
        pthread_mutex_unlock(&n->lock);
        if (!running) {
            break;
        }
        set_err(n, err);
        if (fail < 3 || fail % 10 == 0) {
            UB_LOGW("reverse connect to %s:%d: %s", n->peer.host, n->peer.port, err);
        }
        int nb = (int)(sizeof(backoff_s) / sizeof(backoff_s[0]));
        int wait = backoff_s[fail < nb ? fail : nb - 1];
        fail++;
        sleep_interruptible(n, wait);
    }
    return NULL;
}

int ub_node_start(ub_node_t *n)
{
    pthread_mutex_lock(&n->lock);
    n->running = 1;
    pthread_mutex_unlock(&n->lock);
    for (int i = 0; i < UB_STANDBY_SLOTS; i++) {
        slot_arg_t *a = malloc(sizeof(*a));
        if (a == NULL) {
            return -1;
        }
        a->node = n;
        a->slot = i;
        if (start_thread(slot_thread, a) != 0) {
            free(a);
            return -1;
        }
    }
    return 0;
}

void ub_node_stop(ub_node_t *n)
{
    pthread_mutex_lock(&n->lock);
    n->running = 0;
    for (int i = 0; i < UB_STANDBY_SLOTS; i++) {
        if (n->slot_conn[i]) {
            ub_tls_shutdown(n->slot_conn[i]);
        }
    }
    if (n->active) {
        ub_tls_shutdown(n->active->conn);
    }
    pthread_cond_broadcast(&n->cond);
    pthread_mutex_unlock(&n->lock);
}

void ub_node_status(ub_node_t *n, ub_node_status_t *st)
{
    pthread_mutex_lock(&n->lock);
    st->have_peer = n->have_peer;
    st->peer = n->peer;
    st->idle = n->idle;
    st->serving = n->serving;
    st->session_active = n->active != NULL;
    snprintf(st->last_err, sizeof(st->last_err), "%s", n->idle > 0 ? "" : n->last_err);
    pthread_mutex_unlock(&n->lock);
}
