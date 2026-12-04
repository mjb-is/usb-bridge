// The node: pairing, reverse connect slots, and serving list and usbip
// requests on offered connections. See ub_node.h and PROTOCOL.md 4 to 6.
#include "ub_node.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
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
    char busid[UB_BUSID_SIZE];
    struct ub_active *next;
} ub_active_t;

static void drop_conns(ub_node_t *n);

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
    // "-" for no host: empty lines would not survive the reader's strtok.
    len = snprintf(buf, sizeof(buf), "%s\n%s\n%s\n%d\n%d\n", n->peer.name, n->peer.fp,
                   n->peer.host[0] ? n->peer.host : "-", n->peer.port, n->peer.reverse);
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
    snprintf(p.host, sizeof(p.host), "%s", strcmp(f[2], "-") == 0 ? "" : f[2]);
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
    n->listen_fd = -1;
    pthread_mutex_init(&n->lock, NULL);
    pthread_cond_init(&n->cond, NULL);
    ub_codes_init(&n->codes);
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
    // Keys of devices seen, one per line (older firmware stored one key).
    char *keys = malloc(UB_MAX_KNOWN * 128 + 1);
    size_t kl = 0;
    if (keys && store.get(store.ctx, KEY_SHARE, (uint8_t *)keys, UB_MAX_KNOWN * 128, &kl) == 0) {
        keys[kl] = 0;
        char *save = NULL;
        for (char *k = strtok_r(keys, "\n", &save); k && n->nknown < UB_MAX_KNOWN; k = strtok_r(NULL, "\n", &save)) {
            snprintf(n->known[n->nknown++], sizeof(n->known[0]), "%s", k);
        }
    }
    free(keys);
    char sfp[20];
    ub_short_fp(n->id.fp, sfp);
    UB_LOGI("node %s key %s", n->name, sfp);
    if (n->have_peer && n->peer.host[0]) {
        ub_short_fp(n->peer.fp, sfp);
        UB_LOGI("paired with %s at %s:%d (%s), reverse %s", n->peer.name, n->peer.host, n->peer.port, sfp,
                n->peer.reverse ? "on" : "off");
    } else if (n->have_peer) {
        ub_short_fp(n->peer.fp, sfp);
        UB_LOGI("paired with %s (%s), which connects here", n->peer.name, sfp);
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
    if (n->have_peer && strcmp(n->peer.fp, server_fp) != 0) {
        drop_conns(n); // one peer at a time: the new one replaces it
    }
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

// Ends the connections of the current peer. Called with the lock held.
static void drop_conns(ub_node_t *n)
{
    for (int i = 0; i < UB_STANDBY_SLOTS; i++) {
        if (n->slot_conn[i]) {
            ub_tls_shutdown(n->slot_conn[i]);
        }
    }
    for (ub_active_t *a = n->active; a; a = a->next) {
        ub_tls_shutdown(a->conn);
    }
}

int ub_node_unpair(ub_node_t *n)
{
    pthread_mutex_lock(&n->lock);
    n->have_peer = 0;
    memset(&n->peer, 0, sizeof(n->peer));
    int r = store_peer(n);
    drop_conns(n);
    pthread_mutex_unlock(&n->lock);
    return r;
}

int ub_node_pair_code(ub_node_t *n, char display[UB_CODE_DISPLAY], int *valid_s)
{
    return ub_codes_issue(&n->codes, display, valid_s);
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
    // Remember new keys (newest last, the oldest goes when full).
    int changed = 0;
    pthread_mutex_lock(&n->lock);
    for (int i = 0; i < c; i++) {
        char key[128];
        ub_device_key(&out[i], key, sizeof(key));
        int seen = 0;
        for (int k = 0; k < n->nknown; k++) {
            seen |= strcmp(n->known[k], key) == 0;
        }
        if (!seen) {
            if (n->nknown == UB_MAX_KNOWN) {
                memmove(n->known[0], n->known[1], sizeof(n->known[0]) * (UB_MAX_KNOWN - 1));
                n->nknown--;
            }
            snprintf(n->known[n->nknown++], sizeof(n->known[0]), "%s", key);
            changed = 1;
        }
    }
    char *joined = NULL;
    size_t jl = 0;
    if (changed && (joined = malloc(UB_MAX_KNOWN * 128 + 1)) != NULL) {
        for (int k = 0; k < n->nknown; k++) {
            jl += (size_t)snprintf(joined + jl, UB_MAX_KNOWN * 128 + 1 - jl, "%s%s", k ? "\n" : "", n->known[k]);
        }
    }
    pthread_mutex_unlock(&n->lock);
    if (joined) {
        n->store.set(n->store.ctx, KEY_SHARE, (const uint8_t *)joined, jl);
        free(joined);
    }
    return c;
}

int ub_node_unplugged(ub_node_t *n, const ub_devinfo_t *present, int npresent, char out[][128], int max)
{
    int c = 0;
    pthread_mutex_lock(&n->lock);
    for (int k = 0; k < n->nknown && c < max; k++) {
        int here = 0;
        for (int i = 0; i < npresent; i++) {
            char key[128];
            ub_device_key(&present[i], key, sizeof(key));
            here |= strcmp(key, n->known[k]) == 0;
        }
        if (!here) {
            snprintf(out[c++], 128, "%s", n->known[k]);
        }
    }
    pthread_mutex_unlock(&n->lock);
    return c;
}

// Is busid held by a session? Called with the lock held.
static int busy_locked(ub_node_t *n, const char *busid)
{
    for (ub_active_t *a = n->active; a; a = a->next) {
        if (strcmp(a->busid, busid) == 0) {
            return 1;
        }
    }
    return 0;
}

static void serve_list(ub_node_t *n, ub_tls_t *t)
{
    // On the heap: thread stacks are small on the ESP.
    ub_devinfo_t *devs = malloc(sizeof(ub_devinfo_t) * UB_BACKEND_MAX_DEVICES);
    ub_wire_device_t *w = calloc(UB_BACKEND_MAX_DEVICES + UB_MAX_KNOWN, sizeof(ub_wire_device_t));
    char(*gone)[128] = malloc(sizeof(char[128]) * UB_MAX_KNOWN);
    char *line = malloc(UB_MAX_LINE);
    if (devs && w && gone && line) {
        int c = list_devices(n, devs, UB_BACKEND_MAX_DEVICES);
        int ng = ub_node_unplugged(n, devs, c, gone, UB_MAX_KNOWN);
        int nw = 0;
        pthread_mutex_lock(&n->lock);
        for (int i = 0; i < c; i++) {
            w[nw].info = &devs[i];
            w[nw].in_use = busy_locked(n, devs[i].dev.busid);
            w[nw].in_use_by = "you"; // the one peer is the only possible user
            nw++;
        }
        pthread_mutex_unlock(&n->lock);
        for (int i = 0; i < ng; i++) {
            w[nw++].share_key = gone[i];
        }
        write_line(t, line, ub_reply_list_encode(line, UB_MAX_LINE, n->name, w, nw));
    }
    free(devs);
    free(w);
    free(gone);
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
static ub_active_t *find_active(ub_node_t *n, const char *busid)
{
    for (ub_active_t *a = n->active; a; a = a->next) {
        if (strcmp(a->busid, busid) == 0) {
            return a;
        }
    }
    return NULL;
}

static void remove_active(ub_node_t *n, ub_active_t *mine)
{
    for (ub_active_t **pp = &n->active; *pp; pp = &(*pp)->next) {
        if (*pp == mine) {
            *pp = mine->next;
            return;
        }
    }
}

static int take_over(ub_node_t *n, ub_active_t *mine)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&n->lock);
    ub_active_t *old = find_active(n, mine->busid);
    if (old) {
        UB_LOGI("%s asked for again: ending its old session", mine->busid);
        ub_tls_shutdown(old->conn);
        while (find_active(n, mine->busid)) {
            if (pthread_cond_timedwait(&n->cond, &n->lock, &ts) == ETIMEDOUT) {
                break;
            }
        }
    }
    int ok = find_active(n, mine->busid) == NULL;
    if (ok) {
        mine->next = n->active;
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
    ub_devinfo_t *devs = malloc(sizeof(ub_devinfo_t) * UB_BACKEND_MAX_DEVICES);
    int c = devs ? list_devices(n, devs, UB_BACKEND_MAX_DEVICES) : 0;
    int found = 0;
    char why[96] = "";
    for (int i = 0; i < c; i++) {
        if (strcmp(devs[i].dev.busid, busid) == 0) {
            found = 1;
            snprintf(why, sizeof(why), "%s", devs[i].unavailable);
        }
    }
    free(devs);
    if (!found || why[0]) {
        // Same answer for "not shared" and "not there".
        if (found) {
            UB_LOGW("import of %s refused: %s", busid, why);
        } else {
            UB_LOGW("import of %s refused: no such device", busid);
        }
        int l = ub_rep_import_encode(rep, sizeof(rep), found ? UB_ST_DEV_ERR : UB_ST_NODEV, NULL);
        ub_tls_write(t, rep, (size_t)l);
        return;
    }
    ub_active_t mine = {.conn = t};
    snprintf(mine.busid, sizeof(mine.busid), "%s", busid);
    if (take_over(n, &mine) != 0) {
        int l = ub_rep_import_encode(rep, sizeof(rep), UB_ST_DEV_BUSY, NULL);
        ub_tls_write(t, rep, (size_t)l);
        return;
    }
    int wakefd = eventfd(0, 0);
    ub_session_t *s = wakefd >= 0 ? ub_session_new(n->backend, session_write, t, wake, (void *)(intptr_t)wakefd) : NULL;
    int st = UB_ST_ERROR;
    ub_devinfo_t info;
    void *h = NULL;
    if (s) {
        st = n->backend->ops->open(n->backend, busid, &info, ub_session_complete, s, &h);
    }
    if (st == UB_ST_OK) {
        ub_session_opened(s, ub_devid(&info.dev), h);
        int l = ub_rep_import_encode(rep, sizeof(rep), UB_ST_OK, &info.dev);
        if (l > 0 && ub_tls_write(t, rep, (size_t)l) == 0) {
            ub_tls_set_timeout(t, 0);
            UB_LOGI("export started: %s (%04x:%04x)", busid, info.dev.id_vendor, info.dev.id_product);
            run_session(n, t, s, wakefd);
            ub_session_stats_t stats;
            ub_session_get_stats(s, &stats);
            UB_LOGI("export of %s ended: %u submits, %u unlinks, %u errors", busid, (unsigned)stats.submits,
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
    remove_active(n, &mine);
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
        ub_devinfo_t *devs = malloc(sizeof(ub_devinfo_t) * UB_BACKEND_MAX_DEVICES);
        ub_usb_device_t *recs = malloc(sizeof(ub_usb_device_t) * UB_BACKEND_MAX_DEVICES);
        if (devs && recs) {
            int c = list_devices(n, devs, UB_BACKEND_MAX_DEVICES);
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
        }
        free(devs);
        free(recs);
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
    int incoming; // the peer dialled us (else: a connection we offered)
} serve_arg_t;

// Answers one request from the peer: on a connection we offered (Go:
// serveReverse) or one it opened to our listener (Go: serveOp).
static void serve_request(serve_arg_t *a)
{
    ub_node_t *n = a->node;
    ub_tls_t *t = a->conn;
    ub_tls_set_timeout(t, 30);
    pthread_mutex_lock(&n->lock);
    int ok = n->have_peer && (a->incoming || n->peer.reverse) && strcmp(t->peer_fp, n->peer.fp) == 0;
    pthread_mutex_unlock(&n->lock);
    if (!ok && a->incoming) {
        send_reply(n, t, 0, "this node is not paired with you");
    } else if (!ok) {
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
}

static void *serve_thread(void *p)
{
    serve_arg_t *a = p;
    ub_node_t *n = a->node;
    serve_request(a);
    ub_tls_close(a->conn, 1);
    free(a->conn);
    pthread_mutex_lock(&n->lock);
    n->serving--;
    pthread_mutex_unlock(&n->lock);
    free(a);
    return NULL;
}

// ---- listening (Go: serveConn) ----

typedef struct {
    ub_node_t *node;
    int fd;
    char ip[48];
} accept_arg_t;

// A peer pairs with a code this node issued (Go: handlePair). It becomes the
// one peer, connecting here (no address, no reverse connect).
static void handle_pair(ub_node_t *n, ub_tls_t *t, const char *ip, const ub_hello_t *h)
{
    char line[512];
    if (!ub_valid_name(h->name)) {
        write_line(t, line, ub_reply_encode(line, sizeof(line), 0, "invalid node name", n->name));
        return;
    }
    char code[UB_CODE_CHARS + 1];
    const char *err = NULL;
    if (ub_codes_check(&n->codes, ip, h->proof, n->id.fp, t->peer_fp, code, &err) != 0) {
        UB_LOGW("pairing refused for %s from %s: %s", h->name, ip, err);
        write_line(t, line, ub_reply_encode(line, sizeof(line), 0, err, n->name));
        return;
    }
    pthread_mutex_lock(&n->lock);
    if (n->have_peer && strcmp(n->peer.fp, t->peer_fp) == 0) {
        snprintf(n->peer.name, sizeof(n->peer.name), "%s", h->name); // same node again: new name only
    } else {
        if (n->have_peer) {
            drop_conns(n);
        }
        memset(&n->peer, 0, sizeof(n->peer));
        snprintf(n->peer.name, sizeof(n->peer.name), "%s", h->name);
        memcpy(n->peer.fp, t->peer_fp, sizeof(n->peer.fp));
        n->have_peer = 1;
    }
    int st = store_peer(n);
    pthread_cond_broadcast(&n->cond);
    pthread_mutex_unlock(&n->lock);
    if (st != 0) {
        memset(code, 0, sizeof(code));
        write_line(t, line, ub_reply_encode(line, sizeof(line), 0, "storing the pairing failed", n->name));
        return;
    }
    char proof[65], sfp[20];
    ub_pair_proof(code, "server", n->id.fp, t->peer_fp, proof);
    memset(code, 0, sizeof(code));
    ub_short_fp(t->peer_fp, sfp);
    UB_LOGI("paired with %s from %s (%s), which connects here", h->name, ip, sfp);
    write_line(t, line, ub_reply_pair_encode(line, sizeof(line), n->name, proof));
}

static void *accept_thread(void *p)
{
    accept_arg_t *a = p;
    ub_node_t *n = a->node;
    ub_tls_t *t = calloc(1, sizeof(*t));
    char *line = malloc(UB_MAX_LINE);
    int handed = 0, counted = 1;
    char err[160];
    if (t == NULL || line == NULL) {
        close(a->fd);
        free(t);
        t = NULL;
        goto out;
    }
    if (ub_tls_accept(t, &n->id, a->fd, UB_PREAUTH_TIMEOUT_S, err, sizeof(err)) != 0) {
        UB_LOGD("incoming from %s: %s", a->ip, err);
        free(t);
        t = NULL;
        goto out;
    }
    ub_tls_set_timeout(t, UB_PREAUTH_TIMEOUT_S);
    int l = ub_tls_read_line(t, line, UB_MAX_LINE);
    ub_hello_t h;
    if (l < 0 || ub_hello_parse(line, (size_t)l, &h) != 0) {
        UB_LOGD("incoming from %s: bad hello", a->ip);
        goto close;
    }
    pthread_mutex_lock(&n->lock);
    n->preauth--;
    counted = 0;
    pthread_mutex_unlock(&n->lock);
    if (h.v != UB_WIRE_VERSION) {
        char e[64];
        snprintf(e, sizeof(e), "unsupported protocol version %d", h.v);
        send_reply(n, t, 0, e);
    } else if (strcmp(h.op, UB_OP_PAIR) == 0) {
        handle_pair(n, t, a->ip, &h);
    } else if (strcmp(h.op, UB_OP_OFFER) == 0) {
        send_reply(n, t, 0, "this node does not hold connections for other nodes");
    } else {
        serve_arg_t *s = calloc(1, sizeof(*s));
        pthread_mutex_lock(&n->lock);
        int full = n->serving >= UB_MAX_SERVING;
        if (!full && s) {
            n->serving++;
        }
        pthread_mutex_unlock(&n->lock);
        if (full || s == NULL) {
            send_reply(n, t, 0, "too many sessions");
            free(s);
        } else {
            s->node = n;
            s->conn = t;
            s->hello = h;
            s->incoming = 1;
            free(line);
            line = NULL;
            handed = 1;
            serve_thread(s); // this thread serves it (and frees t)
        }
    }
close:
    if (!handed) {
        ub_tls_close(t, 1);
        free(t);
    }
out:
    if (counted) {
        pthread_mutex_lock(&n->lock);
        n->preauth--;
        pthread_mutex_unlock(&n->lock);
    }
    free(line);
    free(a);
    return NULL;
}

static void *listen_thread(void *p)
{
    ub_node_t *n = p;
    for (;;) {
        struct sockaddr_storage sa;
        socklen_t sl = sizeof(sa);
        int fd = accept(n->listen_fd, (struct sockaddr *)&sa, &sl);
        if (fd < 0) {
            pthread_mutex_lock(&n->lock);
            int running = n->running && n->listen_fd >= 0;
            pthread_mutex_unlock(&n->lock);
            if (!running) {
                break;
            }
            if (errno != EINTR && errno != ECONNABORTED) {
                sleep(1); // e.g. out of sockets: do not spin
            }
            continue;
        }
        accept_arg_t *a = calloc(1, sizeof(*a));
        pthread_mutex_lock(&n->lock);
        int ok = a != NULL && n->preauth < UB_MAX_PREAUTH;
        if (ok) {
            n->preauth++;
        }
        pthread_mutex_unlock(&n->lock);
        if (!ok) {
            free(a);
            close(fd);
            continue;
        }
        a->node = n;
        a->fd = fd;
        if (sa.ss_family == AF_INET) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)&sa)->sin_addr, a->ip, sizeof(a->ip));
#ifdef AF_INET6
        } else if (sa.ss_family == AF_INET6) {
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&sa)->sin6_addr, a->ip, sizeof(a->ip));
#endif
        }
        if (start_thread(accept_thread, a) != 0) {
            pthread_mutex_lock(&n->lock);
            n->preauth--;
            pthread_mutex_unlock(&n->lock);
            close(fd);
            free(a);
        }
    }
    return NULL;
}

int ub_node_listen(ub_node_t *n, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 4) != 0) {
        UB_LOGE("cannot listen on port %d (%d)", port, errno);
        close(fd);
        return -1;
    }
    pthread_mutex_lock(&n->lock);
    n->listen_fd = fd;
    n->listen_port = port;
    n->running = 1;
    pthread_mutex_unlock(&n->lock);
    if (start_thread(listen_thread, n) != 0) {
        pthread_mutex_lock(&n->lock);
        n->listen_fd = -1;
        n->listen_port = 0;
        pthread_mutex_unlock(&n->lock);
        close(fd);
        return -1;
    }
    UB_LOGI("listening on port %d", port);
    return 0;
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
    for (ub_active_t *a = n->active; a; a = a->next) {
        ub_tls_shutdown(a->conn);
    }
    int lfd = n->listen_fd;
    n->listen_fd = -1;
    n->listen_port = 0;
    pthread_cond_broadcast(&n->cond);
    pthread_mutex_unlock(&n->lock);
    if (lfd >= 0) {
        shutdown(lfd, SHUT_RDWR); // wakes accept
        close(lfd);
    }
}

int ub_node_in_use(const ub_node_status_t *st, const char *busid)
{
    for (int i = 0; i < st->session_active; i++) {
        if (strcmp(st->in_use[i], busid) == 0) {
            return 1;
        }
    }
    return 0;
}

void ub_node_status(ub_node_t *n, ub_node_status_t *st)
{
    pthread_mutex_lock(&n->lock);
    st->have_peer = n->have_peer;
    st->peer = n->peer;
    st->idle = n->idle;
    st->serving = n->serving;
    st->session_active = 0;
    for (ub_active_t *a = n->active; a && st->session_active < UB_BACKEND_MAX_DEVICES; a = a->next) {
        snprintf(st->in_use[st->session_active++], sizeof(st->in_use[0]), "%s", a->busid);
    }
    snprintf(st->last_err, sizeof(st->last_err), "%s", n->idle > 0 ? "" : n->last_err);
    st->listen_port = n->listen_port;
    pthread_mutex_unlock(&n->lock);
    st->code_valid_s = 0;
    st->code[0] = 0;
    if (ub_codes_active(&n->codes, st->code, &st->code_valid_s) == 0) {
        st->code_valid_s = 0;
    }
}
