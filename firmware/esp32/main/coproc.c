// The Wi-Fi co-processor of the ESP32-P4 board (an ESP32-C6 on SDIO,
// esp_hosted): its firmware version, and a firmware update sent through
// esp_hosted's OTA calls (begin, write in pieces, end, activate). The C6
// writes the image into its other slot, so a failed transfer leaves the
// running firmware alone. Nothing here on the ESP32-S3.
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32P4
#include "esp_hosted.h"
#include "esp_log.h"

static const char *TAG = "usb-bridge";

#define PIECE 1500 // as esp_hosted's own examples send it
static size_t sent;

static int version(uint32_t *ma, uint32_t *mi, uint32_t *pa)
{
    esp_hosted_coprocessor_fwver_t v = {0};
    if (esp_hosted_get_coprocessor_fwversion(&v) != ESP_OK) {
        return -1;
    }
    *ma = v.major1;
    *mi = v.minor1;
    *pa = v.patch1;
    return 0;
}

void coproc_version(char *out, size_t cap)
{
    uint32_t ma, mi, pa;
    if (version(&ma, &mi, &pa) != 0) {
        snprintf(out, cap, "unknown");
    } else {
        snprintf(out, cap, "%lu.%lu.%lu", (unsigned long)ma, (unsigned long)mi, (unsigned long)pa);
    }
}

int coproc_ota_begin(size_t total)
{
    sent = 0;
    esp_err_t e = esp_hosted_slave_ota_begin();
    ESP_LOGI(TAG, "Wi-Fi co-processor update: %u bytes, begin: %s", (unsigned)total, esp_err_to_name(e));
    return e == ESP_OK ? 0 : -1;
}

int coproc_ota_write(const uint8_t *buf, size_t len)
{
    while (len > 0) {
        size_t n = len < PIECE ? len : PIECE;
        esp_err_t e = esp_hosted_slave_ota_write((uint8_t *)buf, (uint32_t)n);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "Wi-Fi co-processor update: write at %u failed: %s", (unsigned)sent, esp_err_to_name(e));
            return -1;
        }
        buf += n;
        len -= n;
        sent += n;
    }
    return 0;
}

int coproc_ota_end(void)
{
    esp_err_t e = esp_hosted_slave_ota_end();
    ESP_LOGI(TAG, "Wi-Fi co-processor update: %u bytes sent, end: %s", (unsigned)sent, esp_err_to_name(e));
    if (e != ESP_OK) {
        return -1;
    }
    // Firmware 2.6 and later wait for an explicit switch; older ones
    // switch at the end by themselves.
    uint32_t ma = 0, mi = 0, pa = 0;
    if (version(&ma, &mi, &pa) == 0 && (ma > 2 || (ma == 2 && mi > 5))) {
        e = esp_hosted_slave_ota_activate();
        ESP_LOGI(TAG, "Wi-Fi co-processor update: activate: %s", esp_err_to_name(e));
        if (e != ESP_OK) {
            return -1;
        }
    }
    return 0;
}
#endif
