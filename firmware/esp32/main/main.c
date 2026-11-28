// usb-bridge sharing node on the ESP32-S3: Wi-Fi, node identity in NVS,
// first pairing, then reverse connect to the peer and share one device.
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_vfs_eventfd.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "ub_fake_cdc.h"
#include "ub_log.h"
#include "ub_node.h"
#include "ub_usbhost.h"

static const char *TAG = "usb-bridge";

#define NVS_NODE "ubridge" // node key, peer, last shared device
#define NVS_CFG "ubcfg"    // settings (Wi-Fi, first pairing)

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

// ---- Wi-Fi (station) ----

static EventGroupHandle_t wifi_events;
#define WIFI_UP BIT0

static void wifi_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
        xEventGroupClearBits(wifi_events, WIFI_UP);
        esp_wifi_connect(); // retries for ever; the node backs off on its own
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "Wi-Fi up, address " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(wifi_events, WIFI_UP);
    }
}

static int wifi_start(void)
{
    char ssid[33], pass[65];
    setting("wifi_ssid", CONFIG_UB_WIFI_SSID, ssid, sizeof(ssid));
    setting("wifi_pass", CONFIG_UB_WIFI_PASSWORD, pass, sizeof(pass));
    if (!ssid[0]) {
        ESP_LOGE(TAG, "no Wi-Fi network set (menuconfig: usb-bridge, or NVS ubcfg/wifi_ssid)");
        return -1;
    }
    wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_handler, NULL));
    wifi_config_t wc = {0};
    memcpy(wc.sta.ssid, ssid, strlen(ssid));
    memcpy(wc.sta.password, pass, strlen(pass));
    memset(pass, 0, sizeof(pass));
    wc.sta.threshold.authmode = wc.sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); // latency over power: serial sticks are chatty
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "connecting to Wi-Fi %s", ssid);
    xEventGroupWaitBits(wifi_events, WIFI_UP, pdFALSE, pdTRUE, portMAX_DELAY);
    return 0;
}

// ---- main ----

static ub_node_t node;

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

    char name[UB_NAME_MAX + 1];
    setting("name", CONFIG_UB_NODE_NAME, name, sizeof(name));
    if (!name[0]) {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(name, sizeof(name), "esp-%02x%02x%02x", mac[3], mac[4], mac[5]);
    }

#if CONFIG_UB_FAKE_DEVICE
    ub_backend_t *backend = ub_fake_cdc_new();
    ESP_LOGW(TAG, "sharing the fake loopback device, not the USB port");
#else
    ub_backend_t *backend = ub_usbhost_start();
#endif
    if (backend == NULL) {
        ESP_LOGE(TAG, "no device backend");
        return;
    }

    ub_store_t store = {nvs_get, nvs_set, nvs_erase, NULL};
    if (ub_node_init(&node, name, store, backend) != 0) {
        ESP_LOGE(TAG, "node start failed");
        return;
    }
    if (wifi_start() != 0) {
        return;
    }

    if (!node.have_peer) {
        char addr[128], code[32];
        setting("pair_addr", CONFIG_UB_PAIR_ADDR, addr, sizeof(addr));
        setting("pair_code", CONFIG_UB_PAIR_CODE, code, sizeof(code));
        if (!addr[0] || !code[0]) {
            ESP_LOGW(TAG, "not paired: set a peer address and pairing code (menuconfig or NVS ubcfg)");
        }
        for (int attempt = 0; addr[0] && code[0] && attempt < 5 && !node.have_peer; attempt++) {
            char e[200];
            if (ub_node_pair(&node, addr, code, 1, e, sizeof(e)) == 0) {
                erase_setting("pair_code"); // one use
                break;
            }
            ESP_LOGW(TAG, "pairing with %s failed: %s", addr, e);
            if (strstr(e, "peer:") != NULL) {
                break; // the peer said no (wrong or expired code): retrying will not help
            }
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
        memset(code, 0, sizeof(code));
    }

    if (ub_node_start(&node) != 0) {
        ESP_LOGE(TAG, "cannot start reverse connect");
        return;
    }
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        ub_node_status_t st;
        ub_node_status(&node, &st);
        ESP_LOGI(TAG, "peer %s: %d waiting connections, %s%s%s; free heap %u internal, %u total",
                 st.have_peer ? st.peer.name : "(none)", st.idle, st.session_active ? "device in use" : "device free",
                 st.last_err[0] ? ", last error: " : "", st.last_err,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)esp_get_free_heap_size());
    }
}
