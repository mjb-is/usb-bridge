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

#ifdef __cplusplus
}
#endif
