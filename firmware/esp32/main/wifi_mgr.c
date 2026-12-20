// Wi-Fi: the station on the stored network, and the setup access point
// "usb-bridge-XXXXXX" for first setup, when the stored network cannot be
// joined, and in setup mode from the button. The setup network has a WPA2
// password derived from the node key (serial console at start, Settings on
// the page); after the 10 second BOOT hold it is open for 10 minutes.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_netif_net_stack.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/etharp.h"
#include "ping/ping_sock.h"
#include "soc/soc_caps.h"

static const char *TAG = "usb-bridge";

static esp_netif_t *sta_if, *ap_if;
static EventGroupHandle_t events;
#define GOT_IP BIT0

static char sta_ssid[33];
static int sta_configured;
static volatile int sta_up;
static volatile int wired_up; // the wired network has an address (eth_mgr.c)
static volatile int sta_paused; // Auto with the cable up: the station stays off its network
static char ip_str[16];
static char ap_ssid[33];
static char ap_pass[64];
static volatile int ap_on, ap_is_open;
static int64_t ap_until, window_until, open_until;
static esp_timer_handle_t retry_timer;
static int fails;

// Joined but no address. A join can succeed while DHCP never answers (seen
// on one node of a mesh); there is no disconnect then, so nothing would ever
// join again. After NOADDR_S the station leaves; the next join prefers
// another access point of the same network, avoiding that one for
// AVOID_S (it is used still when it is the only one heard).
#define NOADDR_S 20
#define AVOID_S 600
static volatile int assoc;          // joined (associated), address or not
static int64_t assoc_at;
static uint8_t last_bssid[6];
static int last_chan;
static int noaddr_count;            // times the watchdog left for want of an address
static volatile int noaddr_retrying; // the last join gave no address, retrying
#define AVOID_N 4 // access points remembered as giving no address
static struct {
    uint8_t bssid[6];
    int64_t until;
} avoid[AVOID_N];
static int bssid_locked;            // the station config names one access point

// Joined with an address, but the router cannot be reached: seen on an
// access point of a home network after a roam (it gave an address, then
// passed nothing either way). There is no disconnect then either, so the
// board would stay cut off. Every GW_CHECK_S the gateway is pinged; a round
// counts as dead only when no reply came AND the gateway's ARP entry is not
// resolved (a router that ignores ping still answers ARP). After GW_DEAD_N
// dead rounds in a row the station leaves that access point and avoids it,
// as for one that gives no address.
#define GW_CHECK_S 30
#define GW_DEAD_N 4
static esp_ping_handle_t gw_ping;
static volatile int gw_round_done, gw_replies;
static int gw_round_busy, gw_dead;
static int64_t gw_next;
// Joins run from the main loop (wifi_tick): the retry timer only asks.
static volatile int join_wanted, scan_for_join, scan_done;
#if CONFIG_UB_WIFI_TEST_IGNORE_IP_TIMES > 0
static int test_ignored;
#endif
// Wi-Fi started: before that the status asks the driver nothing (on the
// ESP32-P4 each call would go to a co-processor whose link is not up yet).
static volatile int started;
static const int backoff_s[] = {1, 2, 4, 8, 15, 30};

static int64_t now_s(void) { return esp_timer_get_time() / 1000000; }

#if !SOC_WIFI_SUPPORTED
// Wi-Fi on a co-processor (ESP32-P4 board): every driver query is an RPC
// over SDIO. The status is asked for ten times a second (the light) and by
// the page and MQTT, and esp_hosted 2.13.1 can crash on a query answered
// under load (a "success" with no record: hosted_memcpy from NULL). So the
// signal, channel, power save and setup network clients are read from the
// main loop only, every few seconds, and the status uses those.
#define RADIO_CACHE 1
static volatile int c_rssi, c_channel, c_ps, c_clients;
static int64_t c_at;
#else
#define RADIO_CACHE 0
#endif

static int ap_clients_now(void)
{
    wifi_sta_list_t l;
    if (!ap_on || esp_wifi_ap_get_sta_list(&l) != ESP_OK) {
        return 0;
    }
    return l.num;
}

static int ap_clients(void)
{
#if RADIO_CACHE
    return ap_on ? c_clients : 0;
#else
    return ap_clients_now();
#endif
}

static void retry_cb(void *arg) { join_wanted = 1; }

static void handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (sta_configured) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *c = data;
        memcpy(last_bssid, c->bssid, 6);
        last_chan = c->channel;
        assoc_at = now_s();
        assoc = 1;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        if (scan_for_join) {
            scan_done = 1;
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        assoc = 0;
        sta_up = 0;
        ip_str[0] = 0;
        xEventGroupClearBits(events, GOT_IP);
        if (sta_configured && !sta_paused) {
            wifi_event_sta_disconnected_t *d = data;
            if (fails == 0 || fails % 10 == 9) {
                ESP_LOGI(TAG, "Wi-Fi %s: not joined (reason %d), trying again", sta_ssid, d ? d->reason : 0);
            }
            // Trying to join scans every channel, which upsets phones on the
            // setup access point: slow down while someone uses it.
            int nb = (int)(sizeof(backoff_s) / sizeof(backoff_s[0]));
            int wait = ap_clients() > 0 ? 30 : backoff_s[fails < nb ? fails : nb - 1];
            fails++;
            esp_timer_stop(retry_timer);
            esp_timer_start_once(retry_timer, (uint64_t)wait * 1000000);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
#if CONFIG_UB_WIFI_TEST_IGNORE_IP_TIMES > 0
        if (test_ignored < CONFIG_UB_WIFI_TEST_IGNORE_IP_TIMES) {
            test_ignored++;
            ESP_LOGW(TAG, "Wi-Fi test: ignoring address %d of %d", test_ignored, CONFIG_UB_WIFI_TEST_IGNORE_IP_TIMES);
            return;
        }
#endif
        noaddr_retrying = 0;
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&e->ip_info.ip));
        ESP_LOGI(TAG, "Wi-Fi up, address %s", ip_str);
        esp_wifi_set_ps(WIFI_PS_NONE); // again after every join: modem sleep adds tens of ms per round trip
        fails = 0;
        sta_up = 1;
        xEventGroupSetBits(events, GOT_IP);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "setup network: a device joined");
    }
}

void wifi_note_wired(int up, int step_aside)
{
    int was = wired_up;
    wired_up = up;
    int want_paused = up && step_aside && sta_configured;
    if (want_paused && !sta_paused) {
        sta_paused = 1;
        esp_timer_stop(retry_timer);
        ESP_LOGI(TAG, "cable up: Wi-Fi leaves %s until the cable goes", sta_ssid);
        esp_wifi_disconnect();
    } else if (!want_paused && sta_paused) {
        sta_paused = 0;
        fails = 0;
        ESP_LOGI(TAG, "%s: joining Wi-Fi %s again", was && !up ? "cable gone" : "Wi-Fi back on", sta_ssid);
        esp_wifi_connect();
    }
}

void wifi_init(const char *hostname, const char *ssid, const char *pass, const char *setup_pass, int use_sta)
{
    snprintf(ap_pass, sizeof(ap_pass), "%s", setup_pass ? setup_pass : "");
    events = xEventGroupCreate();
    // esp_netif_init and the default event loop: done in main (Ethernet may
    // start first).
    sta_if = esp_netif_create_default_wifi_sta();
    ap_if = esp_netif_create_default_wifi_ap();
    esp_netif_set_hostname(sta_if, hostname);
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&ic));
    // Settings live in our own NVS namespace; keep the driver's copy in RAM.
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, handler, NULL));
    // (WIFI_EVENT_STA_CONNECTED and _SCAN_DONE come with ESP_EVENT_ANY_ID above.)
    esp_timer_create_args_t ta = {.callback = retry_cb, .name = "wifiretry"};
    ESP_ERROR_CHECK(esp_timer_create(&ta, &retry_timer));

    uint8_t mac[6];
#if SOC_WIFI_SUPPORTED
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
#else
    // Wi-Fi from a co-processor (ESP32-P4 with an ESP32-C6): name the setup
    // network after this chip's own MAC, like the node name.
    esp_base_mac_addr_get(mac);
#endif
    snprintf(ap_ssid, sizeof(ap_ssid), "usb-bridge-%02X%02X%02X", mac[3], mac[4], mac[5]);

    sta_configured = use_sta && ssid && ssid[0];
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    if (sta_configured) {
        snprintf(sta_ssid, sizeof(sta_ssid), "%s", ssid);
        wifi_config_t wc = {0};
        memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
        memcpy(wc.sta.password, pass, strnlen(pass, sizeof(wc.sta.password)));
        wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN; // strongest access point of the network
        wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
        memset(&wc, 0, sizeof(wc));
    }
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); // latency over power: serial sticks are chatty
    ESP_ERROR_CHECK(esp_wifi_start());
    started = 1;
    if (sta_configured) {
        ESP_LOGI(TAG, "connecting to Wi-Fi %s", ssid);
    } else if (!use_sta) {
        ESP_LOGI(TAG, "Network: wired, Wi-Fi only for the setup network");
    } else {
        ESP_LOGW(TAG, "no Wi-Fi network set up: open the setup network %s", ap_ssid);
        wifi_ap_start(0);
    }
}

int wifi_wait_ip(int ms)
{
    return (xEventGroupWaitBits(events, GOT_IP, pdFALSE, pdTRUE, pdMS_TO_TICKS(ms)) & GOT_IP) != 0;
}

void wifi_ap_start(int min_seconds)
{
    int64_t until = now_s() + min_seconds;
    if (until > ap_until) {
        ap_until = until;
    }
    int want_open = now_s() < open_until || strlen(ap_pass) < 8;
    if (ap_on && want_open == ap_is_open) {
        return;
    }
    wifi_config_t ac = {0};
    memcpy(ac.ap.ssid, ap_ssid, strlen(ap_ssid));
    ac.ap.ssid_len = (uint8_t)strlen(ap_ssid);
    if (want_open) {
        ac.ap.authmode = WIFI_AUTH_OPEN;
    } else {
        ac.ap.authmode = WIFI_AUTH_WPA2_PSK;
        memcpy(ac.ap.password, ap_pass, strlen(ap_pass));
    }
    ac.ap.max_connection = 4;
    // One radio: the access point must share the station's channel.
#if RADIO_CACHE
    ac.ap.channel = sta_up && c_channel > 0 ? c_channel : 1;
#else
    wifi_ap_record_t ai;
    ac.ap.channel = sta_up && esp_wifi_sta_get_ap_info(&ai) == ESP_OK ? ai.primary : 1;
#endif
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_err_t e = esp_wifi_set_config(WIFI_IF_AP, &ac);
    memset(&ac, 0, sizeof(ac));
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "cannot start the setup network");
        return;
    }
    ap_on = 1;
    ap_is_open = want_open;
    ubweb_captive_dns(1);
    if (want_open && strlen(ap_pass) < 8) {
        // Only the button (the 10 second hold) opens the setup network on
        // purpose; this is the fallback for a password that could not be
        // derived, which should never happen.
        ESP_LOGE(TAG, "setup network %s on, OPEN because there is NO SETUP PASSWORD (it could not be derived): "
                      "this should never happen", ap_ssid);
    } else if (want_open) {
        ESP_LOGW(TAG, "setup network %s on, OPEN (no password) for now (BOOT held 10 s): join it and the setup page "
                      "opens, or browse to http://192.168.4.1/", ap_ssid);
    } else {
        // Printed on purpose: the serial console is how someone at the
        // device finds the setup network's password.
        ESP_LOGI(TAG, "setup network %s on, password %s: join it and the setup page opens, or browse to "
                      "http://192.168.4.1/", ap_ssid, ap_pass);
    }
}

void wifi_setup_window(int seconds)
{
    window_until = now_s() + seconds;
    wifi_ap_start(seconds);
}

void wifi_setup_open(int seconds)
{
    open_until = now_s() + seconds;
    wifi_setup_window(seconds);
}

// The station config names one access point (b), or any of the network (NULL).
static void lock_bssid(const uint8_t *b)
{
    if (b == NULL && !bssid_locked) {
        return;
    }
    wifi_config_t wc;
    if (esp_wifi_get_config(WIFI_IF_STA, &wc) == ESP_OK) {
        wc.sta.bssid_set = b != NULL;
        if (b) {
            memcpy(wc.sta.bssid, b, 6);
        }
        esp_wifi_set_config(WIFI_IF_STA, &wc);
        bssid_locked = b != NULL;
    }
    memset(&wc, 0, sizeof(wc));
}

static int64_t scan_started;

static int avoided(const uint8_t *b)
{
    for (int i = 0; i < AVOID_N; i++) {
        if (now_s() < avoid[i].until && memcmp(avoid[i].bssid, b, 6) == 0) {
            return 1;
        }
    }
    return 0;
}

static int avoiding_any(void)
{
    for (int i = 0; i < AVOID_N; i++) {
        if (now_s() < avoid[i].until) {
            return 1;
        }
    }
    return 0;
}

// Notes an access point that gave no address (the oldest note makes room).
static void avoid_add(const uint8_t *b)
{
    int slot = -1;
    for (int i = 0; i < AVOID_N && slot < 0; i++) {
        if (memcmp(avoid[i].bssid, b, 6) == 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < AVOID_N; i++) {
            if (avoid[i].until < avoid[slot].until) {
                slot = i;
            }
        }
    }
    memcpy(avoid[slot].bssid, b, 6);
    avoid[slot].until = now_s() + AVOID_S;
}

// A join (from the main loop): while an access point is being avoided, first
// look for another one of the network.
static void join_now(void)
{
    if (!sta_configured || sta_paused) {
        return;
    }
    if (avoiding_any()) {
        wifi_scan_config_t sc = {.ssid = (uint8_t *)sta_ssid, .show_hidden = false};
        scan_for_join = 1;
        scan_done = 0;
        scan_started = now_s();
        if (esp_wifi_scan_start(&sc, false) == ESP_OK) {
            return; // scan_pick goes on
        }
        scan_for_join = 0;
    }
    lock_bssid(NULL);
    esp_wifi_connect();
}

// The scan for a join is done: the strongest access point of the network
// not avoided, or any of them if only avoided ones are heard.
static void scan_pick(int timed_out)
{
    scan_for_join = 0;
    scan_done = 0;
    uint16_t n = 20;
    wifi_ap_record_t *r = timed_out ? NULL : calloc(n, sizeof(*r));
    int best = -1, same = 0;
    if (r != NULL && esp_wifi_scan_get_ap_records(&n, r) == ESP_OK) {
        for (int i = 0; i < n; i++) {
            if (strcmp((const char *)r[i].ssid, sta_ssid) != 0) {
                continue;
            }
            if (avoided(r[i].bssid)) {
                same = 1;
            } else if (best < 0 || r[i].rssi > r[best].rssi) {
                best = i;
            }
        }
    }
    if (best >= 0) {
        const uint8_t *b = r[best].bssid;
        ESP_LOGI(TAG, "Wi-Fi %s: joining another access point, %02x:%02x:%02x:%02x:%02x:%02x on channel %d (%d dBm)",
                 sta_ssid, b[0], b[1], b[2], b[3], b[4], b[5], r[best].primary, r[best].rssi);
        lock_bssid(b);
    } else {
        ESP_LOGI(TAG, "Wi-Fi %s: %s: trying it again", sta_ssid,
                 same ? "only access points that gave no address are heard" : "no other access point heard");
        lock_bssid(NULL);
    }
    free(r);
    esp_wifi_connect();
}

static void gw_on_reply(esp_ping_handle_t h, void *arg) { gw_replies++; }
static void gw_on_end(esp_ping_handle_t h, void *arg) { gw_round_done = 1; }

typedef struct {
    ip4_addr_t gw;
    int resolved;
} gw_arp_t;

// On the lwIP thread: is the gateway's ARP entry resolved (stable)?
static esp_err_t gw_arp_find(void *ctx)
{
    gw_arp_t *g = ctx;
    struct netif *nif = esp_netif_get_netif_impl(sta_if);
    struct eth_addr *ea;
    const ip4_addr_t *ia;
    g->resolved = nif == NULL || etharp_find_addr(nif, &g->gw, &ea, &ia) >= 0;
    return ESP_OK;
}

// The router check (see GW_CHECK_S), from the main loop.
static void gw_tick(void)
{
    if (gw_round_busy) {
        if (!gw_round_done) {
            return;
        }
        gw_round_busy = 0;
        esp_ping_delete_session(gw_ping);
        gw_ping = NULL;
        if (!sta_up || sta_paused) {
            return;
        }
        esp_netif_ip_info_t ii;
        int alive = gw_replies > 0;
        if (!alive && esp_netif_get_ip_info(sta_if, &ii) == ESP_OK && ii.gw.addr != 0) {
            gw_arp_t g = {.resolved = 1};
            ip4_addr_set_u32(&g.gw, ii.gw.addr);
            if (esp_netif_tcpip_exec(gw_arp_find, &g) == ESP_OK) {
                alive = g.resolved;
            } else {
                alive = 1; // cannot tell: do nothing
            }
        }
#if CONFIG_UB_WIFI_TEST_GW_DEAD_ROUNDS > 0
        static int test_dead;
        if (test_dead < CONFIG_UB_WIFI_TEST_GW_DEAD_ROUNDS) {
            test_dead++;
            ESP_LOGW(TAG, "Wi-Fi test: router check %d of %d counted as unanswered", test_dead,
                     CONFIG_UB_WIFI_TEST_GW_DEAD_ROUNDS);
            alive = 0;
        }
#endif
        if (alive) {
            if (gw_dead > 0) {
                ESP_LOGI(TAG, "Wi-Fi: the router answers again");
            }
            gw_dead = 0;
            return;
        }
        gw_dead++;
        const uint8_t *b = last_bssid;
        if (gw_dead == 1) {
            ESP_LOGW(TAG, "Wi-Fi: the router does not answer through %02x:%02x:%02x:%02x:%02x:%02x (channel %d)", b[0],
                     b[1], b[2], b[3], b[4], b[5], last_chan);
        }
        if (gw_dead >= GW_DEAD_N) {
            gw_dead = 0;
            avoid_add(last_bssid);
            ESP_LOGW(TAG, "Wi-Fi: joined %s on %02x:%02x:%02x:%02x:%02x:%02x with address %s, but the router has not "
                          "answered for %d s: trying another access point",
                     sta_ssid, b[0], b[1], b[2], b[3], b[4], b[5], ip_str, GW_CHECK_S * GW_DEAD_N);
            esp_wifi_disconnect(); // the disconnect event starts the retry, which avoids this one
        }
        return;
    }
    if (!sta_up || sta_paused) {
        gw_dead = 0;
        gw_next = 0;
        return;
    }
    if (gw_next == 0) {
        gw_next = now_s() + GW_CHECK_S; // first check a while after the address
        return;
    }
    if (now_s() < gw_next) {
        return;
    }
    gw_next = now_s() + GW_CHECK_S;
    esp_netif_ip_info_t ii;
    if (esp_netif_get_ip_info(sta_if, &ii) != ESP_OK || ii.gw.addr == 0) {
        return;
    }
    esp_ping_config_t pc = ESP_PING_DEFAULT_CONFIG();
    ip_addr_set_ip4_u32(&pc.target_addr, ii.gw.addr);
    pc.count = 3;
    pc.interval_ms = 1000;
    pc.timeout_ms = 1000;
    pc.interface = esp_netif_get_netif_impl_index(sta_if);
    esp_ping_callbacks_t cb = {.on_ping_success = gw_on_reply, .on_ping_end = gw_on_end};
    gw_replies = 0;
    gw_round_done = 0;
    if (esp_ping_new_session(&pc, &cb, &gw_ping) != ESP_OK) {
        gw_ping = NULL;
        return;
    }
    if (esp_ping_start(gw_ping) != ESP_OK) {
        esp_ping_delete_session(gw_ping);
        gw_ping = NULL;
        return;
    }
    gw_round_busy = 1;
}

void wifi_tick(void)
{
    gw_tick();
    // Joined but no address after NOADDR_S: leave, and the next join avoids
    // that access point for a while.
    if (assoc && !sta_up && !sta_paused && sta_configured && now_s() - assoc_at >= NOADDR_S) {
        assoc = 0;
        noaddr_count++;
        noaddr_retrying = 1;
        avoid_add(last_bssid);
        const uint8_t *b = last_bssid;
        ESP_LOGW(TAG, "Wi-Fi: joined %s on %02x:%02x:%02x:%02x:%02x:%02x channel %d but got no address in %d s: "
                      "trying again",
                 sta_ssid, b[0], b[1], b[2], b[3], b[4], b[5], last_chan, NOADDR_S);
        esp_wifi_disconnect(); // the disconnect event starts the retry
    }
    if (join_wanted) {
        join_wanted = 0;
        join_now();
    }
    if (scan_for_join && (scan_done || now_s() - scan_started >= 10)) {
        scan_pick(!scan_done);
    }
#if RADIO_CACHE
    // The radio's figures, every 5 s (every second while the setup network
    // is on, for its clients).
    if (started && (now_s() - c_at >= 5 || (ap_on && now_s() - c_at >= 1))) {
        c_at = now_s();
        wifi_ap_record_t ai;
        if (sta_up && esp_wifi_sta_get_ap_info(&ai) == ESP_OK) {
            c_rssi = ai.rssi;
            c_channel = ai.primary;
        } else if (!sta_up) {
            c_rssi = 0;
            c_channel = 0;
        }
        wifi_ps_type_t ps = WIFI_PS_NONE;
        if (esp_wifi_get_ps(&ps) == ESP_OK) {
            c_ps = ps != WIFI_PS_NONE;
        }
        c_clients = ap_clients_now();
    }
#endif
    if (ap_on && (sta_up || wired_up) && now_s() >= ap_until && now_s() >= window_until && ap_clients() == 0) {
        ubweb_captive_dns(0);
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_set_ps(WIFI_PS_NONE);
        ap_on = 0;
        ESP_LOGI(TAG, "setup network off");
    } else if (ap_on && ap_is_open && now_s() >= open_until && strlen(ap_pass) >= 8) {
        // The open window is over: the setup network needs its password again.
        ap_on = 0;
        wifi_ap_start(0);
    }
}

const char *wifi_setup_password(void) { return ap_pass; }

void wifi_status(ubweb_wifi_t *o)
{
    memset(o, 0, sizeof(*o));
    o->sta_configured = sta_configured;
    o->sta_connected = sta_up;
    o->sta_standby = sta_paused && !sta_up;
    o->sta_fails = sta_paused ? 0 : fails;
    o->sta_no_address = noaddr_retrying && !sta_up && !sta_paused;
    o->sta_no_address_count = noaddr_count;
    if (last_chan) {
        const uint8_t *b = last_bssid;
        snprintf(o->sta_bssid, sizeof(o->sta_bssid), "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4],
                 b[5]);
        o->sta_last_channel = last_chan;
    }
    snprintf(o->sta_ssid, sizeof(o->sta_ssid), "%s", sta_ssid);
    snprintf(o->ip, sizeof(o->ip), "%s", ip_str);
    snprintf(o->ap_ssid, sizeof(o->ap_ssid), "%s", ap_ssid);
    if (!started) {
        return;
    }
#if RADIO_CACHE
    if (sta_up) {
        o->rssi = c_rssi;
        o->channel = c_channel;
    }
    o->power_save = c_ps;
#else
    wifi_ap_record_t ai;
    if (sta_up && esp_wifi_sta_get_ap_info(&ai) == ESP_OK) {
        o->rssi = ai.rssi;
        o->channel = ai.primary;
    }
    wifi_ps_type_t ps = WIFI_PS_NONE;
    esp_wifi_get_ps(&ps);
    o->power_save = ps != WIFI_PS_NONE;
#endif
    o->ap_active = ap_on;
    o->ap_open = ap_on && ap_is_open;
    snprintf(o->ap_ssid, sizeof(o->ap_ssid), "%s", ap_ssid);
    o->ap_clients = ap_clients();
    int64_t left = window_until - now_s();
    o->setup_window_s = left > 0 ? (int)left : 0;
}
