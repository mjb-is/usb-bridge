// The ESP's own web page: status, first setup, pairing, settings and
// firmware update. HTTPS on port 443 with a self-signed certificate made
// from the node key. Port 80 (plain HTTP) only sends browsers to HTTPS,
// except on the setup network, where the page is served on port 80 as well
// (captive portal checks and phone sign-in windows need plain HTTP, and
// that network has its own WPA2 password). If HTTPS cannot start, port 80
// serves the page everywhere so updates stay possible.
//
// API: POST api/<Method> with the arguments as a JSON array and the header
// "X-Requested-With: usbbridge"; the answer is {"result":...} or
// {"error":"..."}, as on the Go node's web page (internal/ui/web.go), and
// the method names follow it where they fit (GetOverview, GetLocal,
// PairCode, Pair, Unpair). Settings, pairing and updates need a login with
// the page password (stored hashed in NVS).
#pragma once

#include "ub_node.h"

#ifdef __cplusplus
extern "C" {
#endif

// NVS namespace of the settings main reads at start.
#define UBWEB_NVS "ubcfg"

// A new device's name (and mDNS host name) until one is chosen at the first
// login. NVS "name" holds a chosen one.
#define UBWEB_DEFAULT_NAME "usb-bridge"

typedef struct {
    int sta_configured;  // a network is stored
    int sta_connected;   // with an address
    int sta_standby;     // Auto with the cable up: stays off its network on purpose
    int sta_fails;       // failed joins in a row (0 once joined)
    int sta_no_address;  // the last join gave no address (DHCP): retrying
    int sta_no_address_count; // times that happened since the start
    char sta_bssid[18];  // the access point last joined, "" before any
    int sta_last_channel;
    char sta_ssid[33];
    int rssi;
    int channel;
    int power_save;      // Wi-Fi modem sleep on (should never be)
    char ip[16];
    int ap_active;       // the setup access point is on
    int ap_open;         // and has no password now (after the 10 s BOOT hold)
    char ap_ssid[33];
    int ap_clients;
    int setup_window_s;  // seconds left of setup mode started with the button, or 0
    // The network setting and the wired side (W5500 on SPI, or the
    // ESP32-P4's own Ethernet).
    char net_mode[8];    // "auto", "wired" or "wifi"
    char eth_board[48];  // the Ethernet module chosen, "" for none
    char eth_state[48];  // "off", "no W5500 found", "no cable", "connected", ...
    int eth_present;     // the Ethernet chip answered
    int eth_link;        // cable in
    int eth_up;          // with an address
    char eth_ip[16];
} ubweb_wifi_t;

// A USB hub and its ports, for the page's tree.
#define UBWEB_HUB_PORTS 7
#define UBWEB_MAX_HUBS 10
typedef struct {
    char busid[32];       // "1-1", "1-1.3", ...
    uint16_t vid, pid;
    uint8_t ports;
    int speed;            // its link: 1 low, 2 full, 3 high (as ub_usb_device_t), 0 unknown
    const char *power;    // how its ports are switched, "" when not known
    const char *problem[UBWEB_HUB_PORTS + 1]; // [1..ports]: what is wrong there, "" or NULL when nothing
    uint16_t status[UBWEB_HUB_PORTS + 1];     // [1..ports]: the hub's last port status word, for the detail
} ubweb_hub_t;

typedef struct {
    ub_node_t *node;
    const char *device_note;               // shown under the device, or NULL
    void (*wifi_status)(ubweb_wifi_t *out); // from main's Wi-Fi manager
    void (*setup_mode)(void);               // what the button does (setup network and a code)
    int (*lost_devices)(void);              // devices that could not be set up (no host channel), or NULL
    const char *(*setup_password)(void);    // the setup network's password (Settings shows it), or NULL
    const char *mdns_name;                  // "NAME.local" wanted, also in the certificate, or NULL
    // The mDNS host name answered now (the library adds "-2" when another
    // device had the wanted one), and whether a name is used by another
    // device on the network (1, with who and a free name to suggest set).
    // NULL: no mDNS.
    const char *(*mdns_host_now)(void);
    int (*name_taken)(const char *name, char *who, size_t cap, char *suggest, size_t scap);
    // Virtual test devices (loopback serial ports, no USB host channels), or NULL.
    int (*set_test_device)(int count);      // how many, 0 for off; 0 or -1
    int (*test_device_on)(void);            // how many now
    int (*test_plug)(int i, int present);   // unplug or plug test device i (0 based); 0 or -1
    int (*test_unplugged)(void);            // bit i: test device i unplugged
    // Ethernet module profiles: the label of a profile id ("" if unknown),
    // and a check of custom pins (0 or -1). NULL: no wired network support.
    const char *(*eth_board_label)(const char *id);
    int (*eth_check_pins)(const char *pins);
    // The profiles this chip offers by index (NULL past the end), whether
    // custom pins are offered, and the profile in use while none is stored.
    // NULL: the ESP32-S3's list and "none".
    const char *(*eth_board_id)(int i);
    int (*eth_custom_supported)(void);
    const char *eth_default_board;
    // The chip ("esp32s3", "esp32p4"), for the page's wording.
    const char *target;
    // The USB port: its host channels, and on a port that can run at high
    // speed (ESP32-P4) the speed it runs at ("full" or "high", NVS
    // "usb_speed", SetUsbSpeed restarts) and the full or low speed devices
    // refused behind a high speed hub. NULL or 0 when not offered.
    int usb_channels;
    const char *usb_speed;
    int usb_mixed; // "mixed" (TinyUSB: high speed hub with splits) can be chosen
    int (*usb_tt_refused)(void);
    // The hubs and their ports, for the page's tree (TinyUSB backend), or NULL.
    int (*usb_hubs)(ubweb_hub_t *out, int max);
    // Switch a hub port refused for a limit on again (RetryUsbPort), or NULL.
    int (*usb_port_retry)(const char *hub_busid, int port);
    // How full the USB pools are, as name/used/max triples, or NULL.
    int (*usb_pools)(const char **name, int *used, int *max, int n);
    // The Wi-Fi co-processor (the ESP32-C6 on the ESP32-P4 board), or NULL:
    // its firmware version (shown on the page) and its firmware update
    // (POST api/coproc-ota with the image; the device restarts after it).
    // coproc_chip is the chip id an image must name (0x0D: ESP32-C6).
    const char *coproc_version;
    int (*coproc_ota_begin)(size_t total);
    int (*coproc_ota_write)(const uint8_t *buf, size_t len);
    int (*coproc_ota_end)(void);
    unsigned coproc_chip;
    // Home Assistant over MQTT: the connection state in words, and "the
    // settings changed" (SetMqtt). NULL: not built in.
    void (*mqtt_status)(char *out, size_t cap);
    void (*mqtt_changed)(void);
} ubweb_config_t;

// Starts the web servers. Returns 0 when the page is served (over HTTPS, or
// over plain HTTP as the fallback), else -1.
int ubweb_start(const ubweb_config_t *cfg);

// Once a second from the main loop: restarts HTTPS when its certificate
// changed (SetWebCert, ClearWebCert) or the device's address changed (the
// self-signed certificate names it).
void ubweb_tick(void);

// 1 once the page's API has answered a request since the start (the update
// check waits for it before keeping new firmware).
int ubweb_answered(void);

// 1 while the page password is the default ("admin"): pairing from the page
// is refused until it is changed.
int ubweb_default_password(void);

// Starts or stops the captive portal DNS answers (every name resolves to
// the access point's address) while the setup access point is on.
void ubweb_captive_dns(int on);

// Restarts after delay_ms, so a reply can go out first.
void ubweb_restart_later(int delay_ms);

// Logs everyone out (also the logins kept across restarts): the button
// that puts the page password back to the default.
void ubweb_end_sessions(void);

#ifdef __cplusplus
}
#endif
