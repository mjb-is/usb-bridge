// usb-bridge sharing node on the ESP32-S3 or ESP32-P4: settings and node
// identity in NVS, Wi-Fi (with a setup access point), the web page, the
// light and button, pairing, then sharing the USB devices with the paired
// peers.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs_eventfd.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "ub_fake_cdc.h"
#include "ub_log.h"
#include "ub_node.h"
#include "ub_tusb.h"
#include "ub_usbhost.h"
#include "ubweb.h"

static const char *TAG = "usb-bridge";

#if CONFIG_UB_USB_TINYUSB
// The TinyUSB backend's hubs for the page's tree.
static int web_hubs(ubweb_hub_t *out, int max)
{
    ub_tusb_hub_t *h = ub_list_calloc(UBWEB_MAX_HUBS, sizeof(ub_tusb_hub_t)); // off the server task's stack
    if (h == NULL) {
        return 0;
    }
    int n = ub_tusb_hubs(h, max < UBWEB_MAX_HUBS ? max : UBWEB_MAX_HUBS);
    for (int i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        snprintf(out[i].busid, sizeof(out[i].busid), "%s", h[i].busid);
        out[i].vid = h[i].vid;
        out[i].pid = h[i].pid;
        out[i].ports = h[i].ports;
        out[i].power = h[i].power;
        out[i].speed = h[i].speed;
        for (int p = 1; p <= UBWEB_HUB_PORTS && p <= UB_TUSB_HUB_PORTS; p++) {
            out[i].problem[p] = ub_tusb_port_state_name(h[i].state[p]);
            out[i].status[p] = h[i].status[p];
        }
    }
    free(h);
    return n;
}

// The TinyUSB backend's pools for the status.
static int web_pools(const char **name, int *used, int *max, int n)
{
    ub_tusb_usage_t u;
    ub_tusb_usage(&u);
    // hubs and devices: the build's limits, for the page's counts (devices
    // "used" counts setups too; the page counts the plugged in ones).
    const char *nm[] = {"deviceTable", "endpoints", "channels", "setupBusy", "hubs", "devices"};
    int us[] = {u.dev_slots_used, u.ep_used, u.ch_used, u.setup_busy, u.hubs, u.dev_slots_used};
    int mx[] = {u.dev_slots, u.ep_max, u.ch_max, 1, u.hub_max, u.dev_max};
    int c = 0;
    for (; c < 6 && c < n; c++) {
        name[c] = nm[c];
        used[c] = us[c];
        max[c] = mx[c];
    }
    return c;
}
#endif

#define NVS_NODE "ubridge" // node key, peer, last shared device
#define NVS_CFG UBWEB_NVS  // settings (Wi-Fi, name, page password, first pairing)

// ---- logging ----

static void log_sink(int level, const char *msg)
{
    switch (level) {
    case UB_LOG_ERROR: ESP_LOGE(TAG, "%s", msg); break;
    case UB_LOG_WARN: ESP_LOGW(TAG, "%s", msg); break;
    case UB_LOG_INFO: ESP_LOGI(TAG, "%s", msg); break;
    default: ESP_LOGD(TAG, "%s", msg); break;
    }
}

// ---- NVS store for the node ----

static int nvs_get(void *ctx, const char *key, uint8_t *buf, size_t cap, size_t *len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NODE, NVS_READONLY, &h) != ESP_OK) {
        return -1;
    }
    size_t n = cap;
    esp_err_t err = nvs_get_blob(h, key, buf, &n);
    nvs_close(h);
    if (err != ESP_OK) {
        return -1;
    }
    *len = n;
    return 0;
}

static int nvs_set(void *ctx, const char *key, const uint8_t *buf, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NODE, NVS_READWRITE, &h) != ESP_OK) {
        return -1;
    }
    esp_err_t err = nvs_set_blob(h, key, buf, len);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

static int nvs_erase(void *ctx, const char *key)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NODE, NVS_READWRITE, &h) != ESP_OK) {
        return -1;
    }
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

// A setting from NVS namespace "ubcfg", else the Kconfig default.
static void setting(const char *key, const char *def, char *out, size_t cap)
{
    nvs_handle_t h;
    size_t n = cap;
    if (nvs_open(NVS_CFG, NVS_READONLY, &h) == ESP_OK) {
        esp_err_t err = nvs_get_str(h, key, out, &n);
        nvs_close(h);
        if (err == ESP_OK && out[0]) {
            return;
        }
    }
    snprintf(out, cap, "%s", def);
}

static void set_setting(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open(NVS_CFG, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, key, val);
        nvs_commit(h);
        nvs_close(h);
    }
}

// Is the setting stored at all (even empty)?
static int has_setting(const char *key)
{
    nvs_handle_t h;
    size_t n = 0;
    int r = 0;
    if (nvs_open(NVS_CFG, NVS_READONLY, &h) == ESP_OK) {
        r = nvs_get_str(h, key, NULL, &n) == ESP_OK;
        nvs_close(h);
    }
    return r;
}

static void erase_setting(const char *key)
{
    nvs_handle_t h;
    if (nvs_open(NVS_CFG, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, key);
        nvs_commit(h);
        nvs_close(h);
    }
}

// ---- state for the light, and the button ----

static ub_node_t node;
static ub_backend_t *backend;
static int usb_ok;

// The virtual test devices from the page: how many now, kept across a
// restart only while on (NVS "test_dev" holds the count).
static int set_test_device(int count)
{
    if (backend == NULL || count < 0 || count > UB_FAKE_MAX) {
        return -1;
    }
    ub_mux_set_test(backend, count);
    nvs_handle_t h;
    if (nvs_open(NVS_CFG, NVS_READWRITE, &h) == ESP_OK) {
        if (count > 0) {
            char v[4];
            snprintf(v, sizeof(v), "%d", count);
            nvs_set_str(h, "test_dev", v);
        } else {
            nvs_erase_key(h, "test_dev");
        }
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "test devices: %d", count);
    return 0;
}

static int test_device_on(void) { return backend != NULL ? ub_mux_test_on(backend) : 0; }
static int test_plug(int i, int present) { return backend ? ub_mux_test_plug(backend, i, present) : -1; }
static int test_unplugged(void) { return backend ? ub_mux_test_unplugged(backend) : 0; }

// ---- network: Wi-Fi and the wired side together ----

static char net_mode[8] = "auto"; // NVS net_mode: auto, wired or wifi
static int eth_skipped;            // Ethernet left off after failed starts
static int eth_held_off;           // ESP32-P4: BOOT pressed at start, Ethernet left off

static void net_status(ubweb_wifi_t *w)
{
    wifi_status(w);
    eth_status(w);
    snprintf(w->net_mode, sizeof(w->net_mode), "%s", net_mode);
    if (eth_skipped) {
        snprintf(w->eth_state, sizeof(w->eth_state), "left off: crashed 3 starts in a row");
    } else if (eth_held_off) {
        snprintf(w->eth_state, sizeof(w->eth_state), "left off: BOOT pressed at start");
    }
}

// Survives the restart below (not a power cycle): tells the next start that
// the Ethernet start hung.
#define ETH_GUARD_MAGIC 0x45544847u
static RTC_NOINIT_ATTR uint32_t eth_guard_mark;

static void eth_guard(void *arg)
{
    ESP_LOGE(TAG, "Ethernet: the start hangs, restarting");
    eth_guard_mark = ETH_GUARD_MAGIC;
    esp_restart();
}

static int net_up(const ubweb_wifi_t *w) { return w->sta_connected || w->eth_up; }

static led_state_t led_state(void)
{
    ubweb_wifi_t w;
    net_status(&w);
    static ub_node_status_t st; // large for the light's small stack; only the light task calls this
    ub_node_status(&node, &st);
    if (backend == NULL || (!usb_ok && !test_device_on())) {
        return LED_ERROR;
    }
    if (w.ap_active) {
        return LED_SETUP;
    }
    if (!net_up(&w)) {
        return LED_CONNECTING;
    }
    if (st.npeers == 0) {
        return LED_UNPAIRED;
    }
    if (st.session_active) {
        return LED_ATTACHED;
    }
    // Any reverse peer not reached: red when it failed, amber while trying.
    led_state_t worst = LED_IDLE;
    for (int i = 0; i < st.npeers; i++) {
        if (st.peers[i].p.reverse && st.peers[i].idle == 0) {
            if (st.peers[i].last_err[0]) {
                return LED_ERROR;
            }
            worst = LED_CONNECTING;
        }
    }
    return worst;
}

// Setup mode: the setup network for 10 minutes, and a fresh pairing code
// that the page shows only after a login.
static void setup_mode(void)
{
    wifi_setup_window(600);
    char code[UB_CODE_DISPLAY];
    int valid;
    ub_node_pair_code(&node, code, &valid);
    ESP_LOGI(TAG, "setup mode for 10 minutes");
}

static void on_hold(int seconds)
{
    if (seconds >= 10) {
        // Someone is at the device: the page password goes back to admin,
        // and the setup network is open for 10 minutes in case its own
        // password is not at hand.
        ESP_LOGW(TAG, "button: page password back to the default (admin), setup network open for 10 minutes, "
                      "network back to Wi-Fi without an Ethernet module (from the next start)");
        erase_setting("web_pw");
        ubweb_end_sessions();
        erase_setting("eth_board");
        erase_setting("net_mode");
        wifi_setup_open(600);
    }
    setup_mode();
}

// ---- Home Assistant buttons ----

// "Show pairing code": a fresh code, which only the page shows to a logged
// in user. Refused while the page password is the default, like PairCode.
static void ha_show_code(void)
{
    if (ubweb_default_password()) {
        ESP_LOGW(TAG, "pairing code from Home Assistant refused: the page password is still the default");
        return;
    }
    char code[UB_CODE_DISPLAY];
    int valid;
    ub_node_pair_code(&node, code, &valid);
    memset(code, 0, sizeof(code));
}

static void ha_restart(void) { ubweb_restart_later(1000); }

// ---- mDNS ----

// The host name for a device name: letters, digits and '-' only (a name's
// '.' and '_' become '-'), at most 63, never ending in '-' (a DNS label may
// not). Names start with a letter or digit (ub_valid_name).
static void host_from_name(const char *name, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = name; *p && o + 1 < cap && o < 63; p++) {
        char c = *p;
        out[o++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) ? c : '-';
    }
    while (o > 0 && out[o - 1] == '-') {
        o--;
    }
    out[o] = 0;
}

// The host name mDNS answers as now: the one wanted, or with "-2", "-3" ...
// added by the library when another device on the network had it first.
static const char *mdns_host_now(void)
{
    static char h[64];
    if (mdns_hostname_get(h) != ESP_OK) {
        h[0] = 0;
    }
    return h;
}

// Is the usb-bridge node of an mDNS answer this name (its name or its host
// name)? Not ourselves.
static int other_has(const mdns_result_t *r, const char *name, const char *host)
{
    for (size_t i = 0; i < r->txt_count; i++) {
        if (strcmp(r->txt[i].key, "fp") == 0 && r->txt[i].value && strcmp(r->txt[i].value, node.id.fp) == 0) {
            return 0; // ourselves
        }
    }
    return (r->instance_name && strcasecmp(r->instance_name, name) == 0) ||
           (r->hostname && strcasecmp(r->hostname, host) == 0);
}

// Is name (its host name, or its name as a usb-bridge node) used by another
// device on the network? 1 with who set ("usb-bridge node X at
// 192.168.1.5") and suggest set to a free name (name-2, name-3, ...), 0
// when free. Asks once for usb-bridge nodes (2 s) and for the host name
// itself (1 s). The device itself does not count.
static int name_taken(const char *name, char *who, size_t cap, char *suggest, size_t scap)
{
    char host[64];
    host_from_name(name, host, sizeof(host));
    const char *mine = mdns_host_now();
    int taken = 0;
    mdns_result_t *res = NULL;
    if (mdns_query_ptr("_usb-bridge", "_tcp", 2000, 20, &res) != ESP_OK) {
        res = NULL;
    }
    for (mdns_result_t *r = res; r && !taken; r = r->next) {
        if (other_has(r, name, host)) {
            char ip[16] = "";
            if (r->addr && r->addr->addr.type == ESP_IPADDR_TYPE_V4) {
                snprintf(ip, sizeof(ip), IPSTR, IP2STR(&r->addr->addr.u_addr.ip4));
            }
            snprintf(who, cap, "usb-bridge node %s%s%s", r->instance_name ? r->instance_name : host,
                     ip[0] ? " at " : "", ip);
            taken = 1;
        }
    }
    if (!taken && strcasecmp(host, mine) != 0) {
        esp_ip4_addr_t a;
        if (mdns_query_a(host, 1000, &a) == ESP_OK) {
            snprintf(who, cap, "a device at " IPSTR " (%s.local)", IP2STR(&a), host);
            taken = 1;
        }
    }
    if (taken) {
        // The first of name-2 .. name-99 no usb-bridge node answered for.
        suggest[0] = 0;
        for (int k = 2; k < 100 && !suggest[0]; k++) {
            char c[UB_NAME_MAX + 1], ch[64];
            snprintf(c, sizeof(c), "%.*s-%d", UB_NAME_MAX - 4, name, k);
            host_from_name(c, ch, sizeof(ch));
            int used = 0;
            for (mdns_result_t *r = res; r && !used; r = r->next) {
                used = other_has(r, c, ch);
            }
            if (!used) {
                snprintf(suggest, scap, "%s", c);
            }
        }
    }
    if (res) {
        mdns_query_results_free(res);
    }
    return taken;
}

// Answers as NAME.local (or usb-bridge-xxxxxx.local on a board set up
// before names were asked for) and advertises the listener as
// _usb-bridge._tcp (TXT: name, key fingerprint, role, version) and the page
// as _https._tcp, so usb-bridge nodes ("usbbridge discover") and browsers
// find the device without its address. If another device has the host name
// the library answers as NAME-2.local (then -3, ...): the page shows that.
static void mdns_announce(ub_node_t *n, const char *fqdn)
{
    char host[64];
    snprintf(host, sizeof(host), "%s", fqdn);
    char *dot = strstr(host, ".local");
    if (dot) {
        *dot = 0;
    }
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS did not start");
        return;
    }
    mdns_hostname_set(host);
    mdns_instance_name_set(n->name);
    mdns_txt_item_t txt[] = {
        {"name", n->name},
        {"fp", n->id.fp},
        {"role", "share"},
        {"ver", esp_app_get_description()->version},
        {"web", "https"},
    };
    if (mdns_service_add(n->name, "_usb-bridge", "_tcp", UB_DEFAULT_PORT, txt, sizeof(txt) / sizeof(txt[0])) != ESP_OK) {
        ESP_LOGW(TAG, "mDNS: cannot advertise the listener");
    }
    mdns_txt_item_t wtxt[] = {{"path", "/"}};
    mdns_service_add(n->name, "_https", "_tcp", 443, wtxt, 1);
    ESP_LOGI(TAG, "mDNS: %s.local, _usb-bridge._tcp port %d", host, UB_DEFAULT_PORT);
}

// ---- firmware update check ----

// After an update the new image runs once "pending": it must show that it
// works, else the device restarts into the previous image. Works means:
// * on the network and the page answered an API call (the page polls after
//   an upload, so the update path is proven); or
// * healthy on its own: after a minute, the USB stack is up and some network
//   path (the cable or Wi-Fi, whichever) has had an address for the last
//   30 s. A cable link that dropped after the restart (seen on the P4: the
//   link came up and fell 1 s later, and stayed down through a PHY reset)
//   no longer rolls back a good build while Wi-Fi carries on;
// * without a network set, still running after a minute.
// Otherwise it goes back after 5 minutes (the Ethernet manager meanwhile
// resets the PHY again every minute).
static int pending_verify;

static void check_update(int sta_configured, int sta_up, int usb_ok)
{
    static int64_t net_since; // seconds since the start the network has been up from, 0: down
    if (!pending_verify) {
        return;
    }
    int64_t up = esp_timer_get_time() / 1000000;
    if (!sta_up) {
        net_since = 0;
    } else if (net_since == 0) {
        net_since = up > 0 ? up : 1;
    }
    const char *why = NULL;
    if (sta_up && up >= 15 && ubweb_answered()) {
        why = "the page answered";
    } else if (usb_ok && up >= 60 && net_since && up - net_since >= 30) {
        why = "USB up and a network address for 30 s";
    } else if (!sta_configured && up >= 60) {
        why = "running a minute with no network set";
    }
    if (why) {
        esp_ota_mark_app_valid_cancel_rollback();
        pending_verify = 0;
        ESP_LOGI(TAG, "new firmware works (%s): kept", why);
    } else if (up >= 300) {
        ESP_LOGE(TAG, "new firmware not confirmed in 5 minutes (no network, USB down or the page never answered): "
                      "going back to the previous one");
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

#if CONFIG_IDF_TARGET_ESP32P4
// The Wi-Fi co-processor's firmware version, read once its link is up.
static char coproc_ver[16];
#endif

#if CONFIG_ETH_USE_ESP32_EMAC
// The P4's Ethernet MAC is not reset by a restart (SW_CPU_RESET resets the
// CPU only). Left running, its receive DMA keeps writing frames and
// descriptors into the old firmware's buffers, which the new firmware has
// given to its heap: about one start in 25 then failed with a corrupt heap
// ("block must be free"), and a firmware update could roll back. So the
// driver is stopped before every restart (app_main) and the MAC is reset
// first thing at every start (a restart after a crash runs no shutdown
// handlers). Ethernet sets it up again when it starts.
#include "esp_private/periph_ctrl.h"
#include "esp_private/startup_internal.h"
#include "hal/emac_ll.h"
static void emac_quiet(void)
{
    PERIPH_RCC_ATOMIC()
    {
        emac_ll_reset_register(0);
    }
}
ESP_SYSTEM_INIT_FN(ub_emac_quiet, CORE, BIT(0), 1)
{
    emac_quiet();
    return ESP_OK;
}
#endif

#if CONFIG_UB_HEAP_BOOT_TRACE && CONFIG_HEAP_TASK_TRACKING
#include "esp_heap_task_info.h"
#endif
#if CONFIG_UB_HEAP_BOOT_TRACE && CONFIG_HEAP_USE_HOOKS
// Test only: remember internal allocations of 1 KB or more (size, caps
// asked for, task) and whether they were freed, to see what holds internal
// RAM at a low point.
#include "esp_memory_utils.h"
#define HT_N 96
typedef struct {
    void *p;
    uint32_t size, caps;
    char task[12];
} ht_rec_t;
static ht_rec_t ht_recs[HT_N];
static int ht_next;
static volatile int ht_on;
static portMUX_TYPE ht_mux = portMUX_INITIALIZER_UNLOCKED;
IRAM_ATTR void esp_heap_trace_alloc_hook(void *ptr, size_t size, uint32_t caps)
{
    if (!ht_on || !ptr || size < 1024 || !esp_ptr_internal(ptr)) {
        return;
    }
    TaskHandle_t t = xTaskGetCurrentTaskHandle();
    const char *n = t ? pcTaskGetName(t) : "isr";
    portENTER_CRITICAL_SAFE(&ht_mux);
    ht_rec_t *r = &ht_recs[ht_next++ % HT_N];
    r->p = ptr;
    r->size = size;
    r->caps = caps;
    strlcpy(r->task, n ? n : "?", sizeof(r->task));
    portEXIT_CRITICAL_SAFE(&ht_mux);
}
IRAM_ATTR void esp_heap_trace_free_hook(void *ptr)
{
    if (!ht_on || !ptr) {
        return;
    }
    portENTER_CRITICAL_SAFE(&ht_mux);
    for (int i = 0; i < HT_N; i++) {
        if (ht_recs[i].p == ptr) {
            ht_recs[i].p = NULL;
        }
    }
    portEXIT_CRITICAL_SAFE(&ht_mux);
}
static void ht_dump(void)
{
    static ht_rec_t c[HT_N];
    portENTER_CRITICAL_SAFE(&ht_mux);
    memcpy(c, ht_recs, sizeof(c));
    portEXIT_CRITICAL_SAFE(&ht_mux);
    uint32_t tot = 0;
    for (int i = 0; i < HT_N; i++) {
        if (c[i].p) {
            tot += c[i].size;
            ESP_LOGW(TAG, "heap trace: live %6u bytes caps 0x%05x task %s", (unsigned)c[i].size, (unsigned)c[i].caps,
                     c[i].task);
        }
    }
    ESP_LOGW(TAG, "heap trace: live internal blocks of 1 KB or more (last %d recorded): %u bytes", HT_N, (unsigned)tot);
}
#endif
#if CONFIG_UB_HEAP_BOOT_TRACE
// Test only: for the first 90 s, log each new low of free internal RAM, so
// the console shows what was going on when the low point came.
static void heap_trace_task(void *arg)
{
    (void)arg;
    size_t low = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    int64_t end = esp_timer_get_time() + 90LL * 1000000;
#if CONFIG_HEAP_USE_HOOKS
    // From 20 s, when start up is over: only what comes and goes after that.
    vTaskDelay(pdMS_TO_TICKS(20000));
    ht_on = 1;
    low = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
#endif
    int dumped = 0;
#if CONFIG_UB_HEAP_INTEGRITY_WATCH
    int64_t t0 = esp_timer_get_time();
    int64_t next_check = 0;
    int checks = 0;
#endif
    while (esp_timer_get_time() < end) {
#if CONFIG_UB_HEAP_INTEGRITY_WATCH
        // Test only: every heap (internal and PSRAM) checked every 20 ms; the
        // first failure says when (and the check prints where). Use light
        // poisoning with it: comprehensive checks every free byte of PSRAM.
        if (esp_timer_get_time() >= next_check) {
            checks++;
            if (!heap_caps_check_integrity_all(true)) {
                ESP_LOGE(TAG, "heap trace: INTEGRITY FAILED at %lld ms after the start (check %d)",
                         (long long)((esp_timer_get_time() - t0) / 1000), checks);
                break;
            }
            next_check = esp_timer_get_time() + 20000;
        }
#endif
        size_t f = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (f + 512 < low) {
            low = f;
            ESP_LOGW(TAG, "heap trace: internal low %u (largest block %u)", (unsigned)f,
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
#if CONFIG_HEAP_TASK_TRACKING
            if (f < 130000 && !dumped) {
                dumped = 1;
                ESP_LOGW(TAG, "heap trace: per task, at this low:");
                heap_caps_print_all_task_stat_overview(stdout);
            }
#endif
#if CONFIG_HEAP_USE_HOOKS
            static int dumps;
            if (f < 140000 && dumps < 3) {
                dumps++;
                ht_dump();
            }
#endif
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    (void)dumped;
#if CONFIG_UB_HEAP_INTEGRITY_WATCH
    ESP_LOGW(TAG, "heap trace: %d integrity checks", checks);
#endif
    ESP_LOGW(TAG, "heap trace: done, lowest %u, minimum ever %u", (unsigned)low,
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
#if CONFIG_HEAP_TASK_TRACKING
    ESP_LOGW(TAG, "heap trace: per task, at 90 s:");
    heap_caps_print_all_task_stat_overview(stdout);
#endif
    vTaskDelete(NULL);
}
#endif

#if CONFIG_UB_NET_DIAG
// Test only: where received frames are lost. The Ethernet DMA counts frames
// it dropped for want of a receive buffer (missed) and for a full receive
// FIFO (overflow), cleared when read; lwIP (with LWIP_STATS) counts drops
// and errors per layer. Logged every 10 s when anything changed.
#include "lwip/stats.h"
#if CONFIG_ETH_USE_ESP32_EMAC
#include "soc/emac_dma_struct.h"
#endif
static void net_diag_task(void *arg)
{
    (void)arg;
    uint32_t missed = 0, ovf = 0;
    // 512: the longest line (every counter at 10 digits) is under 400.
    static char last[512], line[512];
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
#if CONFIG_ETH_USE_ESP32_EMAC
        uint32_t v = EMAC_DMA.dmamissedfr.val;
        missed += v & 0xffff;
        ovf += (v >> 17) & 0x7ff;
#endif
        int o = snprintf(line, sizeof(line), "emac missed %u overflow %u", (unsigned)missed, (unsigned)ovf);
#if CONFIG_IDF_TARGET_ESP32P4
        uint32_t tw, td;
        eth_tx_counts(&tw, &td);
        o += snprintf(line + o, sizeof(line) - o, " tx waited %u dropped %u", (unsigned)tw, (unsigned)td);
#endif
#if LWIP_STATS
#if LINK_STATS
        o += snprintf(line + o, sizeof(line) - o, " | link rx %u drop %u err %u mem %u", lwip_stats.link.recv,
                      lwip_stats.link.drop, lwip_stats.link.err, lwip_stats.link.memerr);
#endif
#if IP_STATS
        o += snprintf(line + o, sizeof(line) - o, " | ip drop %u", lwip_stats.ip.drop);
#endif
#if TCP_STATS
        o += snprintf(line + o, sizeof(line) - o, " | tcp rx %u tx %u drop %u err %u mem %u proto %u opt %u",
                      lwip_stats.tcp.recv, lwip_stats.tcp.xmit, lwip_stats.tcp.drop, lwip_stats.tcp.err,
                      lwip_stats.tcp.memerr, lwip_stats.tcp.proterr, lwip_stats.tcp.opterr);
#endif
#if MEM_STATS
        o += snprintf(line + o, sizeof(line) - o, " | mem err %u", lwip_stats.mem.err);
#endif
#if SYS_STATS
        o += snprintf(line + o, sizeof(line) - o, " | mbox err %u", lwip_stats.sys.mbox.err);
#endif
#endif
        (void)o;
        if (strcmp(line, last) != 0) {
            ESP_LOGW(TAG, "net diag: %s", line);
            snprintf(last, sizeof(last), "%s", line);
        }
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_USE_TRACE_FACILITY
        // CPU per task over the last 10 s (interrupt time counts to the task
        // it interrupted): the busiest tasks and each core's idle share.
        static TaskStatus_t prev[48], cur[48];
        static UBaseType_t nprev;
        static configRUN_TIME_COUNTER_TYPE tprev;
        configRUN_TIME_COUNTER_TYPE tnow;
        UBaseType_t n = uxTaskGetSystemState(cur, 48, &tnow);
        configRUN_TIME_COUNTER_TYPE span = tnow - tprev;
        if (nprev > 0 && span > 0) {
            char cpu[256];
            int c = 0;
            for (UBaseType_t i = 0; i < n; i++) {
                for (UBaseType_t j = 0; j < nprev; j++) {
                    if (prev[j].xHandle == cur[i].xHandle) {
                        unsigned pct = (unsigned)((cur[i].ulRunTimeCounter - prev[j].ulRunTimeCounter) * 100 / span);
                        if (pct >= 2 && c < (int)sizeof(cpu) - 24) {
                            c += snprintf(cpu + c, sizeof(cpu) - c, " %s %u%%", cur[i].pcTaskName, pct);
                        }
                    }
                }
            }
            ESP_LOGW(TAG, "cpu diag:%s", c ? cpu : " all below 2%");
        }
        memcpy(prev, cur, sizeof(cur));
        nprev = n;
        tprev = tnow;
#endif
    }
}
#endif

// ---- main ----

void app_main(void)
{
#if CONFIG_UB_NET_DIAG
    xTaskCreate(net_diag_task, "netdiag", 4096, NULL, 3, NULL);
#endif
#if CONFIG_ETH_USE_ESP32_EMAC
    // Before a restart the driver is stopped (its DMA stops), not the MAC
    // reset: the EMAC's receive task can still be running on the other core,
    // and a reset under it was a store fault (seen once in 22 updates, and
    // the "crash" reset reasons after some updates). The reset at the start
    // (above) still covers a restart after a crash.
    esp_register_shutdown_handler(eth_stop_for_restart);
#endif
#if CONFIG_UB_HEAP_BOOT_TRACE
    xTaskCreate(heap_trace_task, "heaptrace", 3072, NULL, 20, NULL);
#endif
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ub_log_set_sink(log_sink);
#if CONFIG_UB_DEBUG_LOG
    ub_log_set_level(UB_LOG_DEBUG);
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
#endif
    // One eventfd per device session (the default 5 refused a 6th attached
    // device with status 5), and a little spare.
    esp_vfs_eventfd_config_t efd = ESP_VFS_EVENTD_CONFIG_DEFAULT();
    efd.max_fds = UB_MAX_SERVING + 2;
    ESP_ERROR_CHECK(esp_vfs_eventfd_register(&efd));

    // A start from power loss or a dip: say what may have caused it.
    esp_reset_reason_t start_why = esp_reset_reason();
    if (start_why == ESP_RST_BROWNOUT) {
        ESP_LOGW(TAG, "started after a power dip (brownout): a USB device may have drawn too much power; "
                      "use a powered hub or dock for docks, drives and hubs");
    } else if (start_why == ESP_RST_POWERON) {
        ESP_LOGW(TAG, "started from power on (or the RST button): if nobody unplugged or reset the board, its power "
                      "dropped out, possibly a USB device drawing too much (use a powered hub or dock)");
    }

    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t ost;
    if (run && esp_ota_get_state_partition(run, &ost) == ESP_OK && ost == ESP_OTA_IMG_PENDING_VERIFY) {
        pending_verify = 1;
        ESP_LOGW(TAG, "running new firmware from %s: checking it works", run->label);
    }
    ESP_LOGI(TAG, "firmware %s", esp_app_get_description()->version);

    char name[UB_NAME_MAX + 1];
    setting("name", CONFIG_UB_NODE_NAME, name, sizeof(name));
    // The chip's base MAC: the Wi-Fi station MAC on the S3; the P4 has no
    // radio of its own (its Wi-Fi is an ESP32-C6 on the board).
    uint8_t smac[6];
    esp_base_mac_addr_get(smac);
    // mDNS host name, NVS "mdns": a host name kept from before names were
    // asked for, or "=" for "follow the name" (set with every chosen name).
    // Missing on a board in use (password changed) means it was upgraded:
    // it keeps usb-bridge-xxxxxx.local, which peers and bookmarks know, even
    // with a stored name, until it is renamed. A new board follows its name.
    // Decided once, at the first start of firmware with names (NVS
    // "names_v"): a board set up later by its user is not "upgraded".
    static char mdns_name[72];
    char host[64];
    setting("mdns", "", host, sizeof(host));
    char nv[4];
    setting("names_v", "", nv, sizeof(nv));
    int upgraded = !nv[0] && !ubweb_default_password();
    if (!nv[0]) {
        set_setting("names_v", "1");
    }
    if (upgraded && !has_setting("mdns")) {
        snprintf(host, sizeof(host), "usb-bridge-%02x%02x%02x", smac[3], smac[4], smac[5]);
        set_setting("mdns", host);
        ESP_LOGI(TAG, "kept the mDNS name this board had: %s.local", host);
    }
    if (!name[0] || !ub_valid_name(name)) {
        if (upgraded) {
            // A board already in use, from before names were asked for:
            // keep the name it always had (peers know it by it).
            snprintf(name, sizeof(name), "esp-%02x%02x%02x", smac[3], smac[4], smac[5]);
            set_setting("name", name);
            ESP_LOGI(TAG, "kept the name this board had: %s", name);
        } else {
            // New: the page asks for a name at the first login (with the
            // password), and mDNS adds "-2" if another device has this one.
            snprintf(name, sizeof(name), "%s", UBWEB_DEFAULT_NAME);
        }
    }
    if (!host[0] || strcmp(host, "=") == 0) {
        host_from_name(name, host, sizeof(host));
    }
    snprintf(mdns_name, sizeof(mdns_name), "%s.local", host);

    // The USB port, plus the virtual test device (a loopback serial port on
    // its own bus 9, no USB host channels), which is off unless turned on.
    // A port that can run at high speed (P4) runs at full speed unless set
    // to high (Settings, USB speed): see ub_usbhost.h.
    char usb_speed[8];
#if CONFIG_UB_USB_MIXED_DEFAULT
    setting("usb_speed", "mixed", usb_speed, sizeof(usb_speed));
#elif CONFIG_UB_USB_HIGH_SPEED_DEFAULT
    setting("usb_speed", "high", usb_speed, sizeof(usb_speed));
#else
    setting("usb_speed", "full", usb_speed, sizeof(usb_speed));
#endif
    int mixed_ok = 0;
#if CONFIG_UB_USB_TINYUSB
    mixed_ok = 1;
#endif
    if (strcmp(usb_speed, "high") != 0 && !(mixed_ok && strcmp(usb_speed, "mixed") == 0)) {
        snprintf(usb_speed, sizeof(usb_speed), "full");
    }
    ub_backend_t *usb = NULL;
    int tusb = 0;
#if CONFIG_UB_USB_TINYUSB
    // Mixed: TinyUSB's host stack, the hub at high speed with splits for
    // full and low speed devices behind it.
    if (strcmp(usb_speed, "mixed") == 0) {
        usb = ub_tusb_start();
        tusb = usb != NULL;
#if CONFIG_IDF_TARGET_ESP32P4
        ub_tusb_set_net_pressure(eth_tx_counts);
#endif
        if (usb == NULL) {
            ESP_LOGE(TAG, "TinyUSB did not start: falling back to the ESP-IDF USB host at full speed");
            snprintf(usb_speed, sizeof(usb_speed), "full");
        }
    }
#endif
    if (usb == NULL) {
        usb = ub_usbhost_start(strcmp(usb_speed, "high") == 0);
    }
    if (usb == NULL) {
        ESP_LOGE(TAG, "no USB host: only the test device can be shared");
    }
    usb_ok = usb != NULL;
    backend = ub_mux_new(usb, 9);
    const char *note = NULL;
    int (*lost)(void) = usb && !tusb ? ub_usbhost_lost_devices : NULL;
    if (backend == NULL) {
        ESP_LOGE(TAG, "no device backend");
    } else {
        char td[4];
        setting("test_dev", "", td, sizeof(td));
        int ntd = atoi(td);
        if (ntd > 0 && ntd <= UB_FAKE_MAX) {
            ub_mux_set_test(backend, ntd);
            ESP_LOGW(TAG, "test devices on: %d virtual loopback serial ports", ntd);
        }
    }

    ub_store_t store = {nvs_get, nvs_set, nvs_erase, NULL};
    if (ub_node_init(&node, name, store, backend) != 0) {
        ESP_LOGE(TAG, "node start failed");
        return;
    }

    char ssid[33], pass[65];
    setting("wifi_ssid", CONFIG_UB_WIFI_SSID, ssid, sizeof(ssid));
    setting("wifi_pass", CONFIG_UB_WIFI_PASSWORD, pass, sizeof(pass));
    // The setup network's WPA2 password: derived from the node key, so it
    // stays the same across restarts and updates.
    static char setup_pass[16];
    if (ub_identity_secret(&node.id, "usb-bridge setup network v1", setup_pass, 3) != 0) {
        setup_pass[0] = 0; // open, rather than no way in
        ESP_LOGE(TAG, "SETUP NETWORK PASSWORD COULD NOT BE DERIVED FROM THE NODE KEY: the setup network will be OPEN "
                      "(no password) whenever it comes up. This should never happen.");
    }
    // Network: Auto (cable when it is in, Wi-Fi as well), Wired or Wi-Fi.
    // The wired side runs only with an Ethernet module chosen; Wired falls
    // back to Wi-Fi when no W5500 answers, so the device stays reachable.
    char eth_board[24], eth_pins[48];
    setting("net_mode", "auto", net_mode, sizeof(net_mode));
    setting("eth_board", eth_default_board(), eth_board, sizeof(eth_board));
    setting("eth_pins", "", eth_pins, sizeof(eth_pins));
    if (strcmp(net_mode, "auto") != 0 && strcmp(net_mode, "wired") != 0 && strcmp(net_mode, "wifi") != 0) {
        snprintf(net_mode, sizeof(net_mode), "auto");
    }
    indicator_start(CONFIG_UB_LED_GPIO, CONFIG_UB_BUTTON_GPIO, led_state, on_hold);
    int eth_wanted = strcmp(net_mode, "wifi") != 0 && strcmp(eth_board, "none") != 0;
#if CONFIG_IDF_TARGET_ESP32P4
    // GPIO 35 is the BOOT button and also the Ethernet's RMII TXD1: while
    // the built in Ethernet runs it is not a button. So before Ethernet
    // starts, BOOT gets a 3 second window: pressed in it, Ethernet stays off
    // for this start and the button works as usual (held 3 s: setup mode;
    // 10 s: page password back to admin, setup network open). BOOT held
    // through a reset enters the ROM's download mode instead (a strapping
    // pin), so it has to be pressed just after RST is released.
    if (CONFIG_UB_BUTTON_GPIO == 35 && eth_wanted) {
        ESP_LOGI(TAG, "BOOT button: press and hold it now (3 s) to keep Ethernet off for this start and use the button");
        int pressed = 0;
        for (int i = 0; i < 300 && !pressed; i++) {
            pressed = indicator_button_down();
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (pressed) {
            ESP_LOGW(TAG, "BOOT pressed: Ethernet stays off for this start; hold 3 s for setup mode, 10 s to reset "
                          "the page password");
            eth_wanted = 0;
            eth_held_off = 1;
        } else {
            indicator_button_off();
            ESP_LOGI(TAG, "BOOT not pressed: starting Ethernet (the button is off while its pin carries Ethernet data)");
        }
    }
#endif
    esp_err_t nerr = esp_netif_init();
    nerr = nerr == ESP_OK ? esp_event_loop_create_default() : nerr;
    ESP_ERROR_CHECK(nerr);
    int eth_ok = 0;
    if (eth_wanted) {
        // Three starts in a row that crashed (or hung) within a minute of
        // starting Ethernet leave it off for this start, so a bad module or
        // wrong pins cannot lock out a board without a serial cable. Only
        // crashes count: a power cycle or a normal restart tries again.
        // eth_tries holds the starts with Ethernet that have not yet run a
        // minute.
        char tries[12];
        setting("eth_tries", "0", tries, sizeof(tries));
        esp_reset_reason_t rr = esp_reset_reason();
        int crashed = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT ||
                      rr == ESP_RST_BROWNOUT || (rr == ESP_RST_SW && eth_guard_mark == ETH_GUARD_MAGIC);
        eth_guard_mark = 0;
        int n = crashed ? atoi(tries) : 0;
        if (n >= 3) {
            ESP_LOGE(TAG, "Ethernet: the last %d starts with it crashed: left off this time", n);
            eth_skipped = 1;
        } else {
            snprintf(tries, sizeof(tries), "%d", n + 1);
            set_setting("eth_tries", tries);
            // A hang counts too: restart if the start takes over 15 s.
            esp_timer_handle_t guard = NULL;
            esp_timer_create_args_t ga = {.callback = eth_guard, .name = "ethguard"};
            if (esp_timer_create(&ga, &guard) == ESP_OK) {
                esp_timer_start_once(guard, 15 * 1000000ULL);
            }
            eth_ok = eth_start(eth_board, eth_pins, name) == 0;
            if (guard) {
                esp_timer_stop(guard);
                esp_timer_delete(guard);
            }
        }
    }
    int use_sta = !(strcmp(net_mode, "wired") == 0 && eth_ok);
    wifi_init(name, ssid, pass, setup_pass, use_sta);
    memset(pass, 0, sizeof(pass));

    static char usb_speed_s[8];
    snprintf(usb_speed_s, sizeof(usb_speed_s), "%s", usb_speed);
    ubweb_config_t wc = {.node = &node, .device_note = note, .wifi_status = net_status, .setup_mode = setup_mode,
                          .lost_devices = lost, .setup_password = wifi_setup_password, .mdns_name = mdns_name,
                          .mdns_host_now = mdns_host_now, .name_taken = name_taken,
                          .set_test_device = set_test_device, .test_device_on = test_device_on,
                          .test_plug = test_plug, .test_unplugged = test_unplugged,
                          .eth_board_label = eth_board_label, .eth_check_pins = eth_check_pins,
                          .eth_board_id = eth_board_id, .eth_custom_supported = eth_custom_supported,
                          .eth_default_board = eth_default_board(), .target = CONFIG_IDF_TARGET,
                          .usb_channels = ub_usbhost_channels(),
#if CONFIG_IDF_TARGET_ESP32P4
                          .usb_speed = usb_speed_s, .usb_tt_refused = tusb ? NULL : ub_usbhost_tt_refused,
                          .usb_mixed = mixed_ok,
#if CONFIG_UB_USB_TINYUSB
                          .usb_hubs = tusb ? web_hubs : NULL,
                          .usb_port_retry = tusb ? ub_tusb_port_retry : NULL,
                          .usb_pools = tusb ? web_pools : NULL,
#endif
                          .coproc_version = coproc_ver, .coproc_ota_begin = coproc_ota_begin,
                          .coproc_ota_write = coproc_ota_write, .coproc_ota_end = coproc_ota_end,
                          .coproc_chip = 0x0D, // ESP32-C6
#endif
                          .mqtt_status = ha_mqtt_status, .mqtt_changed = ha_mqtt_reload};
    if (ubweb_start(&wc) != 0) {
        ESP_LOGE(TAG, "the web page did not start");
    }
    ha_cfg_t hc = {.node = &node, .net_status = net_status, .show_code = ha_show_code, .restart = ha_restart};
    ha_mqtt_start(&hc);
    mdns_announce(&node, mdns_name);
    // The clock, for checking the web page's own certificate dates.
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    sntp.wait_for_sync = false;
    esp_netif_sntp_init(&sntp);
    ub_node_listen(&node, UB_DEFAULT_PORT);

    // Up to 30 s for a network (Wi-Fi or the cable), else the setup network
    // comes up as well.
    if ((use_sta && ssid[0]) || eth_ok) {
        ubweb_wifi_t w0;
        for (int i = 0; i < 300; i++) {
            net_status(&w0);
            if (net_up(&w0)) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (!net_up(&w0)) {
            ESP_LOGW(TAG, "no network yet (%s): setup network on as well", use_sta && ssid[0] ? ssid : "cable");
            wifi_ap_start(0);
        }
    }

    int first_pair_done = 0;
    for (int t = 0;; t++) {
        ubweb_wifi_t w;
        net_status(&w);
        // Auto: Wi-Fi steps aside while the cable has an address (else
        // traffic to the local network would still go out over Wi-Fi), and
        // joins again when the cable goes.
        wifi_note_wired(w.eth_up, strcmp(net_mode, "auto") == 0);
        wifi_tick();
        eth_tick();
        ub_node_tick(&node);
        ubweb_tick();
        ha_mqtt_tick();
        // A network is needed to keep new firmware when Wi-Fi is set up or a
        // cable is in.
        check_update(w.sta_configured || (eth_ok && w.eth_link), net_up(&w), usb != NULL);
#if CONFIG_IDF_TARGET_ESP32P4
        if (t >= 10 && t % 10 == 0 && (!coproc_ver[0] || strcmp(coproc_ver, "unknown") == 0) && t <= 120) {
            coproc_version(coproc_ver, sizeof(coproc_ver));
            ESP_LOGI(TAG, "Wi-Fi co-processor firmware (esp_hosted): %s", coproc_ver);
        }
#endif
        if (t == 60 && !eth_skipped) {
            erase_setting("eth_tries"); // ran a minute: Ethernet (if on) is fine
        }
        // No network at all for 2 minutes while running (Wi-Fi lost, cable
        // out, or wired only without a cable): the setup network comes up,
        // WPA2 with its derived password as always, so the device stays
        // reachable. It goes again once a network is back and nobody is on
        // it (wifi_tick).
        static int down_s;
        down_s = net_up(&w) ? 0 : down_s + 1;
        if (down_s == 120 && !w.ap_active) {
            ESP_LOGW(TAG, "no network for 2 minutes: setup network on");
            wifi_ap_start(0);
        }

        // First pairing from NVS or menuconfig (before the page existed;
        // still handy for scripted installs).
        if (!first_pair_done && net_up(&w)) {
            first_pair_done = 1;
            char addr[128], code[32];
            setting("pair_addr", CONFIG_UB_PAIR_ADDR, addr, sizeof(addr));
            setting("pair_code", CONFIG_UB_PAIR_CODE, code, sizeof(code));
            for (int attempt = 0; node.npeers == 0 && addr[0] && code[0] && attempt < 5; attempt++) {
                char e[200];
                if (ub_node_pair(&node, addr, code, 1, e, sizeof(e), NULL) == 0) {
                    break;
                }
                ESP_LOGW(TAG, "pairing with %s failed: %s", addr, e);
                if (strstr(e, "peer:") != NULL) {
                    break; // the peer said no (wrong or expired code): retrying will not help
                }
                vTaskDelay(pdMS_TO_TICKS(5000));
            }
            if (code[0]) {
                erase_setting("pair_code"); // one use
            }
            memset(code, 0, sizeof(code));
            // Reverse connect from the first time the network is up (it
            // backs off and retries by itself after that).
            if (ub_node_start(&node) != 0) {
                ESP_LOGE(TAG, "cannot start reverse connect");
            }
        }

        if (t % 60 == 59) {
            static ub_node_status_t st;
            ub_node_status(&node, &st);
            ESP_LOGI(TAG, "%d peers, %d waiting connections, %d devices in use; Wi-Fi %s %d dBm; wired %s; free heap %u internal, %u total",
                     st.npeers, st.idle, st.session_active, w.sta_connected ? w.ip : w.sta_standby ? "standby (cable in use)" : "down", w.rssi,
                     w.eth_up ? w.eth_ip : w.eth_state,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)esp_get_free_heap_size());
            for (int i = 0; i < st.npeers; i++) {
                if (st.peers[i].last_err[0]) {
                    ESP_LOGI(TAG, "  %s: %s", st.peers[i].p.name, st.peers[i].last_err);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
