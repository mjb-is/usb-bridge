// Pieces of the ESP app (main component): Wi-Fi with the setup access
// point, and the RGB light and BOOT button.
#pragma once

#include "ubweb.h"

// ---- Wi-Fi (wifi_mgr.c) ----

// Starts Wi-Fi: the station when ssid is set (and use_sta), else the setup
// access point (unless the wired network is in use: without use_sta the
// radio only serves the setup network when it is asked for). hostname is
// given to DHCP (routers list the device under it). The setup network uses
// setup_pass (WPA2), or is open when that is shorter than 8.
void wifi_init(const char *hostname, const char *ssid, const char *pass, const char *setup_pass, int use_sta);
// The wired network is up (or not): the setup network may then go off as
// it does once Wi-Fi is up. With step_aside, the station leaves its network
// while the cable is up and joins again when it goes. From the main loop.
void wifi_note_wired(int up, int step_aside);
// The setup network's password.
const char *wifi_setup_password(void);
// Like wifi_setup_window, and the setup network is open (no password) for
// that time: the 10 second BOOT hold, for when the password is not at hand.
void wifi_setup_open(int seconds);
// Waits up to ms for an address. 1 when connected.
int wifi_wait_ip(int ms);
// Turns the setup access point on. It goes off again once the station is
// connected, nobody uses the access point and min_seconds have passed.
void wifi_ap_start(int min_seconds);
// Setup mode from the button: the access point for 10 minutes, and the
// pairing code may be shown to its clients.
void wifi_setup_window(int seconds);
// Once a second from the main loop.
void wifi_tick(void);
void wifi_status(ubweb_wifi_t *out);

// ---- wired network: W5500 on SPI (ESP32-S3) or the built in EMAC
// (ESP32-P4) (eth_mgr.c) ----

// Starts Ethernet for board profile board (S3: "waveshare-s3-eth",
// "goouuu-w5500", or "custom" with pins "SCLK,MOSI,MISO,CS,INT,RST", INT
// and RST -1 for none; P4: "p4-builtin"). 0 when the chip answered; -1 for
// no profile, bad pins or no chip (everything undone, Wi-Fi carries on).
int eth_start(const char *board, const char *custom_pins, const char *hostname);
void eth_stop_for_restart(void);
#if CONFIG_IDF_TARGET_ESP32P4
// Frames the EMAC took only after waiting for room in its transmit ring, and
// frames it still refused after 10 ms (dropped).
void eth_tx_counts(uint32_t *waits, uint32_t *drops);
#endif
// Fills the eth_* fields of the status.
void eth_status(ubweb_wifi_t *out);
// From the main loop: restarts autonegotiation, then resets the PHY, when
// the link stays down 20 s after the start or a drop.
void eth_tick(void);
// Checks custom pins (0 or -1), and the label of a profile ("" if unknown).
int eth_parse_pins(const char *s, int pins[6]);
int eth_check_pins(const char *s);
const char *eth_board_label(const char *id);
// The profiles of this chip by index (NULL past the end), whether custom
// pins are offered, and the profile used while none is stored.
const char *eth_board_id(int i);
int eth_custom_supported(void);
const char *eth_default_board(void);

// ---- the ESP32-P4 board's Wi-Fi co-processor (coproc.c, P4 only) ----

// Its esp_hosted firmware version ("2.12.13", or "unknown").
void coproc_version(char *out, size_t cap);
// A firmware update of the co-processor: begin, the image in any number of
// writes, end (which also switches the co-processor to it). 0 or -1. The
// host restarts afterwards, to meet the co-processor again.
int coproc_ota_begin(size_t total);
int coproc_ota_write(const uint8_t *buf, size_t len);
int coproc_ota_end(void);

// ---- Home Assistant entities over MQTT discovery (ha_mqtt.c) ----

typedef struct {
    ub_node_t *node;
    void (*net_status)(ubweb_wifi_t *out);
    void (*show_code)(void); // the "Show pairing code" button: a code only the page shows
    void (*restart)(void);
} ha_cfg_t;
// Reads the settings (NVS mqtt_on, mqtt_uri, mqtt_user, mqtt_pass) and
// connects when on.
void ha_mqtt_start(const ha_cfg_t *cfg);
// Once a second from the main loop: publishes changes, applies new settings.
void ha_mqtt_tick(void);
// The settings changed (from the page): the next tick starts again.
void ha_mqtt_reload(void);
void ha_mqtt_status(char *out, size_t cap);

// ---- light and button (indicator.c) ----

typedef enum {
    LED_OFF,
    LED_SETUP,      // setup access point on: blue, blinking
    LED_CONNECTING, // joining Wi-Fi or reaching the peer: amber, blinking
    LED_UNPAIRED,   // on the network, no peer: white, slow blink
    LED_IDLE,       // paired, ready: green
    LED_ATTACHED,   // the peer uses the device: cyan
    LED_ERROR,      // cannot reach the peer, or no device backend: red, fast blink
} led_state_t;

// Runs the light (WS2812 on led_gpio, -1 for none) and watches the button
// (active low on button_gpio, -1 for none). state() is asked every 100 ms;
// on_hold(3) or on_hold(10) runs when the button is released after being
// held that long.
void indicator_start(int led_gpio, int button_gpio, led_state_t (*state)(void), void (*on_hold)(int seconds));
// The button is down now (0 without a button), and: stop watching it (its
// pin is about to be used for something else; ESP32-P4: Ethernet TXD1).
int indicator_button_down(void);
void indicator_button_off(void);
