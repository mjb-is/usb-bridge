// The ESP's web page and its API, see ubweb.h.
#include "ubweb.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "ub_log.h"
#include "ub_pwhash.h"

extern const char page_html_start[] asm("_binary_page_html_start");

static ubweb_config_t cfg;

#define KEY_PW "web_pw"
// With no hash stored (new board, or after the 10 s BOOT hold) the page
// password is this default; the page asks for a change while it is in use.
#define DEFAULT_PASSWORD "admin"
#define MIN_PASSWORD 8
#define SESSIONS 4
#define SESSION_IDLE_S (24 * 3600)
#define MAX_BODY 12288 // SetWebCert carries a certificate chain and key

// ---- settings in NVS ----

static int cfg_get(const char *key, char *out, size_t cap)
{
    nvs_handle_t h;
    out[0] = 0;
    if (nvs_open(UBWEB_NVS, NVS_READONLY, &h) != ESP_OK) {
        return -1;
    }
    size_t n = cap;
    esp_err_t e = nvs_get_str(h, key, out, &n);
    nvs_close(h);
    if (e != ESP_OK) {
        out[0] = 0;
    }
    return e == ESP_OK ? 0 : -1;
}

static int cfg_set(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open(UBWEB_NVS, NVS_READWRITE, &h) != ESP_OK) {
        return -1;
    }
    esp_err_t e = nvs_set_str(h, key, val);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

// 1 when a password of the user's own is stored (else the default applies).
static int password_set(void)
{
    char h[UB_PWHASH_LEN];
    return cfg_get(KEY_PW, h, sizeof(h)) == 0 && h[0];
}

// Checks pw against the stored hash, or against the default when none is.
static int password_ok(const char *pw)
{
    char stored[UB_PWHASH_LEN];
    if (cfg_get(KEY_PW, stored, sizeof(stored)) == 0 && stored[0]) {
        return ub_pwhash_check(pw, stored);
    }
    const char *d = DEFAULT_PASSWORD;
    size_t n = strlen(d);
    if (strlen(pw) != n) {
        return 0;
    }
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(pw[i] ^ d[i]);
    }
    return diff == 0;
}

int ubweb_default_password(void) { return !password_set(); }

#define NEED_NEW_PASSWORD "change the page password from admin first (Settings): pairing is refused while the default is in use"
#define NEED_NAME "choose a name for this device first (Status): pairing is refused until then"

// A name was chosen: stored, or built in (CONFIG_UB_NODE_NAME), which shows
// as a name other than the default. (The buffer holds any valid name: a
// short one made nvs_get_str fail for names of 8 characters or more, so a
// board that kept "usb-bridge" never counted as named.)
static int name_chosen(void)
{
    char v[UB_NAME_MAX + 1];
    return (cfg_get("name", v, sizeof(v)) == 0 && v[0]) || strcmp(cfg.node->name, UBWEB_DEFAULT_NAME) != 0;
}

#define NAME_RULES                                                                                                    \
    "a name has letters, digits, '.', '_' and '-' (up to 63), starting and ending with a letter or digit"

// Checks a new name: valid (and ending in a letter or digit, so its host
// name is a valid DNS label), and not used by another device on the network.
// 0, or -1 with err set.
static int check_new_name(const char *name, char *err, size_t cap)
{
    size_t l = name ? strlen(name) : 0;
    char last = l ? name[l - 1] : 0;
    int ends_ok = (last >= 'a' && last <= 'z') || (last >= 'A' && last <= 'Z') || (last >= '0' && last <= '9');
    if (!ub_valid_name(name) || !ends_ok) {
        snprintf(err, cap, NAME_RULES);
        return -1;
    }
    char who[96], suggest[UB_NAME_MAX + 1] = "";
    if (cfg.name_taken && cfg.name_taken(name, who, sizeof(who), suggest, sizeof(suggest))) {
        snprintf(err, cap, "%s is already used by %s: choose another name%s%s%s", name, who,
                 suggest[0] ? " (" : "", suggest, suggest[0] ? " is free)" : "");
        return -1;
    }
    return 0;
}

// Stores a chosen name; the mDNS host name follows it from the next start
// (NVS "mdns" set to "=", main.c: an upgraded board without "mdns" keeps
// its old usb-bridge-xxxxxx host name until it is renamed).
static int store_name(const char *name)
{
    return cfg_set("name", name) == 0 && cfg_set("mdns", "=") == 0 ? 0 : -1;
}

// ---- restart ----

static void restart_cb(void *arg) { esp_restart(); }

void ubweb_restart_later(int delay_ms)
{
    static esp_timer_handle_t t;
    if (t == NULL) {
        esp_timer_create_args_t a = {.callback = restart_cb, .name = "ubrestart"};
        if (esp_timer_create(&a, &t) != ESP_OK) {
            esp_restart();
        }
    }
    esp_timer_stop(t);
    esp_timer_start_once(t, (uint64_t)delay_ms * 1000);
}

// ---- sessions (httpd runs handlers on one task; the lock is for safety) ----

// A session keeps only the SHA-256 of its token, in RAM and in NVS
// (KEY_SESSIONS), so a login lasts across a restart and what is stored
// cannot be used as a cookie. The idle clock starts again at each start;
// the cookie itself lasts at most 24 hours from the login.
typedef struct {
    uint8_t h[32];
    int used;
    int64_t last;
} session_t;
#define KEY_SESSIONS "web_sess"

static session_t sessions[SESSIONS];
static pthread_mutex_t sess_lock = PTHREAD_MUTEX_INITIALIZER;
static int login_failures;
static int64_t login_locked_until;
// One per server task (HTTPS, plain HTTP): the header must live until sent.
static char cookie_hdr[2][160];
static volatile int answered;
static int https_up;
static char cert_sha[65];
#define KEY_WEB_CERT "web_cert"
#define KEY_WEB_KEY "web_key"
#define MAX_CERT_PEM 8192
static int cert_own;                 // the user's own certificate is in use
static ub_cert_info_t cert_info;     // of the certificate in use
static char own_error[160];          // why a stored certificate was not used
static volatile int reload_wanted;   // ubweb_tick restarts HTTPS
static long long clock_now(void);

#define HTTPS_PORT 443

// 1 when the request came in over HTTPS (by the local port: error handlers
// have no per URI context).
static int is_tls(httpd_req_t *r)
{
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getsockname(httpd_req_to_sockfd(r), (struct sockaddr *)&ss, &sl) != 0) {
        return 0;
    }
    int port = ss.ss_family == AF_INET6 ? ntohs(((struct sockaddr_in6 *)&ss)->sin6_port)
                                        : ntohs(((struct sockaddr_in *)&ss)->sin_port);
    return port == HTTPS_PORT;
}

int ubweb_answered(void) { return answered; }

static int64_t now_s(void) { return esp_timer_get_time() / 1000000; }

static int cookie_token(httpd_req_t *r, char tok[33])
{
    char c[256];
    size_t l = httpd_req_get_hdr_value_len(r, "Cookie");
    if (l == 0 || l >= sizeof(c) || httpd_req_get_hdr_value_str(r, "Cookie", c, sizeof(c)) != ESP_OK) {
        return -1;
    }
    char *p = strstr(c, "ub_session=");
    if (p == NULL) {
        return -1;
    }
    p += strlen("ub_session=");
    size_t n = strcspn(p, "; ");
    if (n != 32) {
        return -1;
    }
    memcpy(tok, p, 32);
    tok[32] = 0;
    return 0;
}

static void tok_hash(const char tok[33], uint8_t h[32]) { mbedtls_sha256((const unsigned char *)tok, 32, h, 0); }

static int nvs_put_blob(const char *key, const void *v, size_t n);

// The session hashes to NVS (call with sess_lock held): on login, logout
// and when sessions end, never per request.
static void save_sessions(void)
{
    uint8_t b[SESSIONS][32];
    int any = 0;
    for (int i = 0; i < SESSIONS; i++) {
        memcpy(b[i], sessions[i].used ? sessions[i].h : (const uint8_t[32]){0}, 32);
        any |= sessions[i].used;
    }
    nvs_put_blob(KEY_SESSIONS, any ? b : NULL, sizeof(b));
}

static uint8_t *nvs_blob(const char *key, size_t *len);

static void load_sessions(void)
{
    size_t n = 0;
    uint8_t *b = nvs_blob(KEY_SESSIONS, &n);
    if (b && n == SESSIONS * 32) {
        static const uint8_t zero[32];
        pthread_mutex_lock(&sess_lock);
        for (int i = 0; i < SESSIONS; i++) {
            if (memcmp(b + 32 * i, zero, 32) != 0) {
                memcpy(sessions[i].h, b + 32 * i, 32);
                sessions[i].used = 1;
                sessions[i].last = now_s();
            }
        }
        pthread_mutex_unlock(&sess_lock);
    }
    free(b);
}

static int is_authed(httpd_req_t *r)
{
    char tok[33];
    if (cookie_token(r, tok) != 0) {
        return 0;
    }
    uint8_t h[32];
    tok_hash(tok, h);
    int ok = 0;
    pthread_mutex_lock(&sess_lock);
    for (int i = 0; i < SESSIONS; i++) {
        if (sessions[i].used && now_s() - sessions[i].last < SESSION_IDLE_S) {
            uint8_t d = 0;
            for (int j = 0; j < 32; j++) {
                d |= (uint8_t)(sessions[i].h[j] ^ h[j]);
            }
            if (d == 0) {
                sessions[i].last = now_s();
                ok = 1;
            }
        }
    }
    pthread_mutex_unlock(&sess_lock);
    return ok;
}

static void start_session(httpd_req_t *r)
{
    uint8_t b[16];
    ub_rng(NULL, b, sizeof(b));
    char tok[33];
    for (int i = 0; i < 16; i++) {
        snprintf(tok + 2 * i, 3, "%02x", b[i]);
    }
    pthread_mutex_lock(&sess_lock);
    int slot = 0;
    for (int i = 0; i < SESSIONS; i++) {
        if (!sessions[i].used) {
            slot = i;
            break;
        }
        if (sessions[i].last < sessions[slot].last) {
            slot = i;
        }
    }
    tok_hash(tok, sessions[slot].h);
    sessions[slot].used = 1;
    sessions[slot].last = now_s();
    save_sessions();
    pthread_mutex_unlock(&sess_lock);
    char *h = cookie_hdr[is_tls(r)];
    snprintf(h, sizeof(cookie_hdr[0]), "ub_session=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=86400%s", tok,
             is_tls(r) ? "; Secure" : "");
    httpd_resp_set_hdr(r, "Set-Cookie", h);
}

static void end_sessions(void)
{
    pthread_mutex_lock(&sess_lock);
    memset(sessions, 0, sizeof(sessions));
    save_sessions();
    pthread_mutex_unlock(&sess_lock);
}

void ubweb_end_sessions(void) { end_sessions(); }

// ---- where a request came from ----

static uint32_t netif_addr(const char *key)
{
    esp_netif_t *n = esp_netif_get_handle_from_ifkey(key);
    esp_netif_ip_info_t ip;
    if (n == NULL || esp_netif_get_ip_info(n, &ip) != ESP_OK) {
        return 0;
    }
    return ip.ip.addr;
}

// True when the request arrived on the setup access point.
static int via_ap(httpd_req_t *r)
{
    int fd = httpd_req_to_sockfd(r);
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) != 0) {
        return 0;
    }
    uint32_t local = 0;
    if (ss.ss_family == AF_INET) {
        local = ((struct sockaddr_in *)&ss)->sin_addr.s_addr;
    } else if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
        memcpy(&local, &s6->sin6_addr.s6_addr[12], 4); // v4 mapped
    }
    uint32_t ap = netif_addr("WIFI_AP_DEF");
    return ap != 0 && local == ap;
}

// ---- replies ----

static esp_err_t send_json(httpd_req_t *r, cJSON *obj)
{
    char *s = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(r, s ? s : "{\"error\":\"out of memory\"}");
    cJSON_free(s);
    return e;
}

static esp_err_t reply_result(httpd_req_t *r, cJSON *result)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "result", result ? result : cJSON_CreateNull());
    return send_json(r, o);
}

static esp_err_t reply_error(httpd_req_t *r, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg);
    return send_json(r, o);
}

// ---- status ----

static void describe(const ub_devinfo_t *d, char *out, size_t cap)
{
    if (d->manufacturer[0] && d->product[0]) {
        snprintf(out, cap, "%s %s", d->manufacturer, d->product);
    } else if (d->product[0]) {
        snprintf(out, cap, "%s", d->product);
    } else {
        ub_device_base_key(d, out, cap);
    }
}

static const char *speed_text(int s)
{
    switch (s) {
    case 1: return "1.5M";
    case 2: return "12M";
    case 3: return "480M";
    default: return "-";
    }
}

// "allowAll" and "allow" (names) of a device key.
static void add_allow(cJSON *o, const char *key)
{
    char names[UB_MAX_PEERS][UB_NAME_MAX + 1];
    int nn = 0;
    int all = ub_node_get_access(cfg.node, key, names, &nn);
    cJSON_AddBoolToObject(o, "allowAll", all);
    cJSON *a = cJSON_AddArrayToObject(o, "allow");
    for (int i = 0; i < nn; i++) {
        cJSON_AddItemToArray(a, cJSON_CreateString(names[i]));
    }
}

// "serialKind" (the adapter chip when the ESP can drive it as a serial
// port, else ""), "mode" ("usbip" or "serial") and "line" (the settings
// plain connections use) of a device key.
static void add_mode(cJSON *o, const char *key, int kind)
{
    ub_line_t l = UB_LINE_DEFAULT;
    int serial = ub_node_get_serial(cfg.node, key, &l);
    char lt[24];
    ub_line_text(&l, lt, sizeof(lt));
    cJSON_AddStringToObject(o, "serialKind", ub_serial_kind_name(kind));
    cJSON_AddStringToObject(o, "mode", serial ? "serial" : "usbip");
    cJSON_AddStringToObject(o, "line", lt);
}

// The names of devices seen since the start, so an unplugged one keeps its
// name on the page (RAM only; after a restart it shows by its key).
#define SEEN_N 16
static struct {
    char key[128];
    char desc[96];
} seen[SEEN_N];
static int seen_next;
static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;

// Devices with a stored share (the node's known list, kept in NVS) also keep
// their name in NVS ("dev_names": "key<TAB>name" lines), so it survives a
// restart. Written only when a name changes; names capped at 63 characters.
#define KEY_DEV_NAMES "dev_names"
#define PNAME_MAX 64
typedef struct {
    char key[128];
    char name[PNAME_MAX];
} pname_t;
static pname_t *pnames; // UB_MAX_KNOWN of them, in PSRAM when there is some
static int npnames, pnames_loaded;

static int is_known(const char *key)
{
    const ub_node_t *n = cfg.node;
    for (int i = 0; n && i < n->nknown; i++) {
        if (strcmp(n->known[i], key) == 0) {
            return 1;
        }
    }
    return 0;
}

static void pnames_load(void) // with seen_lock held
{
    if (pnames_loaded) {
        return;
    }
    pnames = ub_list_calloc(UB_MAX_KNOWN, sizeof(pname_t));
    if (pnames == NULL) {
        return; // tried again next time
    }
    pnames_loaded = 1;
    size_t len = 0;
    char *b = (char *)nvs_blob(KEY_DEV_NAMES, &len);
    if (b == NULL) {
        return;
    }
    char *save = NULL;
    for (char *line = strtok_r(b, "\n", &save); line && npnames < UB_MAX_KNOWN; line = strtok_r(NULL, "\n", &save)) {
        char *tab = strchr(line, '\t');
        if (tab) {
            *tab = 0;
            snprintf(pnames[npnames].key, sizeof(pnames[0].key), "%s", line);
            snprintf(pnames[npnames].name, sizeof(pnames[0].name), "%s", tab + 1);
            npnames++;
        }
    }
    free(b);
}

// A known device's name: kept, and written to NVS if it changed (seen_lock held).
static void pname_set(const char *key, const char *name)
{
    pnames_load();
    if (pnames == NULL) {
        return;
    }
    for (int i = 0; i < npnames; i++) {
        if (strcmp(pnames[i].key, key) == 0 && strncmp(pnames[i].name, name, PNAME_MAX - 1) == 0) {
            return; // unchanged: nothing to write
        }
    }
    // Keep only the names of devices still known, then this one.
    int k = 0;
    for (int i = 0; i < npnames; i++) {
        if (strcmp(pnames[i].key, key) != 0 && is_known(pnames[i].key)) {
            pnames[k++] = pnames[i];
        }
    }
    npnames = k;
    if (npnames == UB_MAX_KNOWN) {
        memmove(&pnames[0], &pnames[1], sizeof(pnames[0]) * (UB_MAX_KNOWN - 1));
        npnames--;
    }
    snprintf(pnames[npnames].key, sizeof(pnames[0].key), "%s", key);
    snprintf(pnames[npnames].name, sizeof(pnames[0].name), "%s", name);
    for (char *c = pnames[npnames].name; *c; c++) {
        if (*c == '\t' || *c == '\n') {
            *c = ' ';
        }
    }
    npnames++;
    const size_t cap = UB_MAX_KNOWN * (128 + PNAME_MAX + 2) + 1;
    char *buf = ub_list_calloc(1, cap);
    if (buf == NULL) {
        return;
    }
    size_t o = 0;
    for (int i = 0; i < npnames; i++) {
        o += (size_t)snprintf(buf + o, cap - o, "%s\t%s\n", pnames[i].key, pnames[i].name);
    }
    nvs_put_blob(KEY_DEV_NAMES, buf, o);
    free(buf);
}

static void seen_note(const char *key, const char *desc)
{
    pthread_mutex_lock(&seen_lock);
    if (is_known(key)) {
        pname_set(key, desc);
    }
    int slot = -1;
    for (int i = 0; i < SEEN_N && slot < 0; i++) {
        if (strcmp(seen[i].key, key) == 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        slot = seen_next;
        seen_next = (seen_next + 1) % SEEN_N;
    }
    snprintf(seen[slot].key, sizeof(seen[slot].key), "%s", key);
    snprintf(seen[slot].desc, sizeof(seen[slot].desc), "%s", desc);
    pthread_mutex_unlock(&seen_lock);
}

static void seen_name(const char *key, char *out, size_t cap)
{
    pthread_mutex_lock(&seen_lock);
    snprintf(out, cap, "unplugged");
    pnames_load();
    for (int i = 0; pnames != NULL && i < npnames; i++) {
        if (strcmp(pnames[i].key, key) == 0) {
            snprintf(out, cap, "%s", pnames[i].name);
        }
    }
    for (int i = 0; i < SEEN_N; i++) {
        if (seen[i].key[0] && strcmp(seen[i].key, key) == 0) {
            snprintf(out, cap, "%s", seen[i].desc);
        }
    }
    pthread_mutex_unlock(&seen_lock);
}

// The devices as Go DeviceRows: those plugged in (state "free", "in use by
// NAME" or "unavailable: REASON"), then those seen before but unplugged.
// With present_only, only the plugged in ones (GetLocal).
static cJSON *device_rows(const ub_node_status_t *st, int present_only)
{
    ub_node_t *n = cfg.node;
    cJSON *a = cJSON_CreateArray();
    ub_devinfo_t *devs = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_devinfo_t));
    char(*gone)[128] = ub_list_calloc(UB_MAX_KNOWN, sizeof(char[128]));
    if (devs == NULL || gone == NULL) {
        free(devs);
        free(gone);
        return a;
    }
    int c = ub_node_list(n, devs, UB_BACKEND_MAX_DEVICES);
    for (int i = 0; i < c; i++) {
        cJSON *o = cJSON_CreateObject();
        char key[128], base[128], desc[160], state[112];
        ub_device_key(&devs[i], key, sizeof(key));
        ub_device_base_key(&devs[i], base, sizeof(base));
        describe(&devs[i], desc, sizeof(desc));
        seen_note(base, desc);
        const char *cls = ub_class_text(&devs[i].dev);
        const char *by = ub_node_in_use(st, devs[i].dev.busid);
        if (by) {
            snprintf(state, sizeof(state), "in use by %s", by);
        } else if (devs[i].unavailable[0]) {
            snprintf(state, sizeof(state), "unavailable: %s", devs[i].unavailable);
        } else {
            snprintf(state, sizeof(state), "free");
        }
        cJSON_AddStringToObject(o, "busid", devs[i].dev.busid);
        cJSON_AddStringToObject(o, "key", key);
        if (devs[i].twin) {
            char sk[128];
            ub_node_settings_key(n, key, sk, sizeof(sk));
            cJSON_AddBoolToObject(o, "twinFirst", strcmp(sk, key) != 0);
        }
        cJSON_AddStringToObject(o, "description", desc);
        cJSON_AddStringToObject(o, "class", cls && cls[0] ? cls : "-");
        cJSON_AddStringToObject(o, "speed", speed_text((int)devs[i].dev.speed));
        cJSON_AddBoolToObject(o, "shared", 1);
        cJSON_AddStringToObject(o, "state", state);
        cJSON_AddBoolToObject(o, "present", 1);
        cJSON_AddBoolToObject(o, "inUse", by != NULL);
        cJSON_AddStringToObject(o, "inUseBy", by ? by : "");
        cJSON_AddStringToObject(o, "unavailable", devs[i].unavailable);
        add_allow(o, key);
        add_mode(o, key, ub_serial_kind(&devs[i]));
        const char *how = ub_node_in_use_how(st, devs[i].dev.busid);
        cJSON_AddStringToObject(o, "how", how ? how : "");
        cJSON_AddItemToArray(a, o);
    }
    int ng = present_only ? 0 : ub_node_unplugged(n, devs, c, gone, UB_MAX_KNOWN);
    for (int i = 0; i < ng; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "busid", "");
        cJSON_AddStringToObject(o, "key", gone[i]);
        char gname[96];
        seen_name(gone[i], gname, sizeof(gname));
        cJSON_AddStringToObject(o, "description", gname);
        cJSON_AddStringToObject(o, "class", "-");
        cJSON_AddStringToObject(o, "speed", "-");
        cJSON_AddBoolToObject(o, "shared", 1);
        cJSON_AddStringToObject(o, "state", "unplugged");
        cJSON_AddBoolToObject(o, "present", 0);
        cJSON_AddBoolToObject(o, "inUse", 0);
        cJSON_AddStringToObject(o, "inUseBy", "");
        cJSON_AddStringToObject(o, "unavailable", "");
        add_allow(o, gone[i]);
        add_mode(o, gone[i], UB_SER_NONE);
        cJSON_AddStringToObject(o, "how", "");
        cJSON_AddItemToArray(a, o);
    }
    free(devs);
    free(gone);
    return a;
}

static cJSON *overview_st(httpd_req_t *r, ub_node_status_t *stp);

static cJSON *overview(httpd_req_t *r)
{
    // The status is a few KB: on the heap, not the server task's stack.
    ub_node_status_t *st = malloc(sizeof(*st));
    if (st == NULL) {
        return NULL;
    }
    cJSON *o = overview_st(r, st);
    free(st);
    return o;
}

static cJSON *overview_st(httpd_req_t *r, ub_node_status_t *stp)
{
    ub_node_t *n = cfg.node;
#define st (*stp)
    ub_node_status(n, &st);
    ubweb_wifi_t w = {0};
    if (cfg.wifi_status) {
        cfg.wifi_status(&w);
    }
    int authed = is_authed(r);
    const esp_app_desc_t *app = esp_app_get_description();
    char sfp[20], listen[16];
    ub_short_fp(n->id.fp, sfp);
    snprintf(listen, sizeof(listen), st.listen_port ? ":%d" : "", st.listen_port);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "reachable", 1);
    cJSON_AddStringToObject(o, "name", n->name);
    cJSON_AddStringToObject(o, "key", sfp);
    cJSON_AddStringToObject(o, "version", app->version);
    cJSON_AddStringToObject(o, "listen", listen);
    cJSON_AddBoolToObject(o, "canShare", n->backend != NULL);
    cJSON_AddBoolToObject(o, "canAttach", 0);

    cJSON *peers = cJSON_AddArrayToObject(o, "peers");
    for (int i = 0; i < st.npeers; i++) {
        const ub_peer_status_t *ps = &st.peers[i];
        cJSON *p = cJSON_CreateObject();
        char pfp[20], addr[160], link[200];
        ub_short_fp(ps->p.fp, pfp);
        addr[0] = 0;
        if (ps->p.host[0]) {
            snprintf(addr, sizeof(addr), strchr(ps->p.host, ':') ? "[%s]:%d" : "%s:%d", ps->p.host, ps->p.port);
        }
        if (!ps->p.reverse) {
            snprintf(link, sizeof(link), "it connects here");
        } else if (ps->idle > 0) {
            snprintf(link, sizeof(link), "connected (%d waiting connection%s)", ps->idle, ps->idle == 1 ? "" : "s");
        } else if (ps->last_err[0]) {
            snprintf(link, sizeof(link), "not connected: %s", ps->last_err);
        } else {
            snprintf(link, sizeof(link), "connecting");
        }
        cJSON_AddStringToObject(p, "name", ps->p.name);
        cJSON_AddStringToObject(p, "addr", addr);
        cJSON_AddStringToObject(p, "key", pfp);
        cJSON_AddStringToObject(p, "relation", ps->p.reverse ? "Uses this node's devices (this node connects to it)"
                                                             : "Uses this node's devices (it connects here)");
        cJSON_AddBoolToObject(p, "reverse", ps->p.reverse);
        cJSON_AddBoolToObject(p, "canReverse", ps->p.host[0] != 0);
        cJSON_AddStringToObject(p, "link", link);
        cJSON_AddBoolToObject(p, "connected", !ps->p.reverse || ps->idle > 0);
        cJSON_AddBoolToObject(p, "failing", ps->p.reverse && ps->idle == 0 && ps->last_err[0]);
        cJSON_AddNumberToObject(p, "using", ps->using);
        cJSON_AddStringToObject(p, "fingerprint", ps->p.fp);
        cJSON_AddItemToArray(peers, p);
    }
    cJSON *devs = device_rows(&st, 0);
    cJSON *shares = cJSON_AddArrayToObject(o, "shares");
    cJSON *it;
    cJSON_ArrayForEach(it, devs)
    {
        cJSON *sh = cJSON_CreateObject();
        char allow[UB_MAX_PEERS * (UB_NAME_MAX + 2) + 24] = "";
        if (cJSON_IsTrue(cJSON_GetObjectItem(it, "allowAll"))) {
            snprintf(allow, sizeof(allow), "every paired node");
        } else {
            cJSON *nm;
            cJSON_ArrayForEach(nm, cJSON_GetObjectItem(it, "allow"))
            {
                size_t l = strlen(allow);
                snprintf(allow + l, sizeof(allow) - l, "%s%s", l ? ", " : "", nm->valuestring);
            }
            if (!allow[0]) {
                snprintf(allow, sizeof(allow), "nobody");
            }
        }
        cJSON_AddStringToObject(sh, "device", cJSON_GetObjectItem(it, "key")->valuestring);
        cJSON_AddStringToObject(sh, "allow", allow);
        cJSON_AddItemToArray(shares, sh);
    }
    cJSON_AddArrayToObject(o, "sessions");
    cJSON_AddArrayToObject(o, "attachments");

    cJSON *e = cJSON_AddObjectToObject(o, "esp");
    cJSON_AddStringToObject(e, "fingerprint", n->id.fp);
    cJSON_AddBoolToObject(e, "authed", authed);
    cJSON_AddBoolToObject(e, "https", is_tls(r));
    cJSON_AddBoolToObject(e, "httpsUp", https_up);
    cJSON_AddStringToObject(e, "certSHA256", cert_sha);
    cJSON *ce = cJSON_AddObjectToObject(e, "cert");
    cJSON_AddBoolToObject(ce, "own", cert_own);
    cJSON_AddStringToObject(ce, "subject", cert_info.subject);
    cJSON_AddStringToObject(ce, "issuer", cert_info.issuer);
    cJSON_AddStringToObject(ce, "expires", cert_info.expires);
    cJSON_AddStringToObject(ce, "problem", own_error);
    cJSON_AddBoolToObject(ce, "clockSet", clock_now() != 0);
    if (cfg.mdns_name) {
        cJSON_AddStringToObject(e, "mdnsName", cfg.mdns_name);
    }
    if (cfg.mdns_host_now) {
        // What mDNS answers as now ("-2" added when another device had it).
        char h[80];
        const char *now = cfg.mdns_host_now();
        snprintf(h, sizeof(h), "%s%s", now, now[0] ? ".local" : "");
        cJSON_AddStringToObject(e, "mdnsNow", h);
    }
    if (authed) {
        // Only to a logged in user: whether the default password is in use,
        // whether a name was chosen, and the setup network's password.
        cJSON_AddBoolToObject(e, "defaultPassword", !password_set());
        cJSON_AddBoolToObject(e, "nameChosen", name_chosen());
        if (cfg.setup_password) {
            cJSON_AddStringToObject(e, "setupPassword", cfg.setup_password());
        }
    }
    cJSON_AddBoolToObject(e, "viaSetupAP", via_ap(r));
    cJSON_AddItemToObject(e, "devices", devs);
    if (cfg.device_note) {
        cJSON_AddStringToObject(e, "deviceNote", cfg.device_note);
    }
    cJSON_AddNumberToObject(e, "testDevices", cfg.test_device_on ? cfg.test_device_on() : 0);
    cJSON_AddNumberToObject(e, "testUnplugged", cfg.test_unplugged ? cfg.test_unplugged() : 0);
    cJSON_AddNumberToObject(e, "inUse", st.session_active);
    cJSON_AddNumberToObject(e, "lostDevices", cfg.lost_devices ? cfg.lost_devices() : 0);
    cJSON *wi = cJSON_AddObjectToObject(e, "wifi");
    cJSON_AddBoolToObject(wi, "configured", w.sta_configured);
    cJSON_AddBoolToObject(wi, "connected", w.sta_connected);
    cJSON_AddBoolToObject(wi, "standby", w.sta_standby);
    cJSON_AddNumberToObject(wi, "failedJoins", w.sta_fails);
    cJSON_AddBoolToObject(wi, "noAddress", w.sta_no_address);
    cJSON_AddNumberToObject(wi, "noAddressCount", w.sta_no_address_count);
    cJSON_AddStringToObject(wi, "bssid", w.sta_bssid);
    cJSON_AddNumberToObject(wi, "lastChannel", w.sta_last_channel);
    cJSON_AddStringToObject(wi, "ssid", w.sta_ssid);
    cJSON_AddNumberToObject(wi, "rssi", w.rssi);
    cJSON_AddNumberToObject(wi, "channel", w.channel);
    cJSON_AddBoolToObject(wi, "powerSave", w.power_save);
    cJSON_AddStringToObject(wi, "ip", w.ip);
    cJSON_AddBoolToObject(wi, "apActive", w.ap_active);
    cJSON_AddBoolToObject(wi, "apOpen", w.ap_open);
    cJSON_AddStringToObject(wi, "apSSID", w.ap_ssid);
    cJSON_AddNumberToObject(wi, "apClients", w.ap_clients);
    cJSON_AddNumberToObject(e, "setupWindow", w.setup_window_s);
    cJSON *ne = cJSON_AddObjectToObject(e, "net");
    char board[24], pins[48];
    cfg_get("eth_board", board, sizeof(board));
    cfg_get("eth_pins", pins, sizeof(pins));
    cJSON_AddStringToObject(ne, "mode", w.net_mode[0] ? w.net_mode : "auto");
    cJSON_AddStringToObject(ne, "board", board[0] ? board : cfg.eth_default_board ? cfg.eth_default_board : "none");
    cJSON_AddStringToObject(ne, "pins", pins);
    cJSON_AddBoolToObject(ne, "supported", cfg.eth_board_label != NULL);
    if (cfg.eth_board_id && cfg.eth_board_label) {
        // The profiles this chip offers, for the page's list.
        cJSON *bl = cJSON_AddArrayToObject(ne, "boards");
        for (int i = 0; cfg.eth_board_id(i) != NULL; i++) {
            cJSON *b = cJSON_CreateObject();
            cJSON_AddStringToObject(b, "id", cfg.eth_board_id(i));
            cJSON_AddStringToObject(b, "label", cfg.eth_board_label(cfg.eth_board_id(i)));
            cJSON_AddItemToArray(bl, b);
        }
        cJSON_AddBoolToObject(ne, "custom", cfg.eth_custom_supported ? cfg.eth_custom_supported() : 1);
    }
    cJSON_AddStringToObject(ne, "ethBoard", w.eth_board);
    cJSON_AddStringToObject(ne, "ethState", w.eth_state[0] ? w.eth_state : "off");
    cJSON_AddBoolToObject(ne, "ethPresent", w.eth_present);
    cJSON_AddBoolToObject(ne, "ethLink", w.eth_link);
    cJSON_AddBoolToObject(ne, "ethUp", w.eth_up);
    cJSON_AddStringToObject(ne, "ethIp", w.eth_ip);
    // What carries traffic now: the cable wins while it has an address.
    cJSON_AddStringToObject(ne, "active", w.eth_up ? "wired" : w.sta_connected ? "wifi" : "");
    if (cfg.mqtt_status) {
        // Home Assistant over MQTT; the password itself never leaves the device.
        cJSON *mq = cJSON_AddObjectToObject(e, "mqtt");
        char v[256];
        cfg_get("mqtt_on", v, sizeof(v));
        cJSON_AddBoolToObject(mq, "on", strcmp(v, "1") == 0);
        if (authed) {
            cfg_get("mqtt_uri", v, sizeof(v));
            cJSON_AddStringToObject(mq, "uri", v);
            cfg_get("mqtt_user", v, sizeof(v));
            cJSON_AddStringToObject(mq, "user", v);
            cfg_get("mqtt_pass", v, sizeof(v));
            cJSON_AddBoolToObject(mq, "passwordSet", v[0] != 0);
            // Whom an mqtts:// broker must be trusted through; the pasted CA shows as subject and expiry only.
            cfg_get("mqtt_trust", v, sizeof(v));
            cJSON_AddStringToObject(mq, "trust", strcmp(v, "ca") == 0 ? "ca" : "bundle");
            cfg_get("mqtt_ca_cn", v, sizeof(v));
            cJSON_AddStringToObject(mq, "caSubject", v);
            cfg_get("mqtt_ca_exp", v, sizeof(v));
            cJSON_AddStringToObject(mq, "caExpires", v);
            memset(v, 0, sizeof(v));
            cfg.mqtt_status(v, sizeof(v)); // names the broker: logged in only
            cJSON_AddStringToObject(mq, "status", v);
        }
    }
    cJSON *rv = cJSON_AddObjectToObject(e, "reverse");
    cJSON_AddNumberToObject(rv, "idle", st.idle);
    cJSON_AddNumberToObject(rv, "serving", st.serving);
    const char *lerr = "";
    for (int i = 0; i < st.npeers; i++) {
        if (st.peers[i].p.reverse && st.peers[i].idle == 0 && st.peers[i].last_err[0]) {
            lerr = st.peers[i].last_err; // the first peer that cannot be reached
            break;
        }
    }
    cJSON_AddStringToObject(rv, "lastError", lerr);
    // The active pairing code: only ever for a logged in user, on any
    // network and in any mode, button setup mode included.
    if (st.code_valid_s > 0 && authed) {
        cJSON *pc = cJSON_AddObjectToObject(e, "pairCode");
        cJSON_AddStringToObject(pc, "code", st.code);
        cJSON_AddNumberToObject(pc, "validSeconds", st.code_valid_s);
    }
    cJSON_AddNumberToObject(e, "uptime", (double)now_s());
    cJSON_AddNumberToObject(e, "heapFree", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(e, "heapInternal", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(e, "heapInternalMin", (double)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(e, "heapInternalLargest", (double)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    static const char *const reasons[] = {"unknown", "power on", "external", "restart", "crash", "interrupt watchdog",
                                          "task watchdog", "watchdog", "deep sleep", "brownout", "SDIO", "USB",
                                          "JTAG", "eFuse", "power glitch", "CPU lockup"};
    int rr = (int)esp_reset_reason();
    cJSON_AddStringToObject(e, "resetReason", rr >= 0 && rr < (int)(sizeof(reasons) / sizeof(reasons[0])) ? reasons[rr] : "other");
    const esp_partition_t *run = esp_ota_get_running_partition();
    cJSON_AddStringToObject(e, "partition", run ? run->label : "");
    // Which firmware build serves this: the page reloads itself when it
    // changes (an open tab after an update would show the old page).
    {
        const esp_app_desc_t *ad = esp_app_get_description();
        char b[17];
        for (int i = 0; i < 8; i++) {
            snprintf(b + 2 * i, 3, "%02x", ad->app_elf_sha256[i]);
        }
        cJSON_AddStringToObject(e, "build", b);
    }
    esp_ota_img_states_t os;
    const char *state = "";
    if (run && esp_ota_get_state_partition(run, &os) == ESP_OK) {
        state = os == ESP_OTA_IMG_PENDING_VERIFY ? "checking" : os == ESP_OTA_IMG_VALID ? "confirmed" : "other";
    }
    cJSON_AddStringToObject(e, "firmwareState", state);
    cJSON_AddStringToObject(e, "target", cfg.target ? cfg.target : "esp32s3");
    if (cfg.coproc_version) {
        cJSON *cp = cJSON_AddObjectToObject(e, "coproc");
        cJSON_AddStringToObject(cp, "version", cfg.coproc_version[0] ? cfg.coproc_version : "unknown");
        cJSON_AddBoolToObject(cp, "update", cfg.coproc_ota_begin != NULL);
    }
    cJSON *ub = cJSON_AddObjectToObject(e, "usb");
    cJSON_AddNumberToObject(ub, "channels", cfg.usb_channels > 0 ? cfg.usb_channels : 8);
    if (cfg.usb_speed) {
        cJSON_AddStringToObject(ub, "speed", cfg.usb_speed);
        cJSON_AddBoolToObject(ub, "mixed", cfg.usb_mixed);
        cJSON_AddNumberToObject(ub, "ttRefused", cfg.usb_tt_refused ? cfg.usb_tt_refused() : 0);
    }
    if (cfg.usb_pools) {
        // How full the USB host's pools are: {"name": {"used": n, "max": m}}.
        const char *nm[8];
        int used[8], mx[8];
        int np = cfg.usb_pools(nm, used, mx, 8);
        cJSON *po = cJSON_AddObjectToObject(ub, "pools");
        for (int i = 0; i < np; i++) {
            cJSON *x = cJSON_AddObjectToObject(po, nm[i]);
            cJSON_AddNumberToObject(x, "used", used[i]);
            cJSON_AddNumberToObject(x, "max", mx[i]);
        }
    }
    ubweb_hub_t *hubs = cfg.usb_hubs ? ub_list_calloc(UBWEB_MAX_HUBS, sizeof(ubweb_hub_t)) : NULL;
    if (hubs) {
        // The hubs, for the tree on Status: each port that is not fine says why.
        int nh = cfg.usb_hubs(hubs, UBWEB_MAX_HUBS);
        cJSON *ha = cJSON_AddArrayToObject(ub, "hubs");
        for (int i = 0; i < nh; i++) {
            cJSON *h = cJSON_CreateObject();
            char id[10];
            snprintf(id, sizeof(id), "%04x:%04x", hubs[i].vid, hubs[i].pid);
            cJSON_AddStringToObject(h, "busid", hubs[i].busid);
            cJSON_AddStringToObject(h, "id", id);
            cJSON_AddNumberToObject(h, "ports", hubs[i].ports);
            cJSON_AddStringToObject(h, "speed", speed_text(hubs[i].speed));
            cJSON_AddStringToObject(h, "power", hubs[i].power ? hubs[i].power : "");
            // Each port's status word: bit 0 connected, 1 enabled, 3 over-current, 8 powered.
            cJSON *ps = cJSON_AddArrayToObject(h, "portStatus");
            for (int p = 1; p <= UBWEB_HUB_PORTS && p <= hubs[i].ports; p++) {
                cJSON_AddItemToArray(ps, cJSON_CreateNumber(hubs[i].status[p]));
            }
            cJSON *pr = cJSON_AddArrayToObject(h, "problems");
            for (int p = 1; p <= UBWEB_HUB_PORTS && p <= hubs[i].ports; p++) {
                if (hubs[i].problem[p] && hubs[i].problem[p][0]) {
                    cJSON *x = cJSON_CreateObject();
                    cJSON_AddNumberToObject(x, "port", p);
                    cJSON_AddStringToObject(x, "what", hubs[i].problem[p]);
                    cJSON_AddItemToArray(pr, x);
                }
            }
            cJSON_AddItemToArray(ha, h);
        }
        free(hubs);
    }
    return o;
#undef st
}

// ---- API methods ----

enum { OPEN, AUTH };

static const char *arg_str(cJSON *args, int i)
{
    cJSON *a = cJSON_GetArrayItem(args, i);
    return a && cJSON_IsString(a) ? a->valuestring : NULL;
}

static esp_err_t m_overview(httpd_req_t *r, cJSON *args) { return reply_result(r, overview(r)); }

static esp_err_t m_local(httpd_req_t *r, cJSON *args)
{
    ub_node_status_t *st = malloc(sizeof(*st));
    if (st == NULL) {
        return reply_error(r, "out of memory");
    }
    ub_node_status(cfg.node, st);
    cJSON *rows = device_rows(st, 1);
    free(st);
    return reply_result(r, rows);
}

static esp_err_t m_login(httpd_req_t *r, cJSON *args)
{
    const char *pw = arg_str(args, 0);
    if (pw == NULL) {
        return reply_error(r, "Login takes 1 argument");
    }
    if (now_s() < login_locked_until) {
        return reply_error(r, "too many wrong passwords: wait a minute");
    }
    if (!password_ok(pw)) {
        if (++login_failures >= 5) {
            login_failures = 0;
            login_locked_until = now_s() + 60;
        }
        UB_LOGW("web: wrong password");
        return reply_error(r, "wrong password");
    }
    login_failures = 0;
    start_session(r);
    return reply_result(r, cJSON_CreateTrue());
}

static esp_err_t m_logout(httpd_req_t *r, cJSON *args)
{
    char tok[33];
    if (cookie_token(r, tok) == 0) {
        uint8_t h[32];
        tok_hash(tok, h);
        pthread_mutex_lock(&sess_lock);
        for (int i = 0; i < SESSIONS; i++) {
            if (sessions[i].used && memcmp(sessions[i].h, h, 32) == 0) {
                memset(&sessions[i], 0, sizeof(sessions[i]));
            }
        }
        save_sessions();
        pthread_mutex_unlock(&sess_lock);
    }
    httpd_resp_set_hdr(r, "Set-Cookie", is_tls(r) ? "ub_session=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0; Secure"
                                                  : "ub_session=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
    return reply_result(r, NULL);
}

static int store_password(const char *pw, char *err, size_t cap)
{
    if (strcmp(pw, DEFAULT_PASSWORD) == 0) {
        // Back to the default: no hash stored.
        nvs_handle_t h;
        esp_err_t e = nvs_open(UBWEB_NVS, NVS_READWRITE, &h);
        if (e == ESP_OK) {
            e = nvs_erase_key(h, KEY_PW);
            if (e == ESP_OK || e == ESP_ERR_NVS_NOT_FOUND) {
                e = nvs_commit(h);
            }
            nvs_close(h);
        }
        if (e != ESP_OK) {
            snprintf(err, cap, "storing the password failed");
            return -1;
        }
        return 0;
    }
    if (strlen(pw) < MIN_PASSWORD) {
        snprintf(err, cap, "the page password needs at least %d characters", MIN_PASSWORD);
        return -1;
    }
    char h[UB_PWHASH_LEN];
    if (ub_pwhash_make(pw, h) != 0 || cfg_set(KEY_PW, h) != 0) {
        snprintf(err, cap, "storing the password failed");
        return -1;
    }
    return 0;
}

static int valid_ssid(const char *s) { return s && strlen(s) >= 1 && strlen(s) <= 32; }
static int valid_wifi_pass(const char *s) { return s && (strlen(s) == 0 || (strlen(s) >= 8 && strlen(s) <= 63)); }

// Setup [ssid, wifiPassword, pagePassword, name]: several settings at once
// (first setup on the setup network). Empty values keep what is stored.
static esp_err_t m_setup(httpd_req_t *r, cJSON *args)
{
    const char *ssid = arg_str(args, 0), *wpass = arg_str(args, 1), *ppass = arg_str(args, 2),
               *name = arg_str(args, 3);
    if (!ssid || !wpass || !ppass || !name) {
        return reply_error(r, "Setup takes 4 text arguments");
    }
    if (ssid[0] && (!valid_ssid(ssid) || !valid_wifi_pass(wpass))) {
        return reply_error(r, "the Wi-Fi network name must have 1 to 32 characters and its password 8 to 63 (or none)");
    }
    // The form comes filled in with the current name: only a change is
    // checked (two new boards both called usb-bridge can still save their
    // Wi-Fi, and an old name the rules now refuse does not lock Setup).
    char nerr[200];
    if (name[0] && strcmp(name, cfg.node->name) != 0 && check_new_name(name, nerr, sizeof(nerr)) != 0) {
        return reply_error(r, nerr);
    }
    char err[96];
    if (ppass[0] && store_password(ppass, err, sizeof(err)) != 0) {
        return reply_error(r, err);
    }
    if (ppass[0]) {
        end_sessions(); // a new password logs everyone else out
    }
    int restart = 0;
    if (ssid[0]) {
        if (cfg_set("wifi_ssid", ssid) != 0 || cfg_set("wifi_pass", wpass) != 0) {
            return reply_error(r, "storing the Wi-Fi settings failed");
        }
        restart = 1;
    }
    if (name[0] && strcmp(name, cfg.node->name) != 0) {
        if (store_name(name) != 0) {
            return reply_error(r, "storing the name failed");
        }
        restart = 1;
    }
    start_session(r);
    UB_LOGI("web: setup saved%s", restart ? ", restarting" : "");
    if (restart) {
        ubweb_restart_later(1500);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "restart", restart);
    return reply_result(r, o);
}

static esp_err_t m_set_password(httpd_req_t *r, cJSON *args)
{
    const char *old = arg_str(args, 0), *pw = arg_str(args, 1);
    char err[96];
    if (!old || !pw) {
        return reply_error(r, "SetPassword takes 2 arguments");
    }
    if (!password_ok(old)) {
        return reply_error(r, "the current password is wrong");
    }
    if (store_password(pw, err, sizeof(err)) != 0) {
        return reply_error(r, err);
    }
    end_sessions();
    start_session(r);
    return reply_result(r, NULL);
}

// Someone at the device: on the setup network during button setup mode.
// It only lets a logged in user make a code while the page password is
// still the default; it never stands in for the login.
static int at_device(httpd_req_t *r)
{
    ubweb_wifi_t w = {0};
    if (cfg.wifi_status) {
        cfg.wifi_status(&w);
    }
    return w.setup_window_s > 0 && via_ap(r);
}

static esp_err_t m_pair_code(httpd_req_t *r, cJSON *args)
{
    char code[UB_CODE_DISPLAY];
    int valid;
    if (!password_set() && !at_device(r)) {
        return reply_error(r, NEED_NEW_PASSWORD);
    }
    if (!name_chosen() && !at_device(r)) {
        return reply_error(r, NEED_NAME);
    }
    if (ub_node_pair_code(cfg.node, code, &valid) != 0) {
        return reply_error(r, "could not make a code");
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "expires", "");
    cJSON_AddNumberToObject(o, "validSeconds", valid);
    return reply_result(r, o);
}

static esp_err_t m_pair(httpd_req_t *r, cJSON *args)
{
    const char *addr = arg_str(args, 0), *code = arg_str(args, 1);
    if (!addr || !code) {
        return reply_error(r, "Pair takes 3 arguments");
    }
    if (!password_set()) {
        return reply_error(r, NEED_NEW_PASSWORD);
    }
    if (!name_chosen()) {
        return reply_error(r, NEED_NAME);
    }
    char a[160], c[40], err[200];
    // Trim spaces like the Go page does.
    while (*addr == ' ') {
        addr++;
    }
    snprintf(a, sizeof(a), "%s", addr);
    for (int i = (int)strlen(a) - 1; i >= 0 && a[i] == ' '; i--) {
        a[i] = 0;
    }
    snprintf(c, sizeof(c), "%s", code);
    if (!a[0]) {
        return reply_error(r, "enter the address of the other node");
    }
    // Always reverse: this node connects out and offers its devices.
    char pname[UB_NAME_MAX + 1] = "";
    int rc = ub_node_pair(cfg.node, a, c, 1, err, sizeof(err), pname);
    memset(c, 0, sizeof(c));
    if (rc != 0) {
        return reply_error(r, err);
    }
    return reply_result(r, cJSON_CreateString(pname));
}

static esp_err_t m_unpair(httpd_req_t *r, cJSON *args)
{
    const char *name = arg_str(args, 0);
    if (!name || ub_node_unpair(cfg.node, name) != 0) {
        char e[120];
        snprintf(e, sizeof(e), "no paired node \"%.60s\"", name ? name : "");
        return reply_error(r, e);
    }
    return reply_result(r, NULL);
}

// SetAccess [deviceKey, all, [names]]: which paired nodes may use a device.
static esp_err_t m_set_access(httpd_req_t *r, cJSON *args)
{
    const char *key = arg_str(args, 0);
    cJSON *all = cJSON_GetArrayItem(args, 1), *names = cJSON_GetArrayItem(args, 2);
    if (!key || !cJSON_IsBool(all) || !cJSON_IsArray(names)) {
        return reply_error(r, "SetAccess takes a device key, true or false, and a list of node names");
    }
    if (!password_set()) {
        return reply_error(r, "change the page password from admin first (Settings): sharing settings are refused "
                              "while the default is in use");
    }
    const char *list[UB_MAX_PEERS];
    int nl = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, names)
    {
        if (!cJSON_IsString(it) || nl >= UB_MAX_PEERS) {
            return reply_error(r, "bad list of node names");
        }
        list[nl++] = it->valuestring;
    }
    char err[120];
    if (ub_node_set_access(cfg.node, key, cJSON_IsTrue(all), list, nl, err, sizeof(err)) != 0) {
        return reply_error(r, err);
    }
    return reply_result(r, NULL);
}

// SetSerial [deviceKey, on, "115200 8N1"]: serial bridge mode (on) or
// USB/IP (off) for a device; the line settings are what plain connections
// use (RFC 2217 clients set their own).
static esp_err_t m_set_serial(httpd_req_t *r, cJSON *args)
{
    const char *key = arg_str(args, 0), *line = arg_str(args, 2);
    cJSON *on = cJSON_GetArrayItem(args, 1);
    if (!key || !cJSON_IsBool(on) || !line) {
        return reply_error(r, "SetSerial takes a device key, true or false, and line settings like \"115200 8N1\"");
    }
    if (!password_set()) {
        return reply_error(r, "change the page password from admin first (Settings): sharing settings are refused "
                              "while the default is in use");
    }
    ub_line_t l = UB_LINE_DEFAULT;
    if (line[0] && ub_line_parse(line, &l) != 0) {
        return reply_error(r, "line settings look like \"115200 8N1\": baud rate, data bits 5 to 8, parity N, O, E, M "
                              "or S, stop bits 1, 1.5 or 2");
    }
    char err[120];
    if (ub_node_set_serial(cfg.node, key, cJSON_IsTrue(on), &l, err, sizeof(err)) != 0) {
        return reply_error(r, err);
    }
    return reply_result(r, NULL);
}

// After devices are forgotten: drop the names of devices no longer known,
// from NVS and from the names kept since the start.
static void names_forget(void)
{
    pthread_mutex_lock(&seen_lock);
    pnames_load();
    int k = 0;
    for (int i = 0; pnames != NULL && i < npnames; i++) {
        if (is_known(pnames[i].key)) {
            pnames[k++] = pnames[i];
        }
    }
    if (pnames != NULL && k != npnames) {
        npnames = k;
        const size_t cap = UB_MAX_KNOWN * (128 + PNAME_MAX + 2) + 1;
        char *buf = ub_list_calloc(1, cap);
        if (buf != NULL) {
            size_t o = 0;
            for (int i = 0; i < npnames; i++) {
                o += (size_t)snprintf(buf + o, cap - o, "%s\t%s\n", pnames[i].key, pnames[i].name);
            }
            nvs_put_blob(KEY_DEV_NAMES, buf, o);
            free(buf);
        }
    }
    for (int i = 0; i < SEEN_N; i++) {
        if (seen[i].key[0] && !is_known(seen[i].key)) {
            seen[i].key[0] = 0;
        }
    }
    pthread_mutex_unlock(&seen_lock);
}

// Result {"forgot": n, "skipped": n}: skipped are keys plugged in now.
static esp_err_t forget(httpd_req_t *r, const char *const *keys, int nkeys)
{
    ub_devinfo_t *devs = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_devinfo_t));
    if (devs == NULL) {
        return reply_error(r, "out of memory");
    }
    int c = ub_node_list(cfg.node, devs, UB_BACKEND_MAX_DEVICES);
    char err[120];
    int skipped = 0;
    int n = ub_node_forget(cfg.node, keys, nkeys, devs, c, &skipped, err, sizeof(err));
    free(devs);
    if (n < 0) {
        return reply_error(r, err);
    }
    if (n > 0) {
        names_forget();
        UB_LOGI("web: forgot %d unplugged device%s", n, n == 1 ? "" : "s");
    }
    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "forgot", n);
    cJSON_AddNumberToObject(res, "skipped", skipped);
    return reply_result(r, res);
}

// ForgetDevices [[deviceKeys]]: forget devices seen before and unplugged now,
// with their settings (who may use them, serial mode, names), stored once.
// Keys of devices plugged in now are skipped.
static esp_err_t m_forget_devices(httpd_req_t *r, cJSON *args)
{
    cJSON *list = cJSON_GetArrayItem(args, 0), *it;
    int nk = cJSON_IsArray(list) ? cJSON_GetArraySize(list) : 0;
    if (nk < 1 || nk > UB_MAX_KNOWN) {
        return reply_error(r, "ForgetDevices takes a list of the keys of unplugged devices");
    }
    const char *keys[UB_MAX_KNOWN];
    int k = 0;
    cJSON_ArrayForEach(it, list)
    {
        if (!cJSON_IsString(it) || !it->valuestring[0]) {
            return reply_error(r, "bad list of device keys");
        }
        keys[k++] = it->valuestring;
    }
    return forget(r, keys, k);
}

// ForgetUnplugged []: forget every device not plugged in now.
static esp_err_t m_forget_unplugged(httpd_req_t *r, cJSON *args)
{
    (void)args;
    return forget(r, NULL, -1);
}

// RetryUsbPort [hubBusid, port]: switch on again a hub port switched off
// after a limit (too many devices or hubs, descriptor too long), or switch
// off and on a port whose device did not answer during setup.
static esp_err_t m_retry_usb_port(httpd_req_t *r, cJSON *args)
{
    const char *hub = arg_str(args, 0);
    cJSON *port = cJSON_GetArrayItem(args, 1);
    if (!hub || !cJSON_IsNumber(port)) {
        return reply_error(r, "RetryUsbPort takes a hub's bus id and a port number");
    }
    if (!cfg.usb_port_retry || cfg.usb_port_retry(hub, port->valueint) != 0) {
        return reply_error(r, "that port has nothing to retry (not switched off, and not a device that did not answer)");
    }
    return reply_result(r, NULL);
}

// SetName [name]: the device's name, also its mDNS host name (NAME.local)
// from the restart that follows. Refused when another device on the
// network uses it.
static esp_err_t m_set_name(httpd_req_t *r, cJSON *args)
{
    const char *name = arg_str(args, 0);
    char err[200];
    if (!name) {
        return reply_error(r, NAME_RULES);
    }
    if (check_new_name(name, err, sizeof(err)) != 0) {
        return reply_error(r, err);
    }
    if (store_name(name) != 0) {
        return reply_error(r, "storing the name failed");
    }
    UB_LOGI("web: name set to %s, restarting", name);
    ubweb_restart_later(1500);
    return reply_result(r, NULL);
}

// FirstSetup [name, newPassword]: the first login's form, the device's name
// and (while it is still the default) a new page password at once. An empty
// password keeps the one set already. Restarts when the name changed.
static esp_err_t m_first_setup(httpd_req_t *r, cJSON *args)
{
    const char *name = arg_str(args, 0), *pw = arg_str(args, 1);
    char err[200];
    if (!name || !pw) {
        return reply_error(r, "FirstSetup takes a name and a password");
    }
    if (!password_set() && !pw[0]) {
        return reply_error(r, "choose a new page password: admin cannot stay");
    }
    if (password_set() && pw[0]) {
        // Only the default is replaced here; a password of the user's own
        // is changed in Settings, which asks for the current one.
        return reply_error(r, "the page password is already changed: change it in Settings (it asks for the current one)");
    }
    int rename = strcmp(name, cfg.node->name) != 0 || !name_chosen();
    if (rename && check_new_name(name, err, sizeof(err)) != 0) {
        return reply_error(r, err);
    }
    if (pw[0]) {
        if (store_password(pw, err, sizeof(err)) != 0) {
            return reply_error(r, err);
        }
        end_sessions();
        start_session(r);
    }
    if (rename && store_name(name) != 0) {
        return reply_error(r, "storing the name failed");
    }
    int restart = strcmp(name, cfg.node->name) != 0;
    UB_LOGI("web: first setup saved (name %s)%s", name, restart ? ", restarting" : "");
    if (restart) {
        ubweb_restart_later(1500);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "restart", restart);
    return reply_result(r, o);
}

static esp_err_t m_set_wifi(httpd_req_t *r, cJSON *args)
{
    const char *ssid = arg_str(args, 0), *pass = arg_str(args, 1);
    if (!valid_ssid(ssid) || !valid_wifi_pass(pass)) {
        return reply_error(r, "the Wi-Fi network name must have 1 to 32 characters and its password 8 to 63 (or none)");
    }
    if (cfg_set("wifi_ssid", ssid) != 0 || cfg_set("wifi_pass", pass) != 0) {
        return reply_error(r, "storing the Wi-Fi settings failed");
    }
    UB_LOGI("web: Wi-Fi network changed to %s, restarting", ssid);
    ubweb_restart_later(1500);
    return reply_result(r, NULL);
}

// SetNetwork [mode, board, pins]: Auto, Wired or Wi-Fi, the Ethernet module
// ("none", a profile, or "custom" with pins "SCLK,MOSI,MISO,CS,INT,RST").
// Takes effect after a restart, which follows.
static esp_err_t m_set_network(httpd_req_t *r, cJSON *args)
{
    const char *mode = arg_str(args, 0), *board = arg_str(args, 1), *pins = arg_str(args, 2);
    if (!mode || !board || !pins) {
        return reply_error(r, "SetNetwork takes a mode, an Ethernet module and pins (text)");
    }
    if (strcmp(mode, "auto") != 0 && strcmp(mode, "wired") != 0 && strcmp(mode, "wifi") != 0) {
        return reply_error(r, "the network is auto, wired or wifi");
    }
    if (cfg.eth_board_label == NULL && strcmp(board, "none") != 0) {
        return reply_error(r, "this firmware has no wired network support");
    }
    if (strcmp(board, "none") != 0 && !cfg.eth_board_label(board)[0]) {
        return reply_error(r, "unknown Ethernet module");
    }
    if (strcmp(board, "custom") == 0 && cfg.eth_custom_supported && !cfg.eth_custom_supported()) {
        return reply_error(r, "this board has its own Ethernet: custom pins are not offered");
    }
    if (strcmp(board, "custom") == 0 && (strlen(pins) > 40 || cfg.eth_check_pins(pins) != 0)) {
        return reply_error(r, "pins are six numbers SCLK,MOSI,MISO,CS,INT,RST (INT and RST may be -1), all different, "
                              "not USB (19, 20), flash or PSRAM (26 to 37), strapping pins (0, 3, 45, 46), the "
                              "console (43, 44), the light or the button");
    }
    if (strcmp(mode, "wired") == 0 && strcmp(board, "none") == 0) {
        return reply_error(r, "wired needs an Ethernet module: choose one first");
    }
    // eth_tries: saving starts the count of failed Ethernet starts afresh.
    if (cfg_set("net_mode", mode) != 0 || cfg_set("eth_board", board) != 0 ||
        cfg_set("eth_pins", strcmp(board, "custom") == 0 ? pins : "") != 0 || cfg_set("eth_tries", "0") != 0) {
        return reply_error(r, "storing the network settings failed");
    }
    UB_LOGI("web: network %s, Ethernet module %s: restarting", mode, board);
    ubweb_restart_later(1500);
    return reply_result(r, NULL);
}

static int nvs_put_blob(const char *key, const void *v, size_t n);

// SetMqtt [on, uri, user, password]: Home Assistant entities over MQTT
// discovery. An empty password keeps the stored one; off keeps the settings,
// unless the address, user and password are all empty: then they are forgotten.
static esp_err_t m_set_mqtt(httpd_req_t *r, cJSON *args)
{
    cJSON *on = cJSON_GetArrayItem(args, 0);
    const char *uri = arg_str(args, 1), *user = arg_str(args, 2), *pass = arg_str(args, 3);
    if (!cfg.mqtt_changed) {
        return reply_error(r, "this firmware has no Home Assistant support");
    }
    if (!cJSON_IsBool(on) || !uri || !user || !pass) {
        return reply_error(r, "SetMqtt takes true or false, the broker address, a user and a password");
    }
    int tls = strncmp(uri, "mqtts://", 8) == 0;
    if (cJSON_IsTrue(on) && ((strncmp(uri, "mqtt://", 7) != 0 && !tls) || strlen(uri) < (tls ? 9 : 8) || strlen(uri) > 120)) {
        return reply_error(r, "the broker address looks like mqtt://192.168.1.10:1883 or mqtts://broker.example:8883");
    }
    if (strchr(uri, '@') != NULL) {
        return reply_error(r, "put the user and password in their own boxes, not in the address");
    }
    if (cJSON_IsTrue(on) && tls) {
        // SetMqttTrust stores the subject with the certificate: no subject, no certificate.
        char t[8], cn[100];
        cfg_get("mqtt_trust", t, sizeof(t));
        if (strcmp(t, "ca") == 0 && cfg_get("mqtt_ca_cn", cn, sizeof(cn)) != 0) {
            return reply_error(r, "paste the CA certificate of the broker first, or choose the built in list of public CAs");
        }
    }
    if (strlen(user) > 60 || strlen(pass) > 90) {
        return reply_error(r, "user or password too long");
    }
    int set = cJSON_IsTrue(on); // turning off keeps the address, user and password for later
    if (!set && !uri[0] && !user[0] && !pass[0]) {
        // Off with every box empty: forget the broker, its password and the CA.
        static const char *const keys[] = {"mqtt_uri", "mqtt_user", "mqtt_pass", "mqtt_trust", "mqtt_ca", "mqtt_ca_cn", "mqtt_ca_exp"};
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (nvs_put_blob(keys[i], NULL, 0) != 0) {
                return reply_error(r, "removing the settings failed");
            }
        }
    }
    if (cfg_set("mqtt_on", set ? "1" : "0") != 0 || (set && cfg_set("mqtt_uri", uri) != 0) ||
        (set && cfg_set("mqtt_user", user) != 0) || (set && pass[0] && cfg_set("mqtt_pass", pass) != 0)) {
        return reply_error(r, "storing the settings failed");
    }
    UB_LOGI("web: Home Assistant over MQTT %s", cJSON_IsTrue(on) ? "on" : "off");
    cfg.mqtt_changed();
    return reply_result(r, NULL);
}

static esp_err_t m_scan(httpd_req_t *r, cJSON *args)
{
    wifi_scan_config_t sc = {.show_hidden = false};
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        return reply_error(r, "scanning failed (try again in a moment)");
    }
    uint16_t n = 24;
    wifi_ap_record_t *recs = calloc(n, sizeof(*recs));
    if (recs == NULL) {
        return reply_error(r, "out of memory");
    }
    esp_wifi_scan_get_ap_records(&n, recs);
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        const char *ssid = (const char *)recs[i].ssid;
        if (!ssid[0]) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < i; j++) {
            dup |= strcmp(ssid, (const char *)recs[j].ssid) == 0; // strongest first: keep that one
        }
        if (dup) {
            continue;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", ssid);
        cJSON_AddNumberToObject(o, "rssi", recs[i].rssi);
        cJSON_AddBoolToObject(o, "secure", recs[i].authmode != WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(a, o);
    }
    free(recs);
    return reply_result(r, a);
}

static esp_err_t m_setup_mode(httpd_req_t *r, cJSON *args)
{
    if (cfg.setup_mode == NULL) {
        return reply_error(r, "not available");
    }
    cfg.setup_mode();
    return reply_result(r, NULL);
}

// SetTestDevice [count]: 0 (or false) for off, 1 to 4 (true is 1).
static esp_err_t m_set_test(httpd_req_t *r, cJSON *args)
{
    cJSON *a = cJSON_GetArrayItem(args, 0);
    int n = -1;
    if (cJSON_IsBool(a)) {
        n = cJSON_IsTrue(a) ? 1 : 0;
    } else if (cJSON_IsNumber(a)) {
        n = (int)a->valuedouble;
    }
    if (cfg.set_test_device == NULL) {
        return reply_error(r, "not available");
    }
    if (n < 0 || n > 4 || cfg.set_test_device(n) != 0) {
        return reply_error(r, "test devices: 0 (off) to 4");
    }
    return reply_result(r, cJSON_CreateNumber(n));
}

// TestPlug [index, present]: unplugs (false) or plugs (true) test device
// index (1 based, as in its serial FAKE000n).
static esp_err_t m_test_plug(httpd_req_t *r, cJSON *args)
{
    cJSON *i = cJSON_GetArrayItem(args, 0), *p = cJSON_GetArrayItem(args, 1);
    if (!cJSON_IsNumber(i) || !cJSON_IsBool(p)) {
        return reply_error(r, "TestPlug takes a device number and true or false");
    }
    if (cfg.test_plug == NULL || cfg.test_plug((int)i->valuedouble - 1, cJSON_IsTrue(p)) != 0) {
        return reply_error(r, "no such test device");
    }
    return reply_result(r, NULL);
}

static int nvs_put_blob(const char *key, const void *v, size_t n)
{
    nvs_handle_t h;
    if (nvs_open(UBWEB_NVS, NVS_READWRITE, &h) != ESP_OK) {
        return -1;
    }
    esp_err_t e = v ? nvs_set_blob(h, key, v, n) : nvs_erase_key(h, key);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        e = ESP_OK;
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

// SetWebCert [certPEM, keyPEM]: the page's own certificate (the device's
// certificate first, then the chain) and its key, checked before they are
// stored. HTTPS restarts with it a moment later.
static esp_err_t m_set_web_cert(httpd_req_t *r, cJSON *args)
{
    const char *c = arg_str(args, 0), *k = arg_str(args, 1);
    if (!c || !k || !c[0] || !k[0]) {
        return reply_error(r, "SetWebCert takes the certificate and the key, both PEM");
    }
    size_t cl = strlen(c) + 1, kl = strlen(k) + 1; // PEM parsing counts the NUL
    if (cl > MAX_CERT_PEM || kl > 4096) {
        return reply_error(r, "the certificate or key is too long");
    }
    ub_cert_info_t ci;
    char err[160];
    if (ub_check_cert_key((const uint8_t *)c, cl, (const uint8_t *)k, kl, clock_now(), &ci, err, sizeof(err)) != 0) {
        return reply_error(r, err);
    }
    if (nvs_put_blob(KEY_WEB_CERT, c, cl) != 0 || nvs_put_blob(KEY_WEB_KEY, k, kl) != 0) {
        return reply_error(r, "storing the certificate failed");
    }
    UB_LOGI("web: own certificate stored: %s (%s, until %s)", ci.subject, ci.issuer, ci.expires);
    reload_wanted = 1;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "subject", ci.subject);
    cJSON_AddStringToObject(o, "issuer", ci.issuer);
    cJSON_AddStringToObject(o, "expires", ci.expires);
    cJSON_AddStringToObject(o, "sha256", ci.sha256);
    return reply_result(r, o);
}

// ClearWebCert: back to the self-signed certificate.
static esp_err_t m_clear_web_cert(httpd_req_t *r, cJSON *args)
{
    if (nvs_put_blob(KEY_WEB_CERT, NULL, 0) != 0 || nvs_put_blob(KEY_WEB_KEY, NULL, 0) != 0) {
        return reply_error(r, "removing the certificate failed");
    }
    reload_wanted = 1;
    return reply_result(r, NULL);
}

#define MAX_CA_PEM 6144

// SetMqttTrust [trust, caPEM]: whom the broker's certificate must be signed
// by when the address is mqtts://. trust is "bundle" (the public CAs built
// into the firmware) or "ca" (the certificate in caPEM, checked before it
// is stored; an empty caPEM keeps the stored one). The certificate is always
// verified, and the broker's name must match it. MQTT restarts with the
// next SetMqtt, so send this first.
static esp_err_t m_set_mqtt_trust(httpd_req_t *r, cJSON *args)
{
    const char *trust = arg_str(args, 0), *pem = arg_str(args, 1);
    if (!cfg.mqtt_changed) {
        return reply_error(r, "this firmware has no Home Assistant support");
    }
    if (!trust || !pem || (strcmp(trust, "bundle") != 0 && strcmp(trust, "ca") != 0)) {
        return reply_error(r, "SetMqttTrust takes bundle or ca, and the CA certificate in PEM (empty keeps the stored one)");
    }
    cJSON *o = cJSON_CreateObject();
    if (strcmp(trust, "ca") == 0 && pem[0]) {
        size_t n = strlen(pem) + 1; // PEM parsing counts the NUL
        if (n > MAX_CA_PEM) {
            cJSON_Delete(o);
            return reply_error(r, "the CA text is too long (a few certificates at most)");
        }
        ub_ca_info_t ci;
        char err[160];
        if (ub_check_ca((const uint8_t *)pem, n, clock_now(), &ci, err, sizeof(err)) != 0) {
            cJSON_Delete(o);
            return reply_error(r, err);
        }
        if (nvs_put_blob("mqtt_ca", pem, n) != 0 || cfg_set("mqtt_ca_cn", ci.subject) != 0 ||
            cfg_set("mqtt_ca_exp", ci.expires) != 0) {
            cJSON_Delete(o);
            return reply_error(r, "storing the certificate failed");
        }
        UB_LOGI("web: MQTT CA certificate stored: %s, until %s", ci.subject, ci.expires);
        cJSON_AddStringToObject(o, "subject", ci.subject);
        cJSON_AddStringToObject(o, "expires", ci.expires);
    }
    if (cfg_set("mqtt_trust", trust) != 0) {
        cJSON_Delete(o);
        return reply_error(r, "storing the setting failed");
    }
    return reply_result(r, o);
}

static esp_err_t m_reboot(httpd_req_t *r, cJSON *args)
{
    ubweb_restart_later(1000);
    return reply_result(r, NULL);
}

// SetUsbSpeed [speed]: "full" or "high", on a port that can run at high
// speed (ESP32-P4). Takes effect after a restart, which follows.
static esp_err_t m_set_usb_speed(httpd_req_t *r, cJSON *args)
{
    const char *sp = arg_str(args, 0);
    if (cfg.usb_speed == NULL) {
        return reply_error(r, "this board's USB port runs at full speed only");
    }
    if (!sp || (strcmp(sp, "full") != 0 && strcmp(sp, "high") != 0 && !(cfg.usb_mixed && strcmp(sp, "mixed") == 0))) {
        return reply_error(r, cfg.usb_mixed ? "the USB speed is full, high or mixed" : "the USB speed is full or high");
    }
    if (cfg_set("usb_speed", sp) != 0) {
        return reply_error(r, "storing the USB speed failed");
    }
    UB_LOGI("web: USB port at %s speed: restarting", sp);
    ubweb_restart_later(1500);
    return reply_result(r, NULL);
}

typedef struct {
    const char *name;
    int nargs; // -1: any
    int access;
    esp_err_t (*fn)(httpd_req_t *r, cJSON *args);
} method_t;

static const method_t methods[] = {
    {"GetOverview", 0, OPEN, m_overview},
    {"GetLocal", 0, OPEN, m_local},
    {"Login", 1, OPEN, m_login},
    {"Logout", 0, OPEN, m_logout},
    {"Setup", 4, AUTH, m_setup},
    {"SetPassword", 2, AUTH, m_set_password},
    {"PairCode", 0, AUTH, m_pair_code},
    {"Pair", 3, AUTH, m_pair},
    {"Unpair", 1, AUTH, m_unpair},
    {"SetAccess", 3, AUTH, m_set_access},
    {"SetSerial", 3, AUTH, m_set_serial},
    {"ForgetDevices", 1, AUTH, m_forget_devices},
    {"ForgetUnplugged", 0, AUTH, m_forget_unplugged},
    {"SetName", 1, AUTH, m_set_name},
    {"FirstSetup", 2, AUTH, m_first_setup},
    {"RetryUsbPort", 2, AUTH, m_retry_usb_port},
    {"SetWifi", 2, AUTH, m_set_wifi},
    {"SetNetwork", 3, AUTH, m_set_network},
    {"SetUsbSpeed", 1, AUTH, m_set_usb_speed},
    {"SetMqtt", 4, AUTH, m_set_mqtt},
    {"SetMqttTrust", 2, AUTH, m_set_mqtt_trust},
    {"ScanWifi", 0, AUTH, m_scan},
    {"SetupMode", 0, AUTH, m_setup_mode},
    {"Reboot", 0, AUTH, m_reboot},
    {"SetTestDevice", 1, AUTH, m_set_test},
    {"SetWebCert", 2, AUTH, m_set_web_cert},
    {"ClearWebCert", 0, AUTH, m_clear_web_cert},
    {"TestPlug", 2, AUTH, m_test_plug},
};

static int csrf_ok(httpd_req_t *r)
{
    char v[16];
    return httpd_req_get_hdr_value_str(r, "X-Requested-With", v, sizeof(v)) == ESP_OK && strcmp(v, "usbbridge") == 0;
}

static int allowed(httpd_req_t *r, int access)
{
    switch (access) {
    case OPEN: return 1;
    case AUTH: return is_authed(r);
    }
    return 0;
}

// Plain HTTP off the setup network while HTTPS works: send browsers to
// HTTPS (GET) or refuse (API calls carry passwords). 1 when answered here.
static int plain_gate(httpd_req_t *r)
{
    if (is_tls(r) || !https_up || via_ap(r)) {
        return 0;
    }
    if (r->method != HTTP_GET) {
        httpd_resp_set_status(r, "403 Forbidden");
        httpd_resp_set_type(r, "application/json");
        httpd_resp_sendstr(r, "{\"error\":\"use https:// for this page\"}");
        return 1;
    }
    char host[96] = "";
    if (httpd_req_get_hdr_value_str(r, "Host", host, sizeof(host)) != ESP_OK || !host[0]) {
        esp_netif_ip_info_t ip;
        esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (n && esp_netif_get_ip_info(n, &ip) == ESP_OK) {
            snprintf(host, sizeof(host), IPSTR, IP2STR(&ip.ip));
        }
    }
    // Drop a port ("host:80"), but keep IPv6 brackets.
    char *c = strrchr(host, ':');
    if (c && (host[0] != '[' || strchr(c, ']') == NULL)) {
        *c = 0;
    }
    for (char *p = host; *p; p++) {
        if (!isalnum((unsigned char)*p) && !strchr(".-[]:", *p)) {
            *p = 0; // nothing odd into the header
            break;
        }
    }
    char loc[128];
    snprintf(loc, sizeof(loc), "https://%s/", host);
    httpd_resp_set_status(r, "301 Moved Permanently");
    httpd_resp_set_hdr(r, "Location", loc);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_send(r, "", 0);
    return 1;
}

// httpd_req_recv, but a client that went away without a word (its network
// dropped) ends in an error after three silent waits. The server has one task:
// waiting for ever here would stop the page for everybody.
static int recv_some(httpd_req_t *r, char *buf, size_t len)
{
    for (int i = 0; i < 3; i++) {
        int n = httpd_req_recv(r, buf, len);
        if (n != HTTPD_SOCK_ERR_TIMEOUT) {
            return n;
        }
    }
    return HTTPD_SOCK_ERR_FAIL;
}

static esp_err_t api_handler(httpd_req_t *r)
{
    if (plain_gate(r)) {
        return ESP_OK;
    }
    if (!csrf_ok(r)) {
        httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "missing X-Requested-With");
        return ESP_OK;
    }
    const char *name = r->uri + strlen("/api/");
    const method_t *m = NULL;
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        if (strcmp(methods[i].name, name) == 0) {
            m = &methods[i];
        }
    }
    if (m == NULL) {
        char e[96];
        snprintf(e, sizeof(e), "unknown method \"%.40s\"", name);
        return reply_error(r, e);
    }
    if (r->content_len > MAX_BODY) {
        return reply_error(r, "bad request: too large");
    }
    char *body = calloc(1, r->content_len + 1);
    if (body == NULL) {
        return reply_error(r, "out of memory");
    }
    size_t got = 0;
    while (got < r->content_len) {
        int n = recv_some(r, body + got, r->content_len - got);
        if (n <= 0) {
            memset(body, 0, got);
            free(body);
            return ESP_FAIL;
        }
        got += (size_t)n;
    }
    cJSON *args = got ? cJSON_Parse(body) : cJSON_CreateArray();
    // The body can hold passwords: clear it before freeing.
    memset(body, 0, got);
    free(body);
    if (args == NULL || !cJSON_IsArray(args)) {
        cJSON_Delete(args);
        return reply_error(r, "bad request: the arguments must be a JSON array");
    }
    esp_err_t e;
    if (m->nargs >= 0 && cJSON_GetArraySize(args) != m->nargs) {
        char msg[80];
        snprintf(msg, sizeof(msg), "%s takes %d arguments, got %d", m->name, m->nargs, cJSON_GetArraySize(args));
        e = reply_error(r, msg);
    } else if (!allowed(r, m->access)) {
        e = reply_error(r, "log in first");
    } else {
        answered = 1;
        e = m->fn(r, args);
    }
    // Wipe strings that may be passwords or codes.
    cJSON *it;
    cJSON_ArrayForEach(it, args)
    {
        if (cJSON_IsString(it) && it->valuestring) {
            memset(it->valuestring, 0, strlen(it->valuestring));
        }
    }
    cJSON_Delete(args);
    return e;
}

// ---- firmware update ----

static esp_err_t ota_handler(httpd_req_t *r)
{
    if (plain_gate(r)) {
        return ESP_OK;
    }
    if (!csrf_ok(r)) {
        httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "missing X-Requested-With");
        return ESP_OK;
    }
    if (!is_authed(r)) {
        return reply_error(r, "log in first");
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (part == NULL) {
        return reply_error(r, "no update partition");
    }
    if (r->content_len == 0 || r->content_len > part->size) {
        return reply_error(r, "the file is empty or larger than the update partition");
    }
    esp_ota_handle_t h;
    if (esp_ota_begin(part, r->content_len, &h) != ESP_OK) {
        return reply_error(r, "cannot start the update");
    }
    UB_LOGI("web: firmware update, %u bytes into %s", (unsigned)r->content_len, part->label);
    char *buf = malloc(4096);
    size_t left = r->content_len;
    esp_err_t err = buf ? ESP_OK : ESP_ERR_NO_MEM;
    int checked = 0;
    while (err == ESP_OK && left > 0) {
        int n = recv_some(r, buf, left < 4096 ? left : 4096);
        if (n <= 0) {
            err = ESP_FAIL;
            break;
        }
        if (!checked) {
            checked = 1;
            if ((uint8_t)buf[0] != 0xE9) { // ESP image magic
                err = ESP_ERR_INVALID_ARG;
                break;
            }
        }
        err = esp_ota_write(h, buf, (size_t)n);
        left -= (size_t)n;
    }
    free(buf);
    if (err != ESP_OK) {
        esp_ota_abort(h);
        UB_LOGW("web: update failed (%s)", esp_err_to_name(err));
        return reply_error(r, err == ESP_ERR_INVALID_ARG ? "that is not an ESP32 firmware image (use usbbridge-esp32.bin)"
                                                         : "the upload failed");
    }
    err = esp_ota_end(h);
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(part);
    }
    if (err != ESP_OK) {
        UB_LOGW("web: update rejected (%s)", esp_err_to_name(err));
        return reply_error(r, err == ESP_ERR_OTA_VALIDATE_FAILED ? "the image did not validate (wrong chip or damaged file)"
                                                                 : "could not switch to the new firmware");
    }
    UB_LOGI("web: update written to %s, restarting", part->label);
    ubweb_restart_later(1500);
    return reply_result(r, cJSON_CreateString(part->label));
}

// The Wi-Fi co-processor's firmware (ESP32-P4 board): the image goes
// through esp_hosted into the co-processor's other slot; then the device
// restarts to meet it again. Best sent over the cable: over Wi-Fi the
// co-processor carries its own update.
static esp_err_t coproc_ota_handler(httpd_req_t *r)
{
    if (plain_gate(r)) {
        return ESP_OK;
    }
    if (!csrf_ok(r)) {
        httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "missing X-Requested-With");
        return ESP_OK;
    }
    if (!is_authed(r)) {
        return reply_error(r, "log in first");
    }
    if (cfg.coproc_ota_begin == NULL) {
        return reply_error(r, "this board has no Wi-Fi co-processor");
    }
    if (r->content_len < 64 || r->content_len > 4 * 1024 * 1024) {
        return reply_error(r, "the file is empty or too large");
    }
    char *buf = malloc(4096);
    if (buf == NULL) {
        return reply_error(r, "out of memory");
    }
    size_t left = r->content_len;
    int started = 0;
    const char *fail = NULL;
    while (fail == NULL && left > 0) {
        int n = recv_some(r, buf, left < 4096 ? left : 4096);
        if (n <= 0) {
            fail = "the upload failed";
            break;
        }
        if (!started) {
            // ESP image header: magic 0xE9, chip id at bytes 12 and 13.
            unsigned chip = n >= 14 ? ((uint8_t)buf[12] | (uint8_t)buf[13] << 8) : 0xFFFF;
            if (n < 14 || (uint8_t)buf[0] != 0xE9 || chip != cfg.coproc_chip) {
                fail = "that is not a firmware image for the Wi-Fi co-processor (ESP32-C6)";
                break;
            }
            if (cfg.coproc_ota_begin(r->content_len) != 0) {
                fail = "the co-processor did not start the update";
                break;
            }
            started = 1;
            UB_LOGI("web: Wi-Fi co-processor update, %u bytes", (unsigned)r->content_len);
        }
        if (cfg.coproc_ota_write((const uint8_t *)buf, (size_t)n) != 0) {
            fail = "the co-processor refused part of the image";
            break;
        }
        left -= (size_t)n;
    }
    free(buf);
    if (fail == NULL && cfg.coproc_ota_end() != 0) {
        fail = "the co-processor did not accept the image";
    }
    if (fail != NULL) {
        UB_LOGW("web: co-processor update: %s", fail);
        if (started) {
            ubweb_restart_later(2000); // meet the co-processor afresh
        }
        return reply_error(r, fail);
    }
    UB_LOGI("web: co-processor update done, restarting");
    ubweb_restart_later(3000);
    return reply_result(r, NULL);
}

// ---- pages ----

static esp_err_t page_handler(httpd_req_t *r)
{
    if (plain_gate(r)) {
        return ESP_OK;
    }
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
    return httpd_resp_send(r, page_html_start, (ssize_t)strlen(page_html_start)); // EMBED_TXTFILES adds a NUL
}

// Anything else: on the setup access point, send the browser to the page
// (captive portal checks such as /generate_204 land here); else 404.
static esp_err_t not_found(httpd_req_t *r, httpd_err_code_t code)
{
    if (via_ap(r)) {
        char loc[40];
        uint32_t a = netif_addr("WIFI_AP_DEF");
        snprintf(loc, sizeof(loc), "http://" IPSTR "/", IP2STR((esp_ip4_addr_t *)&a));
        httpd_resp_set_status(r, "302 Found");
        httpd_resp_set_hdr(r, "Location", loc);
        httpd_resp_send(r, "", 0);
        return ESP_OK;
    }
    if (plain_gate(r)) {
        return ESP_OK;
    }
    httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "not found");
    return ESP_OK;
}

static void register_all(httpd_handle_t srv)
{
    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_handler},
        {.uri = "/index.html", .method = HTTP_GET, .handler = page_handler},
        {.uri = "/api/ota", .method = HTTP_POST, .handler = ota_handler},
        {.uri = "/api/coproc-ota", .method = HTTP_POST, .handler = coproc_ota_handler},
        {.uri = "/api/*", .method = HTTP_POST, .handler = api_handler},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(srv, &uris[i]);
    }
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, not_found);
}

// ---- the HTTPS certificate: the user's own (NVS), else self-signed ----

#define AP_IP_BYTES {192, 168, 4, 1}

static httpd_handle_t https_srv;
static uint8_t *own_cert, *own_key; // in use while HTTPS runs with them
static uint32_t cert_ip;             // the station address the self-signed one names
static uint32_t cert_eth_ip;         // and the wired one
#define KEY_SS_CERT "web_ss_crt"     // the self-signed certificate (DER), kept across starts
#define KEY_SS_META "web_ss_meta"    // what it names (ss_meta_t)
#define SS_IPS 4
static int ss_kept;                  // the self-signed certificate in use is the kept one
typedef struct {
    char name[UB_NAME_MAX + 1];
    char mdns[48];
    uint32_t ips[SS_IPS];
} ss_meta_t;

// Seconds since 1970, or 0 while the clock is not set (no SNTP answer yet).
static long long clock_now(void)
{
    time_t t = time(NULL);
    return t > 1735689600 ? (long long)t : 0; // after 2025-01-01
}

// The blob is followed by a 0 byte that *len does not count, so a text blob can be read as a string: the device
// names ("key<TAB>name\n" lines, stored without a 0) were split with strtok_r, which ran past the end of the buffer
// and wrote 0s into the next heap block wherever leftover RAM held a newline or a tab (a crash on the next request).
static uint8_t *nvs_blob(const char *key, size_t *len)
{
    nvs_handle_t h;
    *len = 0;
    if (nvs_open(UBWEB_NVS, NVS_READONLY, &h) != ESP_OK) {
        return NULL;
    }
    uint8_t *b = NULL;
    size_t n = 0;
    if (nvs_get_blob(h, key, NULL, &n) == ESP_OK && n > 0 && (b = malloc(n + 1)) != NULL &&
        nvs_get_blob(h, key, b, &n) != ESP_OK) {
        free(b);
        b = NULL;
    }
    if (b != NULL) {
        b[n] = 0;
    }
    nvs_close(h);
    *len = b ? n : 0;
    return b;
}

static void free_own(void)
{
    if (own_key) {
        memset(own_key, 0, strlen((char *)own_key));
    }
    free(own_cert);
    free(own_key);
    own_cert = own_key = NULL;
}

static int start_https_with(const uint8_t *cert, size_t cl, const uint8_t *key, size_t kl)
{
    httpd_ssl_config_t sc = HTTPD_SSL_CONFIG_DEFAULT();
    sc.servercert = cert;
    sc.servercert_len = cl;
    sc.prvtkey_pem = key; // DER works too: mbedTLS tells them apart
    sc.prvtkey_len = kl;
    sc.port_secure = HTTPS_PORT;
    sc.httpd.stack_size = 16384; // TLS handshakes, and Pair runs one more on this task
    sc.httpd.max_open_sockets = 4;
    sc.httpd.lru_purge_enable = true;
    sc.httpd.uri_match_fn = httpd_uri_match_wildcard;
    sc.httpd.recv_wait_timeout = 10;
    sc.httpd.send_wait_timeout = 10;
    // Checked each time a read has waited recv_wait_timeout: a connection that
    // says nothing holds the server up for one such wait, not two (the default,
    // 10 s, is just not over after the first).
    sc.tls_handshake_timeout_ms = 5000;
    httpd_handle_t srv;
    esp_err_t e = httpd_ssl_start(&srv, &sc);
    if (e != ESP_OK) {
        UB_LOGE("web: HTTPS did not start (%s)", esp_err_to_name(e));
        return -1;
    }
    register_all(srv);
    https_srv = srv;
    return 0;
}

// Starts HTTPS: with the stored certificate when it is good, else with a
// self-signed one made from the node key, naming the device, its .local
// names, its address on the network and the setup network's.
static int start_https(void)
{
    own_error[0] = 0;
    size_t cl = 0, kl = 0;
    uint8_t *c = nvs_blob(KEY_WEB_CERT, &cl), *k = nvs_blob(KEY_WEB_KEY, &kl);
    if (c && k) {
        ub_cert_info_t ci;
        if (ub_check_cert_key(c, cl, k, kl, clock_now(), &ci, own_error, sizeof(own_error)) == 0 &&
            start_https_with(c, cl, k, kl) == 0) {
            own_cert = c;
            own_key = k;
            cert_own = 1;
            cert_info = ci;
            snprintf(cert_sha, sizeof(cert_sha), "%s", ci.sha256);
            UB_LOGI("web: page on https port %d with its own certificate %s (%s, until %s)", HTTPS_PORT, ci.subject,
                    ci.issuer, ci.expires);
            return 0;
        }
        if (!own_error[0]) {
            snprintf(own_error, sizeof(own_error), "HTTPS did not start with it");
        }
        UB_LOGW("web: the stored certificate is not used (%s): self-signed instead", own_error);
    }
    if (k) {
        memset(k, 0, kl);
    }
    free(c);
    free(k);
    cert_own = 0;

    static uint8_t cert[1200], key[256];
    ub_node_t *n = cfg.node;
    char local[UB_NAME_MAX + 8];
    snprintf(local, sizeof(local), "%s.local", n->name);
    const char *dns[4];
    int nd = 0;
    dns[nd++] = n->name;
    dns[nd++] = local;
    if (cfg.mdns_name && cfg.mdns_name[0]) {
        dns[nd++] = cfg.mdns_name;
    }
    cert_ip = netif_addr("WIFI_STA_DEF");
    cert_eth_ip = netif_addr("ETH_DEF");
    const uint32_t cur[2] = {cert_ip, cert_eth_ip};
    // The self-signed certificate is kept in NVS, so the fingerprint a
    // browser accepted stays the same across restarts, address changes and
    // firmware updates. It is made again only for a new name (or with NVS
    // erased). It names the addresses known when it was made; a browser
    // that accepted it once accepts it on another address the same way.
    ss_meta_t want = {0}, old = {0};
    snprintf(want.name, sizeof(want.name), "%s", n->name);
    snprintf(want.mdns, sizeof(want.mdns), "%s", cfg.mdns_name ? cfg.mdns_name : "");
    size_t ml = 0, sl = 0;
    uint8_t *m = nvs_blob(KEY_SS_META, &ml), *sc = nvs_blob(KEY_SS_CERT, &sl);
    if (m && ml == sizeof(old)) {
        memcpy(&old, m, sizeof(old));
    }
    int reuse = m && ml == sizeof(old) && sc && sl > 0 && sl <= sizeof(cert) && strcmp(old.name, want.name) == 0 &&
                strcmp(old.mdns, want.mdns) == 0;
    int len;
    ss_kept = reuse;
    if (reuse) {
        memcpy(cert, sc, sl);
        len = (int)sl;
        uint8_t h[32];
        mbedtls_sha256(cert, sl, h, 0);
        for (int i = 0; i < 32; i++) {
            snprintf(cert_sha + 2 * i, 3, "%02x", h[i]);
        }
    } else {
        // Addresses: the current ones first, then those named before, then
        // the setup network's.
        int nw = 0;
        for (int i = 0; i < 2; i++) {
            if (cur[i] && nw < SS_IPS) {
                want.ips[nw++] = cur[i];
            }
        }
        for (int j = 0; j < SS_IPS && nw < SS_IPS; j++) {
            if (old.ips[j] && old.ips[j] != cur[0] && old.ips[j] != cur[1]) {
                want.ips[nw++] = old.ips[j];
            }
        }
        uint8_t ips[SS_IPS + 1][4];
        static const uint8_t ap_ip[4] = AP_IP_BYTES;
        for (int i = 0; i < nw; i++) {
            memcpy(ips[i], &want.ips[i], 4); // network byte order, as the SAN wants
        }
        memcpy(ips[nw], ap_ip, 4);
        len = ub_identity_web_cert(&n->id, n->name, dns, nd, (const uint8_t (*)[4])ips, nw + 1, cert, sizeof(cert),
                                   cert_sha);
        // Kept only once it names an address on the network: one made before
        // there is any lasts until the address comes (then HTTPS restarts).
        if (len > 0 && nw > 0 && nvs_put_blob(KEY_SS_CERT, cert, (size_t)len) == 0 &&
            nvs_put_blob(KEY_SS_META, &want, sizeof(want)) == 0) {
            ss_kept = 1;
            UB_LOGI("web: new self-signed certificate, kept for later starts");
        }
    }
    free(m);
    free(sc);
    int klen = ub_identity_key_der(&n->id, key, sizeof(key));
    if (len <= 0 || klen <= 0) {
        UB_LOGE("web: cannot make the HTTPS certificate (%d, %d)", len, klen);
        cert_sha[0] = 0;
        return -1;
    }
    memset(&cert_info, 0, sizeof(cert_info));
    snprintf(cert_info.subject, sizeof(cert_info.subject), "%s", n->name);
    snprintf(cert_info.issuer, sizeof(cert_info.issuer), "itself (self-signed)");
    snprintf(cert_info.expires, sizeof(cert_info.expires), "2049-12-31");
    snprintf(cert_info.sha256, sizeof(cert_info.sha256), "%s", cert_sha);
    if (start_https_with(cert, (size_t)len, key, (size_t)klen) != 0) {
        return -1;
    }
    UB_LOGI("web: page on https port %d, self-signed certificate SHA-256 %s", HTTPS_PORT, cert_sha);
    return 0;
}

void ubweb_tick(void)
{
    uint32_t ip = netif_addr("WIFI_STA_DEF"), eip = netif_addr("ETH_DEF");
    // A first address for a self-signed certificate not kept yet: make the
    // one to keep, naming it. A kept one never changes with the address.
    int moved = !cert_own && !ss_kept && https_up && ((ip != 0 && ip != cert_ip) || (eip != 0 && eip != cert_eth_ip));
    if (!reload_wanted && !moved) {
        return;
    }
    reload_wanted = 0;
    if (moved) {
        UB_LOGI("web: first address: the self-signed certificate to keep");
    }
    if (https_srv) {
        httpd_ssl_stop(https_srv);
        https_srv = NULL;
    }
    free_own();
    // Should HTTPS not come back, plain HTTP serves the page everywhere
    // (https_up 0), so the next update still gets in.
    https_up = start_https() == 0;
}

int ubweb_start(const ubweb_config_t *c)
{
    cfg = *c;
    load_sessions();
    https_up = start_https() == 0;
    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    // Plain HTTP: the setup network, redirects, and the fallback when HTTPS
    // is down (then it serves everything, so updates stay possible).
    hc.stack_size = https_up ? 10240 : 12288;
    hc.max_open_sockets = https_up ? 3 : 5;
    hc.lru_purge_enable = true;
    hc.uri_match_fn = httpd_uri_match_wildcard;
    hc.recv_wait_timeout = 10;
    hc.send_wait_timeout = 10;
    httpd_handle_t srv;
    if (httpd_start(&srv, &hc) != ESP_OK) {
        UB_LOGE("web: cannot start the plain HTTP server");
        return https_up ? 0 : -1;
    }
    register_all(srv);
    UB_LOGI("web: plain HTTP on port %d (%s)", hc.server_port,
            https_up ? "redirects to HTTPS, page on the setup network" : "HTTPS is down: serving the page");
    return 0;
}
