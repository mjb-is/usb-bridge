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
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_pthread.h"
#include "esp_vfs_eventfd.h"
#else
#include <sys/eventfd.h>
#endif
#include <strings.h>

#include "ub_log.h"
#include "ub_rfc2217.h"
#include "ub_session.h"
#include "ub_usbip.h"

#define KEY_NODEKEY "nodekey"
#define KEY_SERIAL "serial" // one line per device in serial mode: key, baud, data bits, parity, stop bits (tabs)
#define KEY_PEER "peer"   // one peer (older firmware), moved to KEY_PEERS
#define KEY_PEERS "peers" // one line per peer: name, fp, host, port, reverse (tabs)
#define KEY_ACCESS "access" // one line per limited device: key, then allowed fps (tabs)
#define KEY_SHARE "sharekey"

// Go daemon backoff: 1, 2, 4, 8, 15, 30 s.
static const int backoff_s[] = {1, 2, 4, 8, 15, 30};

typedef struct ub_active {
    ub_tls_t *conn;
    char busid[UB_BUSID_SIZE];
    char key[128];
    char fp[UB_FP_LEN];             // who holds it
    char name[UB_NAME_MAX + 1];
    char how[UB_HOW_LEN];           // "USB/IP", "serial, RFC 2217, 115200 8N1" (under the lock)
    struct ub_active *next;
} ub_active_t;

static void drop_conns(ub_node_t *n, const char *fp);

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

// ext: the thread may have its stack in PSRAM (ESP). Only for threads that
// never write flash (NVS): the reverse connect slots (dial and wait) and the
// request threads (lists and device sessions; new device keys, and serial
// modes a peer switches, are stored by ub_node_tick; see flash_ok_here).
// Internal RAM cannot hold all their stacks.
static int start_thread_ex(void *(*fn)(void *), void *arg, int ext)
{
#ifdef ESP_PLATFORM
    esp_pthread_cfg_t c = esp_pthread_get_default_config();
    c.stack_size = UB_THREAD_STACK;
    c.inherit_cfg = false;
    c.thread_name = ext ? "ubslot" : "ubnode";
    c.stack_alloc_caps = ext && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 256 * 1024
                             ? MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
                             : MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    esp_pthread_set_cfg(&c);
#else
    (void)ext;
#endif
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, UB_THREAD_STACK);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int r = pthread_create(&th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return r == 0 ? 0 : -1;
}

static int start_thread(void *(*fn)(void *), void *arg) { return start_thread_ex(fn, arg, 0); }

// ---- peers (call with the lock held) ----

static ub_peer_slot_t *peer_by_fp(ub_node_t *n, const char *fp)
{
    for (int i = 0; i < UB_MAX_PEERS; i++) {
        if (n->peers[i].used && strcmp(n->peers[i].p.fp, fp) == 0) {
            return &n->peers[i];
        }
    }
    return NULL;
}

static ub_peer_slot_t *peer_by_name(ub_node_t *n, const char *name)
{
    for (int i = 0; i < UB_MAX_PEERS; i++) {
        if (n->peers[i].used && strcasecmp(n->peers[i].p.name, name) == 0) {
            return &n->peers[i];
        }
    }
    return NULL;
}

static ub_peer_slot_t *free_slot(ub_node_t *n)
{
    for (int i = 0; i < UB_MAX_PEERS; i++) {
        if (!n->peers[i].used) {
            return &n->peers[i];
        }
    }
    return NULL;
}

// The settings key for key (ub_node_settings_key). Lock held.
static void skey_locked(ub_node_t *n, const char *key, char *out, size_t cap)
{
    const char *at = strchr(key, '@');
    unsigned vid, pid;
    if (at != NULL && sscanf(key, "%4x:%4x@", &vid, &pid) == 2) {
        for (int i = 0; i < n->nfirst; i++) {
            if (n->first[i].vid == vid && n->first[i].pid == pid && strcmp(n->first[i].busid, at + 1) == 0) {
                snprintf(out, cap, "%.*s", (int)(at - key), key);
                return;
            }
        }
    }
    if (out != key) {
        snprintf(out, cap, "%s", key);
    }
}

void ub_node_settings_key(ub_node_t *n, const char *key, char *out, size_t cap)
{
    pthread_mutex_lock(&n->lock);
    skey_locked(n, key, out, cap);
    pthread_mutex_unlock(&n->lock);
}

// May the peer with fp use the device with key? Lock held.
static int allowed_locked(ub_node_t *n, const char *dkey, const char *fp)
{
    char key[128];
    skey_locked(n, dkey, key, sizeof(key));
    for (int i = 0; i < n->naccess; i++) {
        if (strcmp(n->access[i].key, key) == 0) {
            for (int j = 0; j < n->access[i].n; j++) {
                if (strcmp(n->access[i].fp[j], fp) == 0) {
                    return 1;
                }
            }
            return 0;
        }
    }
    return 1;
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

#define PEERS_BUF (UB_MAX_PEERS * 300)

// Writes the peer list. Lock held.
static int store_peers(ub_node_t *n)
{
    char *buf = malloc(PEERS_BUF);
    if (buf == NULL) {
        return -1;
    }
    size_t len = 0;
    for (int i = 0; i < UB_MAX_PEERS; i++) {
        const ub_peer_t *p = &n->peers[i].p;
        if (!n->peers[i].used) {
            continue;
        }
        // "-" for no host: empty fields would not survive the reader's strtok.
        int l = snprintf(buf + len, PEERS_BUF - len, "%s\t%s\t%s\t%d\t%d\n", p->name, p->fp, p->host[0] ? p->host : "-",
                         p->port, p->reverse);
        if (l < 0 || (size_t)l >= PEERS_BUF - len) {
            free(buf);
            return -1;
        }
        len += (size_t)l;
    }
    int r = len ? n->store.set(n->store.ctx, KEY_PEERS, (const uint8_t *)buf, len)
                : (n->store.erase ? n->store.erase(n->store.ctx, KEY_PEERS) : 0);
    free(buf);
    return r;
}

// Fields f[0..4] (name, fp, host or "-", port, reverse) into a peer. 0 or -1.
static int peer_from_fields(char **f, ub_peer_t *p)
{
    if (!f[4] || !ub_valid_name(f[0]) || strncmp(f[1], "sha256:", 7) != 0 || strlen(f[1]) != 71) {
        return -1;
    }
    memset(p, 0, sizeof(*p));
    snprintf(p->name, sizeof(p->name), "%s", f[0]);
    snprintf(p->fp, sizeof(p->fp), "%s", f[1]);
    snprintf(p->host, sizeof(p->host), "%s", strcmp(f[2], "-") == 0 ? "" : f[2]);
    p->port = atoi(f[3]);
    p->reverse = atoi(f[4]);
    return 0;
}

static void add_loaded(ub_node_t *n, const ub_peer_t *p)
{
    ub_peer_slot_t *s = peer_by_fp(n, p->fp);
    if (s == NULL) {
        s = free_slot(n);
    }
    if (s == NULL) {
        UB_LOGW("more stored peers than places, ignoring %s", p->name);
        return;
    }
    if (!s->used) {
        n->npeers++;
        s->gen++;
    }
    s->used = 1;
    s->p = *p;
}

static void load_peers(ub_node_t *n)
{
    char *buf = malloc(PEERS_BUF + 1);
    size_t len = 0;
    if (buf == NULL) {
        return;
    }
    if (n->store.get(n->store.ctx, KEY_PEERS, (uint8_t *)buf, PEERS_BUF, &len) == 0) {
        buf[len] = 0;
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *f[5] = {0}, *s2 = NULL;
            char *tok = strtok_r(line, "\t", &s2);
            for (int i = 0; i < 5 && tok; i++) {
                f[i] = tok;
                tok = strtok_r(NULL, "\t", &s2);
            }
            ub_peer_t p;
            if (peer_from_fields(f, &p) != 0) {
                UB_LOGW("a stored peer is unreadable, ignoring it");
                continue;
            }
            add_loaded(n, &p);
        }
        free(buf);
        return;
    }
    // Older firmware: one peer under KEY_PEER, five lines. Move it over.
    if (n->store.get(n->store.ctx, KEY_PEER, (uint8_t *)buf, 400, &len) == 0) {
        buf[len] = 0;
        char *save = NULL, *f[5] = {0};
        char *tok = strtok_r(buf, "\n", &save);
        for (int i = 0; i < 5 && tok; i++) {
            f[i] = tok;
            tok = strtok_r(NULL, "\n", &save);
        }
        ub_peer_t p;
        if (peer_from_fields(f, &p) == 0) {
            add_loaded(n, &p);
            if (store_peers(n) == 0) {
                n->store.erase(n->store.ctx, KEY_PEER);
                UB_LOGI("moved the stored peer %s to the peer list", p.name);
            }
        } else {
            UB_LOGW("stored peer is unreadable, ignoring it");
        }
    }
    free(buf);
}

#define ACCESS_BUF (UB_MAX_SETTINGS * (128 + UB_MAX_PEERS * UB_FP_LEN + 8))

static int store_access(ub_node_t *n)
{
    char *buf = malloc(ACCESS_BUF);
    if (buf == NULL) {
        return -1;
    }
    size_t len = 0;
    for (int i = 0; i < n->naccess; i++) {
        len += (size_t)snprintf(buf + len, ACCESS_BUF - len, "%s", n->access[i].key);
        for (int j = 0; j < n->access[i].n; j++) {
            len += (size_t)snprintf(buf + len, ACCESS_BUF - len, "\t%s", n->access[i].fp[j]);
        }
        len += (size_t)snprintf(buf + len, ACCESS_BUF - len, "\n");
    }
    int r = len ? n->store.set(n->store.ctx, KEY_ACCESS, (const uint8_t *)buf, len)
                : (n->store.erase ? n->store.erase(n->store.ctx, KEY_ACCESS) : 0);
    free(buf);
    return r;
}

static void load_access(ub_node_t *n)
{
    char *buf = malloc(ACCESS_BUF + 1);
    size_t len = 0;
    if (buf == NULL) {
        return;
    }
    if (n->store.get(n->store.ctx, KEY_ACCESS, (uint8_t *)buf, ACCESS_BUF, &len) == 0) {
        buf[len] = 0;
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line && n->naccess < UB_MAX_SETTINGS;
             line = strtok_r(NULL, "\n", &save)) {
            ub_access_t *a = &n->access[n->naccess];
            memset(a, 0, sizeof(*a));
            char *s2 = NULL;
            char *tok = strtok_r(line, "\t", &s2);
            if (tok == NULL) {
                continue;
            }
            snprintf(a->key, sizeof(a->key), "%s", tok);
            while ((tok = strtok_r(NULL, "\t", &s2)) != NULL && a->n < UB_MAX_PEERS) {
                snprintf(a->fp[a->n++], UB_FP_LEN, "%s", tok);
            }
            n->naccess++;
        }
    }
    free(buf);
}

#define SERIAL_BUF (UB_MAX_SETTINGS * (128 + 40))

static int store_serial(ub_node_t *n)
{
    char *buf = malloc(SERIAL_BUF);
    if (buf == NULL) {
        return -1;
    }
    size_t len = 0;
    for (int i = 0; i < n->nserial; i++) {
        const ub_line_t *l = &n->serial[i].line;
        len += (size_t)snprintf(buf + len, SERIAL_BUF - len, "%s\t%u\t%u\t%u\t%u\n", n->serial[i].key,
                                (unsigned)l->baud, l->data_bits, l->parity, l->stop_bits);
    }
    int r = len ? n->store.set(n->store.ctx, KEY_SERIAL, (const uint8_t *)buf, len)
                : (n->store.erase ? n->store.erase(n->store.ctx, KEY_SERIAL) : 0);
    free(buf);
    return r;
}

// 1 when this thread may write flash. On the ESP a thread whose stack is in
// PSRAM must not: writing flash turns the cache off, and with it PSRAM (the
// request threads, see start_thread_ex). Elsewhere always.
static int flash_ok_here(void)
{
#ifdef ESP_PLATFORM
    int probe = 0;
    return esp_ptr_internal(&probe);
#else
    return 1;
#endif
}

// Stores the serial modes now, or leaves them to ub_node_tick when this
// thread must not write flash. Lock held.
static int store_serial_here_or_later(ub_node_t *n)
{
    if (flash_ok_here()) {
        n->serial_dirty = 0;
        return store_serial(n);
    }
    n->serial_dirty = 1;
    return 0;
}

static void load_serial(ub_node_t *n)
{
    char *buf = malloc(SERIAL_BUF + 1);
    size_t len = 0;
    if (buf == NULL) {
        return;
    }
    if (n->store.get(n->store.ctx, KEY_SERIAL, (uint8_t *)buf, SERIAL_BUF, &len) == 0) {
        buf[len] = 0;
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line && n->nserial < UB_MAX_SETTINGS;
             line = strtok_r(NULL, "\n", &save)) {
            char *f[5] = {0}, *s2 = NULL;
            char *tok = strtok_r(line, "\t", &s2);
            for (int i = 0; i < 5 && tok; i++) {
                f[i] = tok;
                tok = strtok_r(NULL, "\t", &s2);
            }
            if (!f[4] || strlen(f[0]) >= sizeof(n->serial[0].key)) {
                UB_LOGW("a stored serial mode setting is unreadable, ignoring it");
                continue;
            }
            ub_line_t l = {(uint32_t)strtoul(f[1], NULL, 10), (uint8_t)atoi(f[2]), (uint8_t)atoi(f[3]),
                           (uint8_t)atoi(f[4])};
            if (l.baud < 50 || l.baud > 4000000 || l.data_bits < 5 || l.data_bits > 8 || l.parity > 4 ||
                l.stop_bits > 2) {
                UB_LOGW("a stored serial mode setting is out of range, ignoring it");
                continue;
            }
            ub_sermode_t *m = &n->serial[n->nserial++];
            snprintf(m->key, sizeof(m->key), "%s", f[0]);
            m->line = l;
        }
    }
    free(buf);
}

// The serial mode entry for key, or NULL. Lock held.
static ub_sermode_t *serial_locked(ub_node_t *n, const char *dkey)
{
    char key[128];
    skey_locked(n, dkey, key, sizeof(key));
    for (int i = 0; i < n->nserial; i++) {
        if (strcmp(n->serial[i].key, key) == 0) {
            return &n->serial[i];
        }
    }
    return NULL;
}

int ub_node_get_serial(ub_node_t *n, const char *key, ub_line_t *line)
{
    pthread_mutex_lock(&n->lock);
    ub_sermode_t *m = serial_locked(n, key);
    if (m && line) {
        *line = m->line;
    }
    pthread_mutex_unlock(&n->lock);
    return m != NULL;
}

int ub_node_set_serial(ub_node_t *n, const char *dkey, int on, const ub_line_t *line, char *err, size_t errcap)
{
    if (dkey == NULL || !dkey[0] || strlen(dkey) >= sizeof(n->serial[0].key)) {
        snprintf(err, errcap, "no such device");
        return -1;
    }
    char key[128];
    ub_node_settings_key(n, dkey, key, sizeof(key));
    ub_line_t l = UB_LINE_DEFAULT;
    if (line) {
        l = *line;
    }
    if (on && (l.baud < 50 || l.baud > 4000000 || l.data_bits < 5 || l.data_bits > 8 || l.parity > 4 ||
               l.stop_bits > 2)) {
        snprintf(err, errcap, "invalid line settings");
        return -1;
    }
    pthread_mutex_lock(&n->lock);
    ub_sermode_t *m = serial_locked(n, key);
    int was_on = m != NULL;
    if (on && m) {
        m->line = l;
    } else if (on) {
        if (n->nserial == UB_MAX_SETTINGS) {
            pthread_mutex_unlock(&n->lock);
            snprintf(err, errcap, "too many devices in serial mode");
            return -1;
        }
        m = &n->serial[n->nserial++];
        snprintf(m->key, sizeof(m->key), "%s", key);
        m->line = l;
    } else if (m) {
        int idx = (int)(m - n->serial);
        memmove(&n->serial[idx], &n->serial[idx + 1], sizeof(ub_sermode_t) * (size_t)(n->nserial - idx - 1));
        n->nserial--;
    }
    // A session in the other mode ends; the peer comes back in this one.
    // (Changing only the line settings leaves a serial session alone.)
    if (was_on != on) {
        for (ub_active_t *a = n->active; a; a = a->next) {
            char ak[128];
            skey_locked(n, a->key, ak, sizeof(ak));
            if (strcmp(ak, key) == 0) {
                ub_tls_shutdown(a->conn);
            }
        }
    }
    int r = store_serial_here_or_later(n);
    pthread_mutex_unlock(&n->lock);
    if (r != 0) {
        snprintf(err, errcap, "storing the setting failed");
        return -1;
    }
    char lt[24];
    ub_line_text(&l, lt, sizeof(lt));
    UB_LOGI("%s: %s", key, on ? "serial mode" : "USB/IP mode");
    if (on) {
        UB_LOGI("%s: plain connections use %s", key, lt);
    }
    return 0;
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
    load_peers(n);
    load_access(n);
    load_serial(n);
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
    for (int i = 0; i < UB_MAX_PEERS; i++) {
        const ub_peer_t *p = &n->peers[i].p;
        if (!n->peers[i].used) {
            continue;
        }
        ub_short_fp(p->fp, sfp);
        if (p->host[0]) {
            UB_LOGI("paired with %s at %s:%d (%s), reverse %s", p->name, p->host, p->port, sfp,
                    p->reverse ? "on" : "off");
        } else {
            UB_LOGI("paired with %s (%s), which connects here", p->name, sfp);
        }
    }
    return 0;
}

// ---- pairing ----

static int write_line(ub_tls_t *t, const char *line, int len)
{
    return len < 0 ? -1 : ub_tls_write(t, (const uint8_t *)line, (size_t)len);
}

#define FULL_MSG "already paired with the most nodes this device keeps (4): forget one first"

// Adds or updates a peer (by key) and stores the list. Lock held. 0 or -1.
static int put_peer(ub_node_t *n, const ub_peer_t *p, const char **why)
{
    ub_peer_slot_t *s = peer_by_fp(n, p->fp);
    if (s != NULL) {
        int moved = strcmp(s->p.host, p->host) != 0 || s->p.port != p->port || s->p.reverse != p->reverse;
        s->p = *p;
        if (moved) {
            drop_conns(n, p->fp); // reconnect to the new address
        }
    } else {
        // A different peer with the same name would be ambiguous on the page.
        ub_peer_slot_t *same = peer_by_name(n, p->name);
        if (same != NULL) {
            *why = "a different node with that name is already paired: forget it first";
            return -1;
        }
        s = free_slot(n);
        if (s == NULL) {
            *why = FULL_MSG;
            return -1;
        }
        // idle and slot_conn belong to slot threads that may still be
        // leaving: they settle them, so they are not reset here.
        s->last_err[0] = 0;
        s->used = 1;
        s->gen++;
        s->p = *p;
        n->npeers++;
    }
    if (store_peers(n) != 0) {
        *why = "storing the pairing failed";
        return -1;
    }
    pthread_cond_broadcast(&n->cond);
    return 0;
}

int ub_node_pair(ub_node_t *n, const char *addr, const char *code, int reverse, char *err, size_t errcap,
                 char peer_name[UB_NAME_MAX + 1])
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
    // Full: refuse before the other node pairs, unless this is a known
    // peer's address (pairing again with it is fine).
    pthread_mutex_lock(&n->lock);
    int full = n->npeers >= UB_MAX_PEERS;
    for (int i = 0; full && i < UB_MAX_PEERS; i++) {
        full = !(n->peers[i].used && strcmp(n->peers[i].p.host, host) == 0 && n->peers[i].p.port == port);
    }
    pthread_mutex_unlock(&n->lock);
    if (full) {
        snprintf(err, errcap, FULL_MSG);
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
    ub_peer_t np = {0};
    snprintf(np.name, sizeof(np.name), "%s", r.name);
    memcpy(np.fp, server_fp, sizeof(np.fp));
    snprintf(np.host, sizeof(np.host), "%s", host);
    np.port = port;
    np.reverse = reverse;
    const char *why = NULL;
    pthread_mutex_lock(&n->lock);
    int st = put_peer(n, &np, &why);
    pthread_mutex_unlock(&n->lock);
    if (st != 0) {
        snprintf(err, errcap, "the other node accepted, but %s", why);
        goto out;
    }
    if (peer_name) {
        snprintf(peer_name, UB_NAME_MAX + 1, "%s", r.name);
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

// Ends the connections of the peer with fp (idle ones and sessions). Lock
// held.
static void drop_conns(ub_node_t *n, const char *fp)
{
    ub_peer_slot_t *s = peer_by_fp(n, fp);
    for (int i = 0; s && i < UB_STANDBY_SLOTS; i++) {
        if (s->slot_conn[i]) {
            ub_tls_shutdown(s->slot_conn[i]);
        }
    }
    for (ub_active_t *a = n->active; a; a = a->next) {
        if (strcmp(a->fp, fp) == 0) {
            ub_tls_shutdown(a->conn);
        }
    }
}

int ub_node_unpair(ub_node_t *n, const char *name)
{
    pthread_mutex_lock(&n->lock);
    ub_peer_slot_t *s = name ? peer_by_name(n, name) : NULL;
    if (s == NULL) {
        pthread_mutex_unlock(&n->lock);
        return -1;
    }
    char fp[UB_FP_LEN];
    memcpy(fp, s->p.fp, sizeof(fp));
    drop_conns(n, fp);
    s->used = 0;
    s->gen++;
    memset(&s->p, 0, sizeof(s->p));
    s->last_err[0] = 0;
    n->npeers--;
    int r = store_peers(n);
    // Out of every access list (a list that becomes empty stays: nobody).
    int changed = 0;
    for (int i = 0; i < n->naccess; i++) {
        ub_access_t *a = &n->access[i];
        for (int j = 0; j < a->n; j++) {
            if (strcmp(a->fp[j], fp) == 0) {
                memmove(a->fp[j], a->fp[j + 1], (size_t)(a->n - j - 1) * UB_FP_LEN);
                a->n--;
                j--;
                changed = 1;
            }
        }
    }
    if (changed) {
        store_access(n);
    }
    pthread_cond_broadcast(&n->cond);
    pthread_mutex_unlock(&n->lock);
    return r;
}

int ub_node_set_access(ub_node_t *n, const char *dkey, int all, const char *const *names, int nnames, char *err,
                       size_t errcap)
{
    if (dkey == NULL || !dkey[0] || strlen(dkey) >= sizeof(n->access[0].key)) {
        snprintf(err, errcap, "no such device");
        return -1;
    }
    pthread_mutex_lock(&n->lock);
    char key[128];
    skey_locked(n, dkey, key, sizeof(key));
    ub_access_t a = {0};
    snprintf(a.key, sizeof(a.key), "%s", key);
    for (int i = 0; !all && i < nnames; i++) {
        ub_peer_slot_t *s = peer_by_name(n, names[i]);
        if (s == NULL) {
            snprintf(err, errcap, "no paired node \"%.60s\"", names[i]);
            pthread_mutex_unlock(&n->lock);
            return -1;
        }
        int dup = 0;
        for (int j = 0; j < a.n; j++) {
            dup |= strcmp(a.fp[j], s->p.fp) == 0;
        }
        if (!dup && a.n < UB_MAX_PEERS) {
            memcpy(a.fp[a.n++], s->p.fp, UB_FP_LEN);
        }
    }
    int idx = -1;
    for (int i = 0; i < n->naccess; i++) {
        if (strcmp(n->access[i].key, key) == 0) {
            idx = i;
        }
    }
    if (all) {
        if (idx >= 0) {
            memmove(&n->access[idx], &n->access[idx + 1], sizeof(ub_access_t) * (size_t)(n->naccess - idx - 1));
            n->naccess--;
        }
    } else if (idx >= 0) {
        n->access[idx] = a;
    } else if (n->naccess < UB_MAX_SETTINGS) {
        n->access[n->naccess++] = a;
    } else {
        snprintf(err, errcap, "too many devices with limited access");
        pthread_mutex_unlock(&n->lock);
        return -1;
    }
    // A session already running goes on; the next attach is checked.
    int r = store_access(n);
    pthread_mutex_unlock(&n->lock);
    if (r != 0) {
        snprintf(err, errcap, "storing the access list failed");
    }
    return r;
}

int ub_node_get_access(ub_node_t *n, const char *dkey, char names[UB_MAX_PEERS][UB_NAME_MAX + 1], int *nnames)
{
    *nnames = 0;
    pthread_mutex_lock(&n->lock);
    char key[128];
    skey_locked(n, dkey, key, sizeof(key));
    int all = 1;
    for (int i = 0; i < n->naccess; i++) {
        if (strcmp(n->access[i].key, key) == 0) {
            all = 0;
            for (int j = 0; j < n->access[i].n; j++) {
                ub_peer_slot_t *s = peer_by_fp(n, n->access[i].fp[j]);
                if (s && *nnames < UB_MAX_PEERS) {
                    snprintf(names[(*nnames)++], UB_NAME_MAX + 1, "%s", s->p.name);
                }
            }
        }
    }
    pthread_mutex_unlock(&n->lock);
    return all;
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

// Marks devices without a serial number that share a model with another
// one plugged in (out[i].twin), and keeps, per model, the socket of the one
// that holds the plain key's settings: the one that was there alone last,
// or else the lowest bus id. Lock held.
static void mark_twins_locked(ub_node_t *n, ub_devinfo_t *out, int c)
{
    for (int i = 0; i < c; i++) {
        out[i].twin = 0;
    }
    for (int i = 0; i < c; i++) {
        const ub_usb_device_t *d = &out[i].dev;
        if (out[i].serial[0]) {
            continue;
        }
        int same = 0, seen_before = 0, low = i;
        for (int j = 0; j < c; j++) {
            if (!out[j].serial[0] && out[j].dev.id_vendor == d->id_vendor && out[j].dev.id_product == d->id_product) {
                same++;
                seen_before |= j < i;
                if (strcmp(out[j].dev.busid, out[low].dev.busid) < 0) {
                    low = j;
                }
            }
        }
        if (seen_before) {
            continue; // this model is done
        }
        int f = -1;
        for (int k = 0; k < n->nfirst; k++) {
            if (n->first[k].vid == d->id_vendor && n->first[k].pid == d->id_product) {
                f = k;
            }
        }
        if (f < 0) {
            if (n->nfirst == UB_MAX_SETTINGS) {
                memmove(&n->first[0], &n->first[1], sizeof(n->first[0]) * (UB_MAX_SETTINGS - 1));
                n->nfirst--;
            }
            f = n->nfirst++;
            n->first[f].vid = d->id_vendor;
            n->first[f].pid = d->id_product;
            n->first[f].busid[0] = 0;
        }
        if (same == 1) {
            snprintf(n->first[f].busid, sizeof(n->first[f].busid), "%s", d->busid);
            continue;
        }
        int keep = 0;
        for (int j = 0; j < c; j++) {
            if (!out[j].serial[0] && out[j].dev.id_vendor == d->id_vendor && out[j].dev.id_product == d->id_product) {
                out[j].twin = 1;
                keep |= strcmp(out[j].dev.busid, n->first[f].busid) == 0;
            }
        }
        if (!keep) {
            snprintf(n->first[f].busid, sizeof(n->first[f].busid), "%s", out[low].dev.busid);
        }
    }
}

static int list_devices(ub_node_t *n, ub_devinfo_t *out, int max);
int ub_node_list(ub_node_t *n, ub_devinfo_t *out, int max) { return list_devices(n, out, max); }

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
    pthread_mutex_lock(&n->lock);
    mark_twins_locked(n, out, c);
    // Remember new keys (newest last, the oldest goes when full).
    int changed = 0;
    for (int i = 0; i < c; i++) {
        char key[128];
        ub_device_base_key(&out[i], key, sizeof(key));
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
    // Written later by ub_node_tick: this may run on a thread whose stack
    // is in PSRAM, which must not write flash.
    if (changed) {
        n->known_dirty = 1;
    }
    pthread_mutex_unlock(&n->lock);
    return c;
}

void ub_node_tick(ub_node_t *n)
{
    char *joined = NULL;
    size_t jl = 0;
    pthread_mutex_lock(&n->lock);
    if (n->known_dirty && (joined = malloc(UB_MAX_KNOWN * 128 + 1)) != NULL) {
        n->known_dirty = 0;
        for (int k = 0; k < n->nknown; k++) {
            jl += (size_t)snprintf(joined + jl, UB_MAX_KNOWN * 128 + 1 - jl, "%s%s", k ? "\n" : "", n->known[k]);
        }
    }
    if (n->serial_dirty) {
        n->serial_dirty = 0;
        if (store_serial(n) != 0) {
            n->serial_dirty = 1; // tried again next tick
            UB_LOGW("storing the serial mode settings failed, trying again");
        }
    }
    pthread_mutex_unlock(&n->lock);
    if (joined) {
        if (jl == 0 && n->store.erase) {
            n->store.erase(n->store.ctx, KEY_SHARE); // every device forgotten
        } else {
            n->store.set(n->store.ctx, KEY_SHARE, (const uint8_t *)joined, jl);
        }
        free(joined);
    }
}

int ub_node_unplugged(ub_node_t *n, const ub_devinfo_t *present, int npresent, char out[][128], int max)
{
    int c = 0;
    pthread_mutex_lock(&n->lock);
    for (int k = 0; k < n->nknown && c < max; k++) {
        int here = 0;
        for (int i = 0; i < npresent; i++) {
            char key[128];
            ub_device_base_key(&present[i], key, sizeof(key));
            here |= strcmp(key, n->known[k]) == 0;
        }
        if (!here) {
            snprintf(out[c++], 128, "%s", n->known[k]);
        }
    }
    pthread_mutex_unlock(&n->lock);
    return c;
}

// Settings stored under key itself, or under "key@busid" (a twin, one of two
// of a model without a serial number, known by its socket).
static int settings_of(const char *skey, const char *known, const char *sk)
{
    size_t kl = strlen(known);
    return strcmp(skey, sk) == 0 || strcmp(skey, known) == 0 || (strncmp(skey, known, kl) == 0 && skey[kl] == '@');
}

int ub_node_forget(ub_node_t *n, const char *const *keys, int nkeys, const ub_devinfo_t *present, int npresent,
                   int *skipped, char *err, size_t errcap)
{
    int forgot = 0, access_changed = 0, serial_changed = 0;
    if (skipped) {
        *skipped = 0;
    }
    pthread_mutex_lock(&n->lock);
    for (int k = 0; k < n->nknown;) {
        int asked = nkeys < 0;
        for (int j = 0; j < nkeys && !asked; j++) {
            asked = strcmp(n->known[k], keys[j]) == 0;
        }
        if (!asked) {
            k++;
            continue;
        }
        int here = 0;
        for (int i = 0; i < npresent && !here; i++) {
            char pk[128];
            ub_device_base_key(&present[i], pk, sizeof(pk));
            here = strcmp(pk, n->known[k]) == 0;
        }
        if (here) {
            if (skipped && nkeys >= 0) {
                (*skipped)++;
            }
            k++;
            continue;
        }
        char sk[128];
        skey_locked(n, n->known[k], sk, sizeof(sk));
        for (int i = 0; i < n->naccess;) {
            if (settings_of(n->access[i].key, n->known[k], sk)) {
                memmove(&n->access[i], &n->access[i + 1], sizeof(ub_access_t) * (size_t)(n->naccess - i - 1));
                n->naccess--;
                access_changed = 1;
            } else {
                i++;
            }
        }
        for (int i = 0; i < n->nserial;) {
            if (settings_of(n->serial[i].key, n->known[k], sk)) {
                memmove(&n->serial[i], &n->serial[i + 1], sizeof(ub_sermode_t) * (size_t)(n->nserial - i - 1));
                n->nserial--;
                serial_changed = 1;
            } else {
                i++;
            }
        }
        memmove(n->known[k], n->known[k + 1], sizeof(n->known[0]) * (size_t)(n->nknown - k - 1));
        n->nknown--;
        n->known_dirty = 1;
        forgot++;
    }
    int r = 0;
    if (access_changed) {
        r |= store_access(n);
    }
    if (serial_changed) {
        r |= store_serial_here_or_later(n);
    }
    pthread_mutex_unlock(&n->lock);
    if (forgot) {
        ub_node_tick(n); // writes the shorter list of devices seen now, once
    }
    if (nkeys > 0 && !forgot) {
        snprintf(err, errcap, skipped && *skipped ? "plugged in now: only unplugged devices can be forgotten"
                                                  : "no such device");
        return -1;
    }
    if (r != 0) {
        snprintf(err, errcap, "storing the device settings failed");
        return -1;
    }
    return forgot;
}

// The session holding busid, or NULL. Lock held.
static ub_active_t *holder_locked(ub_node_t *n, const char *busid)
{
    for (ub_active_t *a = n->active; a; a = a->next) {
        if (strcmp(a->busid, busid) == 0) {
            return a;
        }
    }
    return NULL;
}

// Drops the devices fp may not use from devs (keeps the order). Returns the
// new count.
static int filter_allowed(ub_node_t *n, ub_devinfo_t *devs, int c, const char *fp)
{
    int o = 0;
    pthread_mutex_lock(&n->lock);
    for (int i = 0; i < c; i++) {
        char key[128];
        ub_device_key(&devs[i], key, sizeof(key));
        if (allowed_locked(n, key, fp)) {
            if (o != i) {
                devs[o] = devs[i];
            }
            o++;
        }
    }
    pthread_mutex_unlock(&n->lock);
    return o;
}

static void serve_list(ub_node_t *n, ub_tls_t *t)
{
    // On the heap: thread stacks are small on the ESP.
    ub_devinfo_t *devs = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_devinfo_t));
    ub_wire_device_t *w = ub_list_calloc(UB_BACKEND_MAX_DEVICES + UB_MAX_KNOWN, sizeof(ub_wire_device_t));
    char(*gone)[128] = ub_list_calloc(UB_MAX_KNOWN, sizeof(char[128]));
    char *line = ub_list_calloc(1, UB_MAX_LIST_LINE);
    // Names of the holders, copied out under the lock.
    char(*by)[UB_NAME_MAX + 1] = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(char[UB_NAME_MAX + 1]));
    if (devs && w && gone && line && by) {
        int all = list_devices(n, devs, UB_BACKEND_MAX_DEVICES);
        // Unplugged ones are worked out from every device, then both lists
        // are cut to what this peer may use.
        int ng = ub_node_unplugged(n, devs, all, gone, UB_MAX_KNOWN);
        int c = filter_allowed(n, devs, all, t->peer_fp);
        int nw = 0;
        pthread_mutex_lock(&n->lock);
        for (int i = 0; i < c; i++) {
            ub_active_t *h = holder_locked(n, devs[i].dev.busid);
            w[nw].info = &devs[i];
            w[nw].in_use = h != NULL;
            snprintf(by[i], UB_NAME_MAX + 1, "%s", h == NULL || strcmp(h->fp, t->peer_fp) == 0 ? "you" : h->name);
            w[nw].in_use_by = by[i];
            char key[128];
            ub_device_key(&devs[i], key, sizeof(key));
            w[nw].mode = serial_locked(n, key) ? "serial" : NULL;
            w[nw].can_serial = w[nw].mode != NULL || ub_serial_kind(&devs[i]) != 0;
            nw++;
        }
        for (int i = 0; i < ng; i++) {
            if (allowed_locked(n, gone[i], t->peer_fp)) {
                w[nw++].share_key = gone[i];
            }
        }
        pthread_mutex_unlock(&n->lock);
        write_line(t, line, ub_reply_list_encode(line, UB_MAX_LIST_LINE, n->name, w, nw));
    }
    free(devs);
    free(w);
    free(gone);
    free(line);
    free(by);
}

static void wake(void *arg)
{
    int fd = (int)(intptr_t)arg;
    uint64_t one = 1;
    ssize_t r = write(fd, &one, sizeof(one));
    (void)r;
}

static int session_write(void *io, const uint8_t *p, size_t len) { return ub_tls_write(io, p, len); }

static int64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

// While isochronous URBs (audio) are pending, replies go out at most every
// UB_ISO_FLUSH_US: an audio stream completes a URB every millisecond, and a
// write each time (a TLS record, a TCP segment) cost most of a CPU core on
// the ESP32-P4. Linux keeps about 18 ms of audio in flight, so 3 ms more is
// harmless.
#define UB_ISO_FLUSH_US 3000

// Runs an imported device until the connection ends.
static void run_session(ub_node_t *n, ub_tls_t *t, ub_session_t *s, int wakefd)
{
    uint8_t *buf = malloc(4096);
    if (buf == NULL) {
        return;
    }
    ub_tls_set_nonblock(t, 1);
    int reads = 0; // reads since the last flush
    int64_t last_flush = 0;
    int64_t hold_us = 0; // a flush held back this long (isochronous pacing)
    for (;;) {
        // Commands usually come in bursts (a driver resubmitting its URBs):
        // take in what is already here before answering, so the replies go
        // out in one write. Bounded, so a busy peer still gets answers.
        hold_us = 0;
        if (reads == 0 || reads >= 32) {
            int64_t now = mono_us();
            if (ub_session_iso_pending(s) > 0 && now - last_flush < UB_ISO_FLUSH_US) {
                hold_us = UB_ISO_FLUSH_US - (now - last_flush);
            } else {
                if (ub_session_flush(s) != UB_OK) {
                    UB_LOGW("session: write failed");
                    break;
                }
                last_flush = now;
                reads = 0;
            }
        }
        if (ub_session_device_gone(s)) {
            UB_LOGI("session: device unplugged, ending");
            break;
        }
        if (reads > 0 && hold_us == 0 && ub_tls_pending(t) == 0) {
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
            // A held flush: wake when it is due, or earlier for input.
            struct timeval hold = {(time_t)(hold_us / 1000000), (suseconds_t)(hold_us % 1000000)};
            int r = select(maxfd + 1, &rfds, NULL, NULL, hold_us > 0 ? &hold : NULL);
            if (r == 0) {
                reads = 0; // the held flush is due
                continue;
            }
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

// Takes busid for mine. Held by the same peer: its old session ends (its
// connection must be dead, or it would not import again). Held by another
// peer: refused (1), one user at a time. 0 when taken, -1 on timeout.
static int take_over(ub_node_t *n, ub_active_t *mine)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&n->lock);
    ub_active_t *old = find_active(n, mine->busid);
    if (old && strcmp(old->fp, mine->fp) != 0) {
        UB_LOGI("%s asked for by %s: in use by %s", mine->busid, mine->name, old->name);
        pthread_mutex_unlock(&n->lock);
        return 1;
    }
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
    ub_devinfo_t *devs = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_devinfo_t));
    int c = devs ? list_devices(n, devs, UB_BACKEND_MAX_DEVICES) : 0;
    c = devs ? filter_allowed(n, devs, c, t->peer_fp) : 0; // not allowed: as if not there
    int found = 0;
    char why[96] = "";
    char key[128] = "";
    for (int i = 0; i < c; i++) {
        if (strcmp(devs[i].dev.busid, busid) == 0) {
            found = 1;
            snprintf(why, sizeof(why), "%s", devs[i].unavailable);
            ub_device_key(&devs[i], key, sizeof(key));
        }
    }
    free(devs);
    if (found && !why[0] && ub_node_get_serial(n, key, NULL)) {
        snprintf(why, sizeof(why), "it is in serial mode (switch it to USB/IP on the ESP's page)");
    }
#ifdef ESP_PLATFORM
    // Each device in use takes some internal RAM (network buffers, USB
    // transfers); below this the board would start dropping sessions.
    if (found && !why[0] && heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < UB_SESSION_MIN_INTERNAL) {
        snprintf(why, sizeof(why), "the board is short of memory: too many devices in use at once");
    }
#endif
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
    snprintf(mine.key, sizeof(mine.key), "%s", key);
    snprintf(mine.how, sizeof(mine.how), "USB/IP");
    memcpy(mine.fp, t->peer_fp, sizeof(mine.fp));
    pthread_mutex_lock(&n->lock);
    ub_peer_slot_t *ps = peer_by_fp(n, t->peer_fp);
    snprintf(mine.name, sizeof(mine.name), "%s", ps ? ps->p.name : "?");
    pthread_mutex_unlock(&n->lock);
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
        ub_devinfo_t *devs = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_devinfo_t));
        ub_usb_device_t *recs = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_usb_device_t));
        if (devs && recs) {
            int c = list_devices(n, devs, UB_BACKEND_MAX_DEVICES);
            c = filter_allowed(n, devs, c, t->peer_fp);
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

// ---- serial bridge mode (op "serial", PROTOCOL.md section 7) ----

typedef struct {
    ub_node_t *n;
    ub_tls_t *t;
    ub_serdev_t *sd;
    ub_active_t *act;
    int rfc_on;
    ub_rfc_t rfc;
    int werr;      // a write to the peer failed
    uint64_t dropped;
} ser_ctx_t;

static void ser_how(ser_ctx_t *c)
{
    ub_line_t l;
    ub_serdev_get_line(c->sd, &l);
    char lt[24];
    ub_line_text(&l, lt, sizeof(lt));
    pthread_mutex_lock(&c->n->lock);
    snprintf(c->act->how, sizeof(c->act->how), "serial, %s, %s", c->rfc_on ? "RFC 2217" : "raw", lt);
    pthread_mutex_unlock(&c->n->lock);
}

static void rfc_send(void *arg, const uint8_t *p, size_t n)
{
    ser_ctx_t *c = arg;
    if (!c->werr && ub_tls_write(c->t, p, n) != 0) {
        c->werr = 1;
    }
}

static void rfc_data(void *arg, const uint8_t *p, size_t n)
{
    ser_ctx_t *c = arg;
    size_t took = ub_serdev_write(c->sd, p, n);
    c->dropped += n - took; // cannot happen: reads are sized to the room
}

static int set_line_field(ser_ctx_t *c, ub_line_t *l)
{
    if (ub_serdev_set_line(c->sd, l) != 0) {
        return -1;
    }
    ser_how(c);
    return 0;
}

static uint32_t rfc_baud(void *arg, uint32_t want)
{
    ser_ctx_t *c = arg;
    ub_line_t l;
    ub_serdev_get_line(c->sd, &l);
    if (want) {
        l.baud = want;
        set_line_field(c, &l);
        ub_serdev_get_line(c->sd, &l);
    }
    return l.baud;
}

static int rfc_datasize(void *arg, int want)
{
    ser_ctx_t *c = arg;
    ub_line_t l;
    ub_serdev_get_line(c->sd, &l);
    if (want) {
        l.data_bits = (uint8_t)want;
        set_line_field(c, &l);
        ub_serdev_get_line(c->sd, &l);
    }
    return l.data_bits;
}

static int rfc_parity(void *arg, int want)
{
    ser_ctx_t *c = arg;
    ub_line_t l;
    ub_serdev_get_line(c->sd, &l);
    if (want >= 1 && want <= 5) {
        l.parity = (uint8_t)(want - 1); // RFC 1 none, 2 odd, 3 even, 4 mark, 5 space
        set_line_field(c, &l);
        ub_serdev_get_line(c->sd, &l);
    }
    return l.parity + 1;
}

static int rfc_stopsize(void *arg, int want)
{
    ser_ctx_t *c = arg;
    ub_line_t l;
    ub_serdev_get_line(c->sd, &l);
    if (want >= 1 && want <= 3) {
        l.stop_bits = (uint8_t)(want == 1 ? 0 : want == 2 ? 2 : 1); // RFC 1 one, 2 two, 3 one and a half
        set_line_field(c, &l);
        ub_serdev_get_line(c->sd, &l);
    }
    return l.stop_bits == 0 ? 1 : l.stop_bits == 2 ? 2 : 3;
}

static int rfc_control(void *arg, int v)
{
    ser_ctx_t *c = arg;
    int dtr, rts;
    ub_serdev_get_lines(c->sd, &dtr, &rts);
    switch (v) {
    case 0: case 1: case 2: case 3:
        return 1; // flow control: none (XON/XOFF and hardware are not offered)
    case 4: return 6; // break state: off
    case 5: return ub_serdev_brk(c->sd, 1) == 0 ? 5 : 6;
    case 6: ub_serdev_brk(c->sd, 0); return 6;
    case 7: return dtr ? 8 : 9;
    case 8: case 9:
        ub_serdev_set_lines(c->sd, v == 8, rts);
        ub_serdev_get_lines(c->sd, &dtr, &rts);
        return dtr ? 8 : 9;
    case 10: return rts ? 11 : 12;
    case 11: case 12:
        ub_serdev_set_lines(c->sd, dtr, v == 11);
        ub_serdev_get_lines(c->sd, &dtr, &rts);
        return rts ? 11 : 12;
    default:
        return 14; // inbound flow control: none
    }
}

static void rfc_purge(void *arg, int what)
{
    ser_ctx_t *c = arg;
    ub_serdev_purge(c->sd, what & 1, what & 2);
}

static void run_serial(ser_ctx_t *c, int wakefd)
{
    uint8_t *in = malloc(1024), *raw = malloc(1024), *esc = malloc(2048);
    if (!in || !raw || !esc) {
        goto out;
    }
    ub_tls_t *t = c->t;
    ub_tls_set_timeout(t, 0);
    ub_tls_set_nonblock(t, 1);
    time_t stalled_since = 0; // the adapter took no data while we had some for it
    size_t last_pending = 0;
    for (;;) {
        ub_serdev_service(c->sd);
        if (ub_serdev_gone(c->sd)) {
            UB_LOGI("serial: device unplugged, ending");
            break;
        }
        // Adapter to peer (held while an RFC 2217 client asked to suspend).
        size_t k;
        while (!c->werr && !(c->rfc_on && c->rfc.suspended) && (k = ub_serdev_read(c->sd, raw, 1024)) > 0) {
            if (c->rfc_on) {
                size_t m = ub_rfc_escape(raw, k, esc, 2048);
                c->werr = ub_tls_write(t, esc, m) != 0;
            } else {
                c->werr = ub_tls_write(t, raw, k) != 0;
            }
        }
        if (c->rfc_on) {
            ub_rfc_modem(&c->rfc, ub_serdev_modem(c->sd));
        }
        if (c->werr) {
            UB_LOGI("serial: write to the peer failed, ending");
            break;
        }
        // Peer to adapter, only as much as fits (unescaping never grows).
        size_t room = ub_serdev_write_room(c->sd);
        int want = room >= 1024;
        if (!want) {
            // Not reading from the peer now, so a close or shutdown would go
            // unseen: look for it without taking data, and give up on an
            // adapter that takes nothing for a minute.
            uint8_t b;
            ssize_t pk = recv(t->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
            if (pk == 0 || (pk < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                UB_LOGI("serial: connection closed");
                break;
            }
            size_t pend = ub_serdev_tx_pending(c->sd);
            struct timespec mono;
            clock_gettime(CLOCK_MONOTONIC, &mono);
            if (pend != last_pending || stalled_since == 0) {
                last_pending = pend;
                stalled_since = mono.tv_sec;
            } else if (mono.tv_sec - stalled_since > 60) {
                UB_LOGW("serial: the adapter has taken no data for a minute, ending");
                break;
            }
        } else {
            stalled_since = 0;
        }
        int readable = want && ub_tls_pending(t) > 0;
        if (!readable) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(wakefd, &rfds);
            if (want) {
                FD_SET(t->fd, &rfds);
            }
            int maxfd = t->fd > wakefd ? t->fd : wakefd;
            struct timeval tv = {0, 200 * 1000}; // CP210x lines are polled
            int r = select(maxfd + 1, &rfds, NULL, NULL, &tv);
            if (r < 0) {
                if (errno == EINTR) {
                    continue;
                }
                UB_LOGW("serial: select failed (%d)", errno);
                break;
            }
            if (r > 0 && FD_ISSET(wakefd, &rfds)) {
                uint64_t v;
                ssize_t rr = read(wakefd, &v, sizeof(v));
                (void)rr;
            }
            readable = want && r > 0 && FD_ISSET(t->fd, &rfds);
        }
        if (!readable) {
            continue;
        }
        int r = ub_tls_read(t, in, 1024);
        if (r == UB_TLS_AGAIN) {
            continue;
        }
        if (r <= 0) {
            UB_LOGI("serial: connection closed (%d)", r);
            break;
        }
        if (c->rfc_on) {
            ub_rfc_input(&c->rfc, in, (size_t)r);
        } else {
            rfc_data(c, in, (size_t)r);
        }
    }
out:
    free(in);
    free(raw);
    free(esc);
}

static void serve_serial(ub_node_t *n, ub_tls_t *t, const ub_hello_t *hl)
{
    int rfc_on = strcmp(hl->mode, "rfc2217") == 0;
    if (!rfc_on && hl->mode[0] && strcmp(hl->mode, "raw") != 0) {
        send_reply(n, t, 0, "unknown serial mode (raw or rfc2217)");
        return;
    }
    ub_devinfo_t *devs = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_devinfo_t));
    if (devs == NULL) {
        send_reply(n, t, 0, "out of memory");
        return;
    }
    int c = list_devices(n, devs, UB_BACKEND_MAX_DEVICES);
    c = filter_allowed(n, devs, c, t->peer_fp);
    int idx = -1;
    for (int i = 0; i < c; i++) {
        if (strcmp(devs[i].dev.busid, hl->device) == 0) {
            idx = i;
        }
    }
    char key[128] = "", why[96] = "";
    if (idx >= 0) {
        ub_device_key(&devs[idx], key, sizeof(key));
        snprintf(why, sizeof(why), "%s", devs[idx].unavailable);
    }
    free(devs);
    ub_line_t line;
    if (idx < 0) {
        send_reply(n, t, 0, "no such device");
        return;
    }
    if (!ub_node_get_serial(n, key, &line)) {
        send_reply(n, t, 0, "this device is shared as USB/IP, not as a serial port");
        return;
    }
    if (why[0]) {
        send_reply(n, t, 0, why);
        return;
    }
    ub_active_t *mine = calloc(1, sizeof(*mine));
    if (mine == NULL) {
        send_reply(n, t, 0, "out of memory");
        return;
    }
    mine->conn = t;
    snprintf(mine->busid, sizeof(mine->busid), "%s", hl->device);
    snprintf(mine->key, sizeof(mine->key), "%s", key);
    memcpy(mine->fp, t->peer_fp, sizeof(mine->fp));
    snprintf(mine->how, sizeof(mine->how), "serial");
    char holder[UB_NAME_MAX + 1] = "";
    pthread_mutex_lock(&n->lock);
    ub_peer_slot_t *ps = peer_by_fp(n, t->peer_fp);
    snprintf(mine->name, sizeof(mine->name), "%s", ps ? ps->p.name : "?");
    ub_active_t *h = holder_locked(n, mine->busid);
    if (h) {
        snprintf(holder, sizeof(holder), "%s", h->name);
    }
    pthread_mutex_unlock(&n->lock);
#ifdef ESP_PLATFORM
    // As for USB/IP: a serial session takes internal RAM too (its TLS link,
    // buffers and the USB transfers). Taking over from the current user
    // frees theirs, so only a new session is checked.
    if (!holder[0] && heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < UB_SESSION_MIN_INTERNAL) {
        const char *e = "the board is short of memory: too many devices in use at once";
        UB_LOGW("serial of %s refused: %s", mine->busid, e);
        send_reply(n, t, 0, e);
        free(mine);
        return;
    }
#endif
    int tk = take_over(n, mine);
    if (tk != 0) {
        char e[128];
        if (tk == 1) {
            snprintf(e, sizeof(e), "in use by %s", holder[0] ? holder : "another node");
        } else {
            snprintf(e, sizeof(e), "the device is busy");
        }
        send_reply(n, t, 0, e);
        free(mine);
        return;
    }
    int wakefd = eventfd(0, 0);
    ser_ctx_t *cx = calloc(1, sizeof(*cx));
    char err[96] = "out of memory";
    ub_serdev_t *sd = NULL;
    if (wakefd >= 0 && cx &&
        ub_serdev_open(n->backend, mine->busid, &line, wake, (void *)(intptr_t)wakefd, &sd, err, sizeof(err)) == 0) {
        cx->n = n;
        cx->t = t;
        cx->sd = sd;
        cx->act = mine;
        cx->rfc_on = rfc_on;
        if (rfc_on) {
            ub_rfc_ops_t ops = {cx, rfc_send, rfc_data, rfc_baud, rfc_datasize, rfc_parity, rfc_stopsize, rfc_control,
                                rfc_purge};
            ub_rfc_init(&cx->rfc, &ops);
        }
        ser_how(cx);
        if (send_reply(n, t, 1, NULL) == 0) {
            UB_LOGI("serial started: %s (%s) for %s, %s", mine->busid, ub_serial_kind_name(ub_serdev_kind(sd)),
                    mine->name, mine->how);
            run_serial(cx, wakefd);
            uint64_t rx, tx;
            ub_serdev_counts(sd, &rx, &tx);
            UB_LOGI("serial of %s ended: %llu bytes from the device, %llu to it", mine->busid, (unsigned long long)rx,
                    (unsigned long long)tx);
        }
        ub_serdev_close(sd);
    } else {
        UB_LOGW("serial of %s refused: %s", mine->busid, err);
        send_reply(n, t, 0, err);
    }
    free(cx);
    if (wakefd >= 0) {
        close(wakefd);
    }
    pthread_mutex_lock(&n->lock);
    remove_active(n, mine);
    pthread_cond_broadcast(&n->cond);
    pthread_mutex_unlock(&n->lock);
    free(mine);
}

// The peer asks for a device it may use to be offered over USB/IP or as a
// serial port (Go: serveMode). Plain connections then use the default line
// settings unless the device is in serial mode already.
static void serve_mode(ub_node_t *n, ub_tls_t *t, const ub_hello_t *hl)
{
    int serial = strcmp(hl->mode, "serial") == 0;
    if (!serial && strcmp(hl->mode, "usbip") != 0) {
        send_reply(n, t, 0, "unknown mode (usbip or serial)");
        return;
    }
    ub_devinfo_t *devs = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_devinfo_t));
    if (devs == NULL) {
        send_reply(n, t, 0, "out of memory");
        return;
    }
    int c = list_devices(n, devs, UB_BACKEND_MAX_DEVICES);
    c = filter_allowed(n, devs, c, t->peer_fp);
    char key[128] = "";
    int kind = 0;
    for (int i = 0; i < c; i++) {
        if (strcmp(devs[i].dev.busid, hl->device) == 0) {
            ub_device_key(&devs[i], key, sizeof(key));
            kind = ub_serial_kind(&devs[i]);
        }
    }
    free(devs);
    if (!key[0]) {
        send_reply(n, t, 0, "no such device");
        return;
    }
    pthread_mutex_lock(&n->lock);
    int now = serial_locked(n, key) != NULL;
    ub_active_t *h = holder_locked(n, hl->device);
    int other = h != NULL && strcmp(h->fp, t->peer_fp) != 0;
    pthread_mutex_unlock(&n->lock);
    if (now == serial) {
        send_reply(n, t, 1, NULL);
        return;
    }
    if (other) {
        send_reply(n, t, 0, "another node is using the device now");
        return;
    }
    if (serial && !kind) {
        send_reply(n, t, 0, "this device cannot be shared as a serial port");
        return;
    }
    char err[96] = "";
    if (ub_node_set_serial(n, key, serial, NULL, err, sizeof(err)) != 0) {
        send_reply(n, t, 0, err);
        return;
    }
    send_reply(n, t, 1, NULL);
}

typedef struct {
    ub_node_t *node;
    ub_tls_t *conn;
    ub_hello_t hello;
    int incoming; // the peer dialled us (else: a connection we offered)
} serve_arg_t;

// Answers one request from a peer: on a connection we offered (Go:
// serveReverse) or one it opened to our listener (Go: serveOp).
static void serve_request(serve_arg_t *a)
{
    ub_node_t *n = a->node;
    ub_tls_t *t = a->conn;
    ub_tls_set_timeout(t, 30);
    pthread_mutex_lock(&n->lock);
    ub_peer_slot_t *ps = peer_by_fp(n, t->peer_fp);
    int ok = ps != NULL && (a->incoming || ps->p.reverse);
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
    } else if (strcmp(a->hello.op, UB_OP_SERIAL) == 0) {
        if (n->backend == NULL) {
            send_reply(n, t, 0, "sharing is not supported on this platform");
        } else {
            serve_serial(n, t, &a->hello);
        }
    } else if (strcmp(a->hello.op, UB_OP_MODE) == 0) {
        if (n->backend == NULL) {
            send_reply(n, t, 0, "sharing is not supported on this platform");
        } else {
            serve_mode(n, t, &a->hello);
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

// A peer pairs with a code this node issued (Go: handlePair). It is added
// (or updated) as a peer connecting here (no address, no reverse connect).
static void handle_pair(ub_node_t *n, ub_tls_t *t, const char *ip, const ub_hello_t *h)
{
    char line[512];
    if (!ub_valid_name(h->name)) {
        write_line(t, line, ub_reply_encode(line, sizeof(line), 0, "invalid node name", n->name));
        return;
    }
    pthread_mutex_lock(&n->lock);
    int full = n->npeers >= UB_MAX_PEERS && peer_by_fp(n, t->peer_fp) == NULL;
    pthread_mutex_unlock(&n->lock);
    if (full) {
        // Before the code is used up, so it still works after a Forget.
        write_line(t, line, ub_reply_encode(line, sizeof(line), 0, FULL_MSG, n->name));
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
    ub_peer_t np = {0};
    ub_peer_slot_t *old = peer_by_fp(n, t->peer_fp);
    if (old != NULL) {
        np = old->p; // same node again: new name only
    }
    snprintf(np.name, sizeof(np.name), "%s", h->name);
    memcpy(np.fp, t->peer_fp, sizeof(np.fp));
    const char *why = NULL;
    int st = put_peer(n, &np, &why);
    pthread_mutex_unlock(&n->lock);
    if (st != 0) {
        memset(code, 0, sizeof(code));
        write_line(t, line, ub_reply_encode(line, sizeof(line), 0, why, n->name));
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
            // Its own thread with a PSRAM stack (sessions can be long; this
            // thread's internal stack is for pairing, which writes flash).
            if (start_thread_ex(serve_thread, s, 1) == 0) {
                handed = 1;
            } else {
                pthread_mutex_lock(&n->lock);
                n->serving--;
                pthread_mutex_unlock(&n->lock);
                send_reply(n, t, 0, "too many sessions");
                free(s);
            }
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
    int pi;   // peer slot
    int slot; // standby slot of that peer
} slot_arg_t;

// The error of peer slot pi's reverse connect, if it still holds peer gen.
static void set_err(ub_node_t *n, int pi, unsigned gen, const char *e)
{
    pthread_mutex_lock(&n->lock);
    if (n->peers[pi].gen == gen) {
        snprintf(n->peers[pi].last_err, sizeof(n->peers[pi].last_err), "%s", e);
    }
    pthread_mutex_unlock(&n->lock);
}

// One offer to peer slot pi: returns 0 once a request arrived (and was
// handed on), or -1 with err set.
static int offer_once(ub_node_t *n, int pi, int slot, unsigned gen, char *err, size_t errcap)
{
    pthread_mutex_lock(&n->lock);
    ub_peer_slot_t *ps = &n->peers[pi];
    ub_peer_t peer = ps->p;
    int have = ps->used && ps->gen == gen && ps->p.reverse;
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
    set_err(n, pi, gen, "");
    // Idle: no timeout, the peer sends nothing until it wants something.
    ub_tls_set_timeout(t, 0);
    pthread_mutex_lock(&n->lock);
    int same = ps->used && ps->gen == gen;
    if (same) {
        ps->idle++;
        ps->slot_conn[slot] = t;
    }
    int running = n->running;
    pthread_mutex_unlock(&n->lock);
    if (!same) {
        snprintf(err, errcap, "not paired");
        goto fail;
    }
    l = running ? ub_tls_read_line(t, line, UB_MAX_LINE) : -1;
    pthread_mutex_lock(&n->lock);
    ps->idle--;
    ps->slot_conn[slot] = NULL;
    running = n->running;
    same = ps->used && ps->gen == gen;
    pthread_mutex_unlock(&n->lock);
    if (!running) {
        snprintf(err, errcap, "stopped");
        goto fail;
    }
    if (!same) {
        snprintf(err, errcap, "not paired");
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
    if (start_thread_ex(serve_thread, a, 1) != 0) {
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
    int pi = a->pi, slot = a->slot;
    free(a);
    int fail = 0;
    unsigned last_gen = 0;
    for (;;) {
        pthread_mutex_lock(&n->lock);
        int running = n->running;
        ub_peer_slot_t *ps = &n->peers[pi];
        int have = ps->used && ps->p.reverse;
        unsigned gen = ps->gen;
        char host[128];
        snprintf(host, sizeof(host), "%s", ps->p.host);
        int port = ps->p.port;
        pthread_mutex_unlock(&n->lock);
        if (!running) {
            break;
        }
        if (!have) {
            sleep_interruptible(n, 1);
            continue;
        }
        if (gen != last_gen) {
            fail = 0; // a different peer here now: start fresh
            last_gen = gen;
        }
        char err[160];
        if (offer_once(n, pi, slot, gen, err, sizeof(err)) == 0) {
            fail = 0;
            continue;
        }
        pthread_mutex_lock(&n->lock);
        running = n->running;
        pthread_mutex_unlock(&n->lock);
        if (!running) {
            break;
        }
        set_err(n, pi, gen, err);
        if (fail < 3 || fail % 10 == 0) {
            UB_LOGW("reverse connect to %s:%d: %s", host, port, err);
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
    // A thread for every standby place of every possible peer; those of
    // free places just wait. Their stacks may live in PSRAM (they never
    // write flash).
    for (int pi = 0; pi < UB_MAX_PEERS; pi++) {
        for (int i = 0; i < UB_STANDBY_SLOTS; i++) {
            slot_arg_t *a = malloc(sizeof(*a));
            if (a == NULL) {
                return -1;
            }
            a->node = n;
            a->pi = pi;
            a->slot = i;
            if (start_thread_ex(slot_thread, a, 1) != 0) {
                free(a);
                return -1;
            }
        }
    }
    return 0;
}

void ub_node_stop(ub_node_t *n)
{
    pthread_mutex_lock(&n->lock);
    n->running = 0;
    for (int pi = 0; pi < UB_MAX_PEERS; pi++) {
        for (int i = 0; i < UB_STANDBY_SLOTS; i++) {
            if (n->peers[pi].slot_conn[i]) {
                ub_tls_shutdown(n->peers[pi].slot_conn[i]);
            }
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

const char *ub_node_in_use(const ub_node_status_t *st, const char *busid)
{
    for (int i = 0; i < st->session_active; i++) {
        if (strcmp(st->in_use[i], busid) == 0) {
            return st->in_use_by[i];
        }
    }
    return NULL;
}

const char *ub_node_in_use_how(const ub_node_status_t *st, const char *busid)
{
    for (int i = 0; i < st->session_active; i++) {
        if (strcmp(st->in_use[i], busid) == 0) {
            return st->in_use_how[i];
        }
    }
    return NULL;
}

void ub_node_status(ub_node_t *n, ub_node_status_t *st)
{
    pthread_mutex_lock(&n->lock);
    st->npeers = 0;
    st->idle = 0;
    for (int i = 0; i < UB_MAX_PEERS; i++) {
        ub_peer_slot_t *ps = &n->peers[i];
        if (!ps->used) {
            continue;
        }
        ub_peer_status_t *o = &st->peers[st->npeers++];
        o->p = ps->p;
        o->idle = ps->idle;
        snprintf(o->last_err, sizeof(o->last_err), "%s", ps->idle > 0 ? "" : ps->last_err);
        o->using = 0;
        for (ub_active_t *a = n->active; a; a = a->next) {
            o->using += strcmp(a->fp, ps->p.fp) == 0;
        }
        st->idle += ps->idle;
    }
    st->serving = n->serving;
    st->session_active = 0;
    for (ub_active_t *a = n->active; a && st->session_active < UB_BACKEND_MAX_DEVICES; a = a->next) {
        snprintf(st->in_use_by[st->session_active], sizeof(st->in_use_by[0]), "%s", a->name);
        snprintf(st->in_use_how[st->session_active], sizeof(st->in_use_how[0]), "%s", a->how);
        snprintf(st->in_use[st->session_active++], sizeof(st->in_use[0]), "%s", a->busid);
    }
    st->listen_port = n->listen_port;
    pthread_mutex_unlock(&n->lock);
    st->code_valid_s = 0;
    st->code[0] = 0;
    if (ub_codes_active(&n->codes, st->code, &st->code_valid_s) == 0) {
        st->code_valid_s = 0;
    }
}
