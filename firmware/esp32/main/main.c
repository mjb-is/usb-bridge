// usb-bridge sharing node on the ESP32-S3: settings and node identity in
// NVS, Wi-Fi (with a setup access point), the web page, the light and
// button, pairing, then sharing one device with the one paired peer.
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
#include "ub_usbhost.h"
#include "ubweb.h"

static const char *TAG = "usb-bridge";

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

static led_state_t led_state(void)
{
    ubweb_wifi_t w;
    wifi_status(&w);
    static ub_node_status_t st; // large for the light's small stack; only the light task calls this
    ub_node_status(&node, &st);
    if (backend == NULL || (!usb_ok && !test_device_on())) {
        return LED_ERROR;
    }
    if (w.ap_active) {
        return LED_SETUP;
    }
    if (!w.sta_connected) {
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

// Setup mode: the setup network for 10 minutes, and a pairing code that the
// page shows to devices on that network.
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
        ESP_LOGW(TAG, "button: page password back to the default (admin), setup network open for 10 minutes");
        erase_setting("web_pw");
        wifi_setup_open(600);
    }
    setup_mode();
}

// ---- mDNS ----

// Answers as usb-bridge-xxxxxx.local and advertises the listener as
// _usb-bridge._tcp (TXT: name, key fingerprint, role, version) and the page
// as _https._tcp, so usb-bridge nodes ("usbbridge discover") and browsers
// find the device without its address.
static void mdns_announce(ub_node_t *n, const char *fqdn)
{
    char host[32];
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
// works, else the device restarts into the previous image. Works means on
// the network and the page answered an API call (the page polls after an
// upload, so the update path is proven), or, without a network set, still
// running after a minute.
static int pending_verify;

static void check_update(int sta_configured, int sta_up)
{
    if (!pending_verify) {
        return;
    }
    int64_t up = esp_timer_get_time() / 1000000;
    if ((sta_up && up >= 15 && ubweb_answered()) || (!sta_configured && up >= 60)) {
        esp_ota_mark_app_valid_cancel_rollback();
        pending_verify = 0;
        ESP_LOGI(TAG, "new firmware works: kept");
    } else if (up >= 180) {
        ESP_LOGE(TAG, "new firmware not confirmed (network and page) in 3 minutes: going back to the previous one");
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

// ---- main ----

void app_main(void)
{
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
    esp_vfs_eventfd_config_t efd = ESP_VFS_EVENTD_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_vfs_eventfd_register(&efd));

    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t ost;
    if (run && esp_ota_get_state_partition(run, &ost) == ESP_OK && ost == ESP_OTA_IMG_PENDING_VERIFY) {
        pending_verify = 1;
        ESP_LOGW(TAG, "running new firmware from %s: checking it works", run->label);
    }
    ESP_LOGI(TAG, "firmware %s", esp_app_get_description()->version);

    char name[UB_NAME_MAX + 1];
    setting("name", CONFIG_UB_NODE_NAME, name, sizeof(name));
    if (!name[0] || !ub_valid_name(name)) {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(name, sizeof(name), "esp-%02x%02x%02x", mac[3], mac[4], mac[5]);
    }

    // The USB port, plus the virtual test device (a loopback serial port on
    // its own bus 9, no USB host channels), which is off unless turned on.
    ub_backend_t *usb = ub_usbhost_start();
    if (usb == NULL) {
        ESP_LOGE(TAG, "no USB host: only the test device can be shared");
    }
    usb_ok = usb != NULL;
    backend = ub_mux_new(usb, 9);
    const char *note = NULL;
    int (*lost)(void) = usb ? ub_usbhost_lost_devices : NULL;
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
    indicator_start(CONFIG_UB_LED_GPIO, CONFIG_UB_BUTTON_GPIO, led_state, on_hold);

    char ssid[33], pass[65];
    setting("wifi_ssid", CONFIG_UB_WIFI_SSID, ssid, sizeof(ssid));
    setting("wifi_pass", CONFIG_UB_WIFI_PASSWORD, pass, sizeof(pass));
    // The setup network's WPA2 password: derived from the node key, so it
    // stays the same across restarts and updates.
    static char setup_pass[16];
    if (ub_identity_secret(&node.id, "usb-bridge setup network v1", setup_pass, 3) != 0) {
        setup_pass[0] = 0; // open, rather than no way in
    }
    wifi_init(name, ssid, pass, setup_pass);
    memset(pass, 0, sizeof(pass));

    static char mdns_name[32];
    uint8_t smac[6];
    esp_read_mac(smac, ESP_MAC_WIFI_STA);
    snprintf(mdns_name, sizeof(mdns_name), "usb-bridge-%02x%02x%02x.local", smac[3], smac[4], smac[5]);

    ubweb_config_t wc = {.node = &node, .device_note = note, .wifi_status = wifi_status, .setup_mode = setup_mode,
                          .lost_devices = lost, .setup_password = wifi_setup_password, .mdns_name = mdns_name,
                          .set_test_device = set_test_device, .test_device_on = test_device_on,
                          .test_plug = test_plug, .test_unplugged = test_unplugged};
    if (ubweb_start(&wc) != 0) {
        ESP_LOGE(TAG, "the web page did not start");
    }
    mdns_announce(&node, mdns_name);
    // The clock, for checking the web page's own certificate dates.
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    sntp.wait_for_sync = false;
    esp_netif_sntp_init(&sntp);
    ub_node_listen(&node, UB_DEFAULT_PORT);

    if (ssid[0] && !wifi_wait_ip(30000)) {
        ESP_LOGW(TAG, "cannot join %s yet: setup network on as well", ssid);
        wifi_ap_start(0);
    }

    int first_pair_done = 0;
    for (int t = 0;; t++) {
        ubweb_wifi_t w;
        wifi_status(&w);
        wifi_tick();
        ub_node_tick(&node);
        ubweb_tick();
        check_update(w.sta_configured, w.sta_connected);

        // First pairing from NVS or menuconfig (before the page existed;
        // still handy for scripted installs).
        if (!first_pair_done && w.sta_connected) {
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
            ESP_LOGI(TAG, "%d peers, %d waiting connections, %d devices in use; Wi-Fi %s %d dBm; free heap %u internal, %u total",
                     st.npeers, st.idle, st.session_active, w.sta_connected ? w.ip : "down", w.rssi,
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
