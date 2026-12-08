// The device backend on TinyUSB's host stack (ESP32-P4 only, with
// CONFIG_UB_USB_TINYUSB): the high speed OTG port at high speed, with split
// transactions, so full and low speed devices behind a high speed hub work
// next to high speed ones (ESP-IDF's USB host cannot do splits). Same
// backend interface as ub_usbhost.h: devices on the port or behind hubs,
// each with its own bus id ("1-1", "1-1.3", ...); hubs are never listed.
// Isochronous endpoints are not supported. See components/tinyusb.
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
    const char *power;    // "per port", "all ports together" or "not switched"
    uint8_t state[UB_TUSB_HUB_PORTS + 1]; // [1..ports]
} ub_tusb_hub_t;

// The hubs now, at most max; returns how many.
int ub_tusb_hubs(ub_tusb_hub_t *out, int max);

// Short words for a port state ("" for empty or a device).
const char *ub_tusb_port_state_name(int state);

#ifdef __cplusplus
}
#endif
