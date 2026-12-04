// usb-bridge sharing node on the ESP32-S3: settings and node identity in
// NVS, Wi-Fi (with a setup access point), the web page, the light and
// button, pairing, then sharing one device with the one paired peer.
#include <stdio.h>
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

static led_state_t led_state(void)
{
    ubweb_wifi_t w;
    wifi_status(&w);
    ub_node_status_t st;
    ub_node_status(&node, &st);
    if (backend == NULL) {
        return LED_ERROR;
    }
    if (w.ap_active) {
        return LED_SETUP;
    }
    if (!w.sta_connected) {
        return LED_CONNECTING;
    }
    if (!st.have_peer) {
        return LED_UNPAIRED;
    }
    if (st.session_active) {
        return LED_ATTACHED;
    }
    if (st.peer.reverse && st.idle == 0) {
        return st.last_err[0] ? LED_ERROR : LED_CONNECTING;
    }
    return LED_IDLE;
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
        ESP_LOGW(TAG, "button: page password back to the default (admin)");
        erase_setting("web_pw");
    }
    setup_mode();
}

// ---- firmware update check ----

// After an update the new image runs once "pending": it must show that it
// works (joins Wi-Fi, or without a network just keeps running), else the
// device restarts into the previous image.
static int pending_verify;

static void check_update(int sta_configured, int sta_up)
{
    if (!pending_verify) {
        return;
    }
    int64_t up = esp_timer_get_time() / 1000000;
    if ((sta_up && up >= 15) || (!sta_configured && up >= 60)) {
        esp_ota_mark_app_valid_cancel_rollback();
        pending_verify = 0;
        ESP_LOGI(TAG, "new firmware works: kept");
    } else if (up >= 180) {
        ESP_LOGE(TAG, "new firmware did not get on the network: going back to the previous one");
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

#if CONFIG_UB_FAKE_DEVICE
    backend = ub_fake_cdc_new();
    const char *note = "Test build: this shares a fake loopback serial device, not the USB port.";
    int (*lost)(void) = NULL;
    ESP_LOGW(TAG, "sharing the fake loopback device, not the USB port");
#else
    backend = ub_usbhost_start();
    const char *note = NULL;
    int (*lost)(void) = ub_usbhost_lost_devices;
#endif
    if (backend == NULL) {
        ESP_LOGE(TAG, "no device backend");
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
    wifi_init(name, ssid, pass);
    memset(pass, 0, sizeof(pass));

    ubweb_config_t wc = {.node = &node, .device_note = note, .wifi_status = wifi_status, .setup_mode = setup_mode,
                          .lost_devices = lost};
    ubweb_start(&wc);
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
        check_update(w.sta_configured, w.sta_connected);

        // First pairing from NVS or menuconfig (before the page existed;
        // still handy for scripted installs).
        if (!first_pair_done && w.sta_connected) {
            first_pair_done = 1;
            char addr[128], code[32];
            setting("pair_addr", CONFIG_UB_PAIR_ADDR, addr, sizeof(addr));
            setting("pair_code", CONFIG_UB_PAIR_CODE, code, sizeof(code));
            for (int attempt = 0; !node.have_peer && addr[0] && code[0] && attempt < 5; attempt++) {
                char e[200];
                if (ub_node_pair(&node, addr, code, 1, e, sizeof(e)) == 0) {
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
            ub_node_status_t st;
            ub_node_status(&node, &st);
            ESP_LOGI(TAG, "peer %s: %d waiting connections, %s%s%s; Wi-Fi %s %d dBm; free heap %u internal, %u total",
                     st.have_peer ? st.peer.name : "(none)", st.idle, st.session_active ? "device in use" : "device free",
                     st.last_err[0] ? ", last error: " : "", st.last_err, w.sta_connected ? w.ip : "down", w.rssi,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)esp_get_free_heap_size());
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
