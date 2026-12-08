// Wi-Fi: the station on the stored network, and the setup access point
// "usb-bridge-XXXXXX" for first setup, when the stored network cannot be
// joined, and in setup mode from the button. The setup network has a WPA2
// password derived from the node key (serial console at start, Settings on
// the page); after the 10 second BOOT hold it is open for 10 minutes.
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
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

static void retry_cb(void *arg) { esp_wifi_connect(); }

static void handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (sta_configured) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        sta_up = 0;
        ip_str[0] = 0;
        xEventGroupClearBits(events, GOT_IP);
        if (sta_configured && !sta_paused) {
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

void wifi_tick(void)
{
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
