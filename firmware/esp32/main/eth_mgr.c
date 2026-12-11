// Wired network, through ESP-IDF's esp_eth driver, so lwIP runs on it like
// on Wi-Fi:
//
// * ESP32-S3: a WIZnet W5500 on SPI (the S3 has no Ethernet MAC of its
//   own), in MAC RAW mode. Without a W5500 on the pins the driver's chip
//   check fails, the module is reported as not found and Wi-Fi carries on.
// * ESP32-P4: the P4's own EMAC with the IP101 PHY on the board (RMII), as
//   on the Waveshare ESP32-P4-WIFI6-DEV-KIT and Espressif's P4 boards: MDC
//   31, MDIO 52, PHY reset 51, PHY address 1, the 50 MHz RMII clock in on
//   50, TX_EN 49, TXD0 34, TXD1 35, CRS_DV 28, RXD0 29, RXD1 30 (ESP-IDF's
//   ETH_ESP32_EMAC_DEFAULT_CONFIG for the P4).
//
// Nothing here runs unless an Ethernet module is chosen in Settings (on the
// P4 the built in one is chosen by default). Wired has the higher route
// priority, so with both up (Network: Auto) the default route, and so
// reverse connect, goes over the cable; listeners, the web page and mDNS
// answer on every interface.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "driver/gpio.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#if !CONFIG_IDF_TARGET_ESP32P4
#include "driver/spi_master.h"
#endif

static const char *TAG = "usb-bridge";

// Pins of a board profile; -1 for INT (polled) or RST (none). The P4's
// built in Ethernet has fixed pins (above) and none here.
typedef struct {
    const char *id;
    const char *label;
    int sclk, mosi, miso, cs, intr, rst;
} eth_board_t;

#if CONFIG_IDF_TARGET_ESP32P4
static const eth_board_t boards[] = {
    {"p4-builtin", "Built in Ethernet (IP101)", -1, -1, -1, -1, -1, -1},
};
#else
// Waveshare ESP32-S3-ETH: W5500 on SPI2, MISO 12, MOSI 11, SCLK 13, CS 14,
// RST 9, INT 10 (Waveshare, "ESP32-S3-ETH Development Environment Setup
// ESP-IDF", docs.waveshare.com/ESP32-S3-ETH).
// GoouuuTech ESP32-S3 N16R8 (DevKitC-1 layout) with a W5500 module wired
// to the SPI2 IO MUX pins 10 to 13 plus 4 and 5: all on the headers and
// clear of USB (19, 20), flash and octal PSRAM (26 to 37), the strapping
// pins (0, 3, 45, 46), the console UART (43, 44) and the light (48).
static const eth_board_t boards[] = {
    {"waveshare-s3-eth", "Waveshare ESP32-S3-ETH", 13, 11, 12, 14, 10, 9},
    {"goouuu-w5500", "W5500 module on the GoouuuTech board", 12, 11, 13, 10, 4, 5},
};
#endif
#define NBOARDS (sizeof(boards) / sizeof(boards[0]))

static esp_netif_t *eth_if;
static esp_eth_handle_t eth_h;
static esp_eth_phy_t *eth_phy;
static volatile int eth_link, eth_up;
// The link: when it was last down (or the PHY started), how often it went
// down since the start, what it negotiated, and the recovery step reached
// while it stays down (0 none, 1 autonegotiation restarted, 2 PHY reset).
#define NO_LINK_S 20
#define PHY_RESETS_MORE 4 // PHY resets after the first, a minute apart
static int64_t eth_started_us;
static volatile int64_t no_link_since_us; // for the recovery steps
static volatile int64_t down_since_us;    // for the log
static volatile int link_drops, recover_step;
static char link_desc[24]; // "100M full duplex"
static char eth_ip[16];
static char eth_state[48] = "off";
static char eth_label[48] = "";
// eth_state and eth_ip are written by the event task and read by others.
static portMUX_TYPE lk = portMUX_INITIALIZER_UNLOCKED;

static void set_state(const char *s)
{
    char tmp[sizeof(eth_state)];
    snprintf(tmp, sizeof(tmp), "%s", s);
    taskENTER_CRITICAL(&lk);
    memcpy(eth_state, tmp, sizeof(tmp));
    taskEXIT_CRITICAL(&lk);
}

static void set_ip(const char *s)
{
    char tmp[sizeof(eth_ip)];
    snprintf(tmp, sizeof(tmp), "%s", s);
    taskENTER_CRITICAL(&lk);
    memcpy(eth_ip, tmp, sizeof(tmp));
    taskEXIT_CRITICAL(&lk);
}

const char *eth_board_label(const char *id)
{
    for (size_t i = 0; i < NBOARDS; i++) {
        if (strcmp(boards[i].id, id) == 0) {
            return boards[i].label;
        }
    }
#if CONFIG_IDF_TARGET_ESP32P4
    return "";
#else
    return strcmp(id, "custom") == 0 ? "W5500 on custom pins" : "";
#endif
}

const char *eth_board_id(int i) { return i >= 0 && i < (int)NBOARDS ? boards[i].id : NULL; }

int eth_custom_supported(void)
{
#if CONFIG_IDF_TARGET_ESP32P4
    return 0;
#else
    return 1;
#endif
}

const char *eth_default_board(void)
{
#if CONFIG_IDF_TARGET_ESP32P4
    return "p4-builtin"; // on the board: a cable just works
#else
    return "none";
#endif
}

#if !CONFIG_IDF_TARGET_ESP32P4
// A pin the W5500 may use on an ESP32-S3 N16R8: not USB, not flash or
// octal PSRAM, not a strapping pin.
static int pin_ok(int p, int optional)
{
    if (p == -1) {
        return optional;
    }
    if (p < 0 || p > 48 || p == 0 || p == 3 || p == 19 || p == 20 || (p >= 22 && p <= 37) || p == 45 || p == 46) {
        return 0;
    }
    if (p == 43 || p == 44 || p == CONFIG_UB_LED_GPIO || p == CONFIG_UB_BUTTON_GPIO) {
        return 0; // the console UART, the light and the button
    }
    return 1;
}
#endif

int eth_parse_pins(const char *s, int pins[6])
{
#if CONFIG_IDF_TARGET_ESP32P4
    (void)s;
    (void)pins;
    return -1; // no W5500 on custom pins on the P4: it has its own Ethernet
#else
    int n = sscanf(s, "%d,%d,%d,%d,%d,%d", &pins[0], &pins[1], &pins[2], &pins[3], &pins[4], &pins[5]);
    if (n != 6) {
        return -1;
    }
    for (int i = 0; i < 6; i++) {
        if (!pin_ok(pins[i], i >= 4)) {
            return -1;
        }
        for (int j = 0; j < i; j++) {
            if (pins[i] != -1 && pins[i] == pins[j]) {
                return -1;
            }
        }
    }
    return 0;
#endif
}

int eth_check_pins(const char *s)
{
    int p[6];
    return eth_parse_pins(s, p);
}

// What the link negotiated, for the log and the status (event task).
static void log_link(void)
{
    eth_speed_t sp = ETH_SPEED_100M;
    eth_duplex_t dx = ETH_DUPLEX_FULL;
    bool an = false;
    esp_eth_ioctl(eth_h, ETH_CMD_G_SPEED, &sp);
    esp_eth_ioctl(eth_h, ETH_CMD_G_DUPLEX_MODE, &dx);
    esp_eth_ioctl(eth_h, ETH_CMD_G_AUTONEGO, &an);
    snprintf(link_desc, sizeof(link_desc), "%sM %s duplex", sp == ETH_SPEED_10M ? "10" : sp == ETH_SPEED_100M ? "100" : "1000",
             dx == ETH_DUPLEX_FULL ? "full" : "half");
    char partner[80] = "";
#if CONFIG_IDF_TARGET_ESP32P4
    // A standard MII PHY (the IP101): what the switch offered (ANLPAR).
    uint32_t lpa = 0;
    esp_eth_phy_reg_rw_data_t rd = {.reg_addr = 5, .reg_value_p = &lpa};
    if (esp_eth_ioctl(eth_h, ETH_CMD_READ_PHY_REG, &rd) == ESP_OK) {
        snprintf(partner, sizeof(partner), ", switch offers%s%s%s%s%s", lpa & 0x100 ? " 100 full" : "",
                 lpa & 0x80 ? " 100 half" : "", lpa & 0x40 ? " 10 full" : "", lpa & 0x20 ? " 10 half" : "",
                 lpa & 0x1e0 ? "" : " nothing (no autonegotiation)");
    }
#endif
    int64_t now = esp_timer_get_time();
    ESP_LOGI(TAG, "Ethernet: cable in, %s, autonegotiation %s%s; link after %.1f s down (%.1f s since the start)%s",
             link_desc, an ? "on" : "off", partner, (double)(now - down_since_us) / 1e6,
             (double)(now - eth_started_us) / 1e6, recover_step ? (recover_step == 1 ? ", after an autonegotiation restart" : ", after a PHY reset") : "");
}

static void handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == ETH_EVENT && id == ETHERNET_EVENT_CONNECTED) {
        eth_link = 1;
        log_link();
        recover_step = 0;
        set_state("cable in, waiting for an address");
    } else if (base == ETH_EVENT && id == ETHERNET_EVENT_DISCONNECTED) {
        if (eth_link) {
            link_drops++;
        }
        eth_link = 0;
        eth_up = 0;
        no_link_since_us = down_since_us = esp_timer_get_time();
        set_ip("");
        set_state("no cable");
        char regs[96] = "";
#if CONFIG_IDF_TARGET_ESP32P4
        // What the PHY says (standard MII registers): BMCR 0, BMSR 1 (read
        // twice: link down is latched), ANAR 4, ANLPAR 5, ANER 6.
        uint32_t v[6] = {0};
        static const uint8_t rn[] = {0, 1, 1, 4, 5, 6};
        for (int i = 0; i < 6; i++) {
            esp_eth_phy_reg_rw_data_t rd = {.reg_addr = rn[i], .reg_value_p = &v[i]};
            esp_eth_ioctl(eth_h, ETH_CMD_READ_PHY_REG, &rd);
        }
        snprintf(regs, sizeof(regs), "; PHY BMCR %04x BMSR %04x/%04x ANAR %04x ANLPAR %04x ANER %04x",
                 (unsigned)v[0], (unsigned)v[1], (unsigned)v[2], (unsigned)v[3], (unsigned)v[4], (unsigned)v[5]);
#endif
        ESP_LOGI(TAG, "Ethernet: cable out (%d since the start, %.1f s after the start)%s", link_drops,
                 (double)(esp_timer_get_time() - eth_started_us) / 1e6, regs);
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *e = data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&e->ip_info.ip));
        set_ip(ip);
        eth_up = 1;
        char st[48];
        if (link_drops) {
            snprintf(st, sizeof(st), "connected, %s, %d drops", link_desc, link_drops);
        } else {
            snprintf(st, sizeof(st), "connected, %s", link_desc);
        }
        set_state(st);
        ESP_LOGI(TAG, "Ethernet up, address %s", ip);
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_LOST_IP) {
        eth_up = 0;
        set_ip("");
        set_state(eth_link ? "cable in, no address" : "no cable");
    }
}

#if CONFIG_IDF_TARGET_ESP32P4
// The EMAC driver refuses a frame when its transmit ring is full (it holds
// 20 buffers of 512 bytes), and lwIP then drops it: an ACK or a reply is not
// sent until a timer 250 ms later, and the peer resends after its own 200 ms
// timeout. A storage transfer next to a USB audio stream filled the ring
// often enough for gaps in the sound. A full ring empties at 100 Mbit/s in
// about 40 microseconds per buffer, so wait for room instead: first a few
// short spins (a buffer's worth of time each), then a tick at a time up to
// 10 ms. A whole tick (1 ms) at once held up lwIP's task, and every
// connection with it, for 25 buffers' worth of time to free one.
#define TX_SPIN_US 40
#define TX_SPINS 8
static esp_err_t (*tx_orig)(esp_eth_mac_t *mac, uint8_t *buf, uint32_t length);
static volatile uint32_t tx_waits, tx_drops;

static esp_err_t tx_wait(esp_eth_mac_t *mac, uint8_t *buf, uint32_t length)
{
    esp_err_t r = tx_orig(mac, buf, length);
    if (r == ESP_ERR_NO_MEM) {
        tx_waits++;
    }
    // Bounded to TX_SPINS x TX_SPIN_US: lwIP's task is above the EMAC's
    // receive task, and a long spin starved it (frames missed).
    for (int i = 0; r == ESP_ERR_NO_MEM && i < TX_SPINS; i++) {
        esp_rom_delay_us(TX_SPIN_US);
        r = tx_orig(mac, buf, length);
    }
    for (int i = 0; r == ESP_ERR_NO_MEM && i < 10; i++) {
        vTaskDelay(1);
        r = tx_orig(mac, buf, length);
    }
    if (r == ESP_ERR_NO_MEM) {
        tx_drops++;
    }
    return r;
}

void eth_tx_counts(uint32_t *waits, uint32_t *drops)
{
    *waits = tx_waits;
    *drops = tx_drops;
}

// The EMAC's interrupt and receive task go on core 1, with lwIP's task
// (CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU1), and core 0 is left to USB
// (TinyUSB's task and the USB interrupt). Both network tasks are above
// TinyUSB's in priority: on the same core a burst of storage traffic held
// TinyUSB up past an audio packet's frame. A headset streaming next to
// storage reads (at the bulk throttle's floor) missed 0.5% of its packets
// with all three on core 0, 0.27% with the network on core 1 (0.08% with
// audio alone). The driver takes the core it is created on.
typedef struct {
    const eth_esp32_emac_config_t *ec;
    const eth_mac_config_t *mc;
    esp_eth_mac_t *mac;
    SemaphoreHandle_t done;
} mac_new_job_t;

static void mac_new_task(void *arg)
{
    mac_new_job_t *j = arg;
    j->mac = esp_eth_mac_new_esp32(j->ec, j->mc);
    xSemaphoreGive(j->done);
    vTaskDelete(NULL);
}

static esp_eth_mac_t *mac_new_on_core1(const eth_esp32_emac_config_t *ec, eth_mac_config_t *mc)
{
    // A semaphore of its own (not a task notification, which something else
    // could have left pending): j lives on this stack until the task is done.
    mac_new_job_t j = {.ec = ec, .mc = mc, .done = xSemaphoreCreateBinary()};
    mc->flags |= ETH_MAC_FLAG_PIN_TO_CORE;
    if (j.done == NULL ||
        xTaskCreatePinnedToCore(mac_new_task, "emac_new", 4096, &j, uxTaskPriorityGet(NULL), NULL, 1) != pdPASS) {
        if (j.done != NULL) {
            vSemaphoreDelete(j.done);
        }
        mc->flags &= ~ETH_MAC_FLAG_PIN_TO_CORE;
        return esp_eth_mac_new_esp32(ec, mc); // here, then
    }
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
    return j.mac;
}
#endif

// Before a restart: stop the driver, so its receive DMA writes nothing more
// into memory the next firmware will use (shutdown handler, main.c).
void eth_stop_for_restart(void)
{
    if (eth_h != NULL) {
        esp_eth_stop(eth_h);
    }
}

// Frees what the driver start left (the SPI bus on the S3).
static void free_bus(void)
{
#if !CONFIG_IDF_TARGET_ESP32P4
    spi_bus_free(SPI2_HOST);
#endif
}

int eth_start(const char *board, const char *custom, const char *hostname)
{
    const eth_board_t *b = NULL;
    for (size_t i = 0; i < NBOARDS; i++) {
        if (strcmp(boards[i].id, board) == 0) {
            b = &boards[i];
        }
    }
    esp_eth_mac_t *mac = NULL;
    esp_eth_phy_t *phy = NULL;
#if CONFIG_IDF_TARGET_ESP32P4
    (void)custom;
    if (b == NULL) {
        return -1; // no module chosen: nothing runs
    }
    snprintf(eth_label, sizeof(eth_label), "%s", b->label);
    int64_t t0 = esp_timer_get_time();
    ESP_LOGI(TAG, "Ethernet: starting the built in EMAC with the IP101 PHY (MDC 31, MDIO 52, RST 51)");
    eth_esp32_emac_config_t ec32 = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    eth_mac_config_t mc = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t pc = ETH_PHY_DEFAULT_CONFIG();
    pc.phy_addr = 1;
    pc.reset_gpio_num = 51;
    mac = mac_new_on_core1(&ec32, &mc);
    if (mac) {
        tx_orig = mac->transmit;
        mac->transmit = tx_wait;
    }
    phy = mac ? esp_eth_phy_new_ip101(&pc) : NULL;
    const char *chip = "IP101";
#else
    int p[6];
    if (b) {
        int q[6] = {b->sclk, b->mosi, b->miso, b->cs, b->intr, b->rst};
        memcpy(p, q, sizeof(p));
    } else if (strcmp(board, "custom") == 0) {
        if (eth_parse_pins(custom, p) != 0) {
            set_state("the custom pins are not usable");
            ESP_LOGE(TAG, "Ethernet: custom pins \"%s\" not usable", custom);
            return -1;
        }
    } else {
        return -1; // no module chosen: nothing runs
    }
    snprintf(eth_label, sizeof(eth_label), "%s", eth_board_label(board));
    int64_t t0 = esp_timer_get_time();
    ESP_LOGI(TAG, "Ethernet: looking for a W5500 (%s: SCLK %d, MOSI %d, MISO %d, CS %d, INT %d, RST %d)", eth_label,
             p[0], p[1], p[2], p[3], p[4], p[5]);
    spi_bus_config_t bus = {
        .sclk_io_num = p[0],
        .mosi_io_num = p[1],
        .miso_io_num = p[2],
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        set_state("the SPI bus did not start");
        return -1;
    }
    if (p[4] >= 0) {
        esp_err_t e = gpio_install_isr_service(0);
        if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
            p[4] = -1; // poll instead
        }
    }
    spi_device_interface_config_t dev = {
        .command_bits = 16,
        .address_bits = 8,
        .mode = 0,
        .clock_speed_hz = 20 * 1000 * 1000,
        .queue_size = 20,
        .spics_io_num = p[3],
    };
    eth_w5500_config_t wc = ETH_W5500_DEFAULT_CONFIG(SPI2_HOST, &dev);
    wc.int_gpio_num = p[4];
    wc.poll_period_ms = p[4] >= 0 ? 0 : 10;
    eth_mac_config_t mc = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t pc = ETH_PHY_DEFAULT_CONFIG();
    pc.reset_gpio_num = p[5];
    mac = esp_eth_mac_new_w5500(&wc, &mc);
    phy = esp_eth_phy_new_w5500(&pc);
    const char *chip = "W5500";
#endif
    esp_eth_config_t ec = ETH_DEFAULT_CONFIG(mac, phy);
    esp_err_t err = mac && phy ? esp_eth_driver_install(&ec, &eth_h) : ESP_ERR_NO_MEM;
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (err != ESP_OK) {
        // Most likely no chip on these pins (the W5500's version register,
        // or the PHY's ID, did not answer). Undo everything, so the pins
        // and the bus are free again.
        if (mac) {
            mac->del(mac);
        }
        if (phy) {
            phy->del(phy);
        }
        eth_h = NULL;
        free_bus();
        char st[48];
        snprintf(st, sizeof(st), "no %s found (looked for %d ms)", chip, ms);
        set_state(st);
        ESP_LOGW(TAG, "Ethernet: no %s found (%s, %d ms): Wi-Fi only", chip, esp_err_to_name(err), ms);
        return -1;
    }
    uint8_t mac_addr[6];
    if (esp_read_mac(mac_addr, ESP_MAC_ETH) == ESP_OK) {
        esp_eth_ioctl(eth_h, ETH_CMD_S_MAC_ADDR, mac_addr);
    } else {
        esp_eth_ioctl(eth_h, ETH_CMD_G_MAC_ADDR, mac_addr);
    }
    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.route_prio = 200; // above Wi-Fi (100): the cable wins while it is up
    esp_netif_config_t nc = {.base = &base, .driver = NULL, .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH};
    eth_if = esp_netif_new(&nc);
    esp_eth_netif_glue_handle_t glue = eth_if ? esp_eth_new_netif_glue(eth_h) : NULL;
    int ok = glue != NULL && esp_netif_attach(eth_if, glue) == ESP_OK;
    if (ok) {
        esp_netif_set_hostname(eth_if, hostname);
        esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, handler, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, handler, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, handler, NULL);
        set_state("no cable"); // before the start: its events may follow at once
        eth_started_us = no_link_since_us = down_since_us = esp_timer_get_time();
        ok = esp_eth_start(eth_h) == ESP_OK;
    }
    if (!ok) {
        // Back to nothing: Wi-Fi carries on as if no module was chosen.
        esp_event_handler_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, handler);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP, handler);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_LOST_IP, handler);
        if (glue) {
            esp_eth_del_netif_glue(glue);
        }
        if (eth_if) {
            esp_netif_destroy(eth_if);
            eth_if = NULL;
        }
        esp_eth_driver_uninstall(eth_h);
        mac->del(mac);
        phy->del(phy);
        eth_h = NULL;
        free_bus();
        char st[48];
        snprintf(st, sizeof(st), "the %s did not start", chip);
        set_state(st);
        ESP_LOGE(TAG, "Ethernet: the %s answered but did not start: Wi-Fi only", chip);
        return -1;
    }
    ESP_LOGI(TAG, "Ethernet: %s found (%d ms), MAC %02x:%02x:%02x:%02x:%02x:%02x", chip, ms, mac_addr[0], mac_addr[1],
             mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);
    eth_phy = phy;
    return 0;
}

#if CONFIG_IDF_TARGET_ESP32P4 && CONFIG_UB_ETH_TEST_PHY_POWER_DOWN
static int test_over; // the PHY reset has come: the test is over
// Test only: the PHY held powered down (BMCR bit 11, every second until
// the recovery's PHY reset), as a PHY that never links.
static void test_power_down(void)
{
    uint32_t bmcr = 0;
    esp_eth_phy_reg_rw_data_t rd = {.reg_addr = 0, .reg_value_p = &bmcr};
    if (esp_eth_ioctl(eth_h, ETH_CMD_READ_PHY_REG, &rd) == ESP_OK && !(bmcr & (1u << 11))) {
        bmcr |= 1u << 11;
        esp_eth_ioctl(eth_h, ETH_CMD_WRITE_PHY_REG, &rd);
        ESP_LOGW(TAG, "Ethernet test: PHY powered down");
    }
}
#endif

// From the main loop: no link for NO_LINK_S after the start or a drop.
// First restart autonegotiation; if still nothing after as long again,
// reset the PHY once. Logged either way; a cable that is simply not there
// costs two log lines per drop.
void eth_tick(void)
{
#if CONFIG_IDF_TARGET_ESP32P4 && CONFIG_UB_ETH_TEST_PHY_POWER_DOWN
    if (eth_h != NULL && !test_over) {
        test_power_down();
    }
#endif
    if (eth_h == NULL || eth_phy == NULL || eth_link || recover_step >= 2 + PHY_RESETS_MORE) {
        return;
    }
    int64_t now = esp_timer_get_time();
    // After the first PHY reset, more of them a minute apart: a link that
    // came up and dropped at once after a restart stayed down through one.
    int wait_s = recover_step >= 2 ? 60 : NO_LINK_S;
    if (now - no_link_since_us < (int64_t)wait_s * 1000000) {
        return;
    }
    no_link_since_us = now;
    recover_step++;
    if (recover_step == 1) {
        bool st = false;
        esp_err_t e = eth_phy->autonego_ctrl(eth_phy, ESP_ETH_PHY_AUTONEGO_RESTART, &st);
        ESP_LOGI(TAG, "Ethernet: no link for %d s: restarting autonegotiation (%s)", NO_LINK_S, esp_err_to_name(e));
    } else {
        ESP_LOGW(TAG, "Ethernet: still no link: resetting the PHY (%d of %d)", recover_step - 1, 1 + PHY_RESETS_MORE);
#if CONFIG_IDF_TARGET_ESP32P4 && CONFIG_UB_ETH_TEST_PHY_POWER_DOWN
        test_over = 1;
#endif
        esp_eth_stop(eth_h);
        eth_phy->reset_hw(eth_phy);
        esp_err_t e = eth_phy->init(eth_phy);
        esp_err_t s = esp_eth_start(eth_h);
        ESP_LOGI(TAG, "Ethernet: PHY reset (%s), started again (%s)", esp_err_to_name(e), esp_err_to_name(s));
    }
}

void eth_status(ubweb_wifi_t *o)
{
    snprintf(o->eth_board, sizeof(o->eth_board), "%s", eth_label);
    taskENTER_CRITICAL(&lk);
    memcpy(o->eth_state, eth_state, sizeof(o->eth_state));
    memcpy(o->eth_ip, eth_ip, sizeof(o->eth_ip));
    taskEXIT_CRITICAL(&lk);
    o->eth_present = eth_h != NULL;
    o->eth_link = eth_link;
    o->eth_up = eth_up;
}
