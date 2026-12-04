// Captive portal DNS: while the setup access point is on, every A query
// that reaches it is answered with the access point's own address, so a
// phone that joins the network opens the setup page.
#include <string.h>

#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "ub_log.h"
#include "ubweb.h"

static volatile int dns_on;
static TaskHandle_t dns_task;

static uint32_t ap_addr(void)
{
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ip;
    if (ap == NULL || esp_netif_get_ip_info(ap, &ip) != ESP_OK) {
        return 0;
    }
    return ip.ip.addr; // network order
}

// Builds the answer in place. Returns its length, or 0 to stay silent.
static int answer(uint8_t *p, int n, int cap, uint32_t addr)
{
    if (n < 12 || (p[2] & 0x80) || ((p[4] << 8) | p[5]) != 1) {
        return 0; // not a query with one question
    }
    int q = 12;
    while (q < n && p[q] != 0) {
        if ((p[q] & 0xc0) != 0) {
            return 0;
        }
        q += p[q] + 1;
    }
    if (q + 5 > n) {
        return 0;
    }
    int qtype = (p[q + 1] << 8) | p[q + 2];
    int end = q + 5; // after the question
    p[2] = 0x84 | (p[2] & 0x01); // response, authoritative, keep RD
    p[3] = 0x80;                 // recursion available, no error
    p[6] = p[7] = 0;             // answers
    p[8] = p[9] = p[10] = p[11] = 0;
    if (qtype != 1 || end + 16 > cap) {
        return end; // no records for other types
    }
    uint8_t rr[16] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4};
    memcpy(rr + 12, &addr, 4);
    memcpy(p + end, rr, 16);
    p[7] = 1;
    return end + 16;
}

static void dns_run(void *arg)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        UB_LOGE("captive dns: cannot bind port 53");
        if (fd >= 0) {
            close(fd);
        }
        dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    struct timeval tv = {.tv_sec = 1};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t buf[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (n <= 0 || !dns_on) {
            continue;
        }
        uint32_t addr = ap_addr();
        // Only for clients of the access point (same /24 as its address).
        if (addr == 0 || (from.sin_addr.s_addr & htonl(0xffffff00)) != (addr & htonl(0xffffff00))) {
            continue;
        }
        int l = answer(buf, n, sizeof(buf), addr);
        if (l > 0) {
            sendto(fd, buf, l, 0, (struct sockaddr *)&from, fl);
        }
    }
}

void ubweb_captive_dns(int on)
{
    dns_on = on;
    if (on && dns_task == NULL) {
        xTaskCreate(dns_run, "ubdns", 3072, NULL, 4, &dns_task);
    }
}
