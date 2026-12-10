// The device backend on TinyUSB's host stack (ESP32-P4 only, with
// CONFIG_UB_USB_TINYUSB): the high speed OTG port at high speed, with split
// transactions, so full and low speed devices behind a high speed hub work
// next to high speed ones (ESP-IDF's USB host cannot do splits). Same
// backend interface as ub_usbhost.h: devices on the port or behind hubs,
// each with its own bus id ("1-1", "1-1.3", ...); hubs are never listed.
// Isochronous endpoints (audio) are carried, see ub_tusb.c. See
// components/tinyusb.
#pragma once

#include "ub_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

// Starts TinyUSB on the high speed port and returns the backend, or NULL.
// Call once, instead of ub_usbhost_start().
ub_backend_t *ub_tusb_start(void);

// A hub and its ports, for the page's tree. Port states:
enum {
    UB_TUSB_PORT_EMPTY = 0,     // nothing there (or not asked yet)
    UB_TUSB_PORT_DEVICE,        // a device or hub, set up
    UB_TUSB_PORT_SETTING_UP,    // connected, not set up yet
    UB_TUSB_PORT_LIMIT_ADDR,    // not set up: too many devices or hubs; port switched off
    UB_TUSB_PORT_LIMIT_CONFIG,  // not set up: configuration descriptor too long; port switched off
    UB_TUSB_PORT_NO_ANSWER,     // did not answer during setup, after the port was switched off and on
    UB_TUSB_PORT_OVER_CURRENT,  // the hub switched the port off: a device draws too much
};
#define UB_TUSB_HUB_PORTS 7
typedef struct {
    char busid[32];       // "1-1", "1-1.3", ...
    uint16_t vid, pid;
    uint8_t ports;        // from the hub descriptor (at most UB_TUSB_HUB_PORTS shown)
    uint8_t speed;        // the hub's own link: UB_SPEED_LOW, _FULL or _HIGH
    const char *power;    // "per port", "all ports together" or "not switched"
    uint8_t state[UB_TUSB_HUB_PORTS + 1]; // [1..ports]
    uint16_t status[UB_TUSB_HUB_PORTS + 1]; // [1..ports]: the last wPortStatus (USB 2.0 11.24.2.7.1)
} ub_tusb_hub_t;

// The hubs now, at most max; returns how many.
int ub_tusb_hubs(ub_tusb_hub_t *out, int max);

// How full the pools are now (the DWC2 figures from the last hub scan).
typedef struct {
    int dev_slots_used, dev_slots; // the backend's device table (devices, and hubs while set up)
    int dev_max, hub_max;          // TinyUSB's address limits
    int hubs;                      // hubs set up (the last scan)
    uint16_t ep_used, ep_max;      // DWC2 endpoint slots open
    uint8_t ch_used, ch_max;       // DWC2 host channels in use
    int setup_busy;                // a device is being set up
} ub_tusb_usage_t;
void ub_tusb_usage(ub_tusb_usage_t *u);

// Switches on again a hub port switched off after a limit (too many devices
// or hubs, descriptor too long), so the device there is tried once more.
// 0, or -1 when that port is not in such a state.
int ub_tusb_port_retry(const char *hub_busid, int port);

// Short words for a port state ("" for empty or a device).
const char *ub_tusb_port_state_name(int state);

// While an isochronous stream runs, bulk transfers are limited to a rate
// that keeps it on time (CONFIG_UB_USB_BULK_THROTTLE). The limit now in
// bytes a second, or 0 when not limiting.
uint32_t ub_tusb_bulk_limit(void);
// Running counts of network sends that had to wait for room in the Ethernet
// transmit ring, and of those dropped even so: signals for the throttle.
// Optional.
void ub_tusb_set_net_pressure(void (*counts)(uint32_t *waits, uint32_t *drops));

#ifdef __cplusplus
}
#endif
