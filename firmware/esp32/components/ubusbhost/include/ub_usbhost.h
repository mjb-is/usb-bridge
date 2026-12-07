// The device backend for the USB OTG port in host mode (ESP32-S3: full
// speed, 8 host channels; ESP32-P4: the high speed port, 16 channels), on
// the ESP-IDF USB Host Library (usb/usb_host.h). Devices on the port or
// behind hubs on it (CONFIG_USB_HOST_HUBS_SUPPORTED), each with its own bus
// id ("1-1", "1-1.3", ...) and session; hubs are never listed. Each claimed
// endpoint takes one host channel: a device that cannot get enough is
// refused at import and listed as unavailable until another session ends.
// See PROTOCOL.md section 6.2 for the control requests it handles itself,
// as the Linux stub does.
#pragma once

#include "ub_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

// Installs the USB Host Library, starts its tasks and returns the backend,
// or NULL on failure. Call once. high_speed only matters on a high speed
// port (ESP32-P4): 0 makes the port run at full speed (the core's "full
// and low speed only" mode), so a high speed hub on it runs at full speed
// and the full speed devices behind it work (ESP-IDF has no transaction
// translator for them behind a high speed hub); 1 lets high speed devices
// run at high speed, and full or low speed devices behind a high speed hub
// are refused.
ub_backend_t *ub_usbhost_start(int high_speed);

// How many times a device could not even be set up because the host
// channels were used up (it never appears in the list).
int ub_usbhost_lost_devices(void);

// How many times a full or low speed device behind a high speed hub was
// refused (high speed mode only; full speed mode fixes it).
int ub_usbhost_tt_refused(void);

// The port's host channels (8 on the ESP32-S3, 16 on the ESP32-P4's high
// speed port) and whether it runs at high speed.
int ub_usbhost_channels(void);
int ub_usbhost_high_speed(void);

#ifdef __cplusplus
}
#endif
