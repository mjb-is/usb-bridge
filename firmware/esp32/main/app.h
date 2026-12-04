// Pieces of the ESP app (main component): Wi-Fi with the setup access
// point, and the RGB light and BOOT button.
#pragma once

#include "ubweb.h"

// ---- Wi-Fi (wifi_mgr.c) ----

// Starts Wi-Fi: the station when ssid is set, else the setup access point.
// hostname is given to DHCP (routers list the device under it). The setup
// network uses setup_pass (WPA2), or is open when that is shorter than 8.
void wifi_init(const char *hostname, const char *ssid, const char *pass, const char *setup_pass);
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
