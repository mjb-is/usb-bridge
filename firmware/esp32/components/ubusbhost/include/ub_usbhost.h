// The device backend for the ESP32-S3's USB OTG port in host mode, on the
// ESP-IDF USB Host Library (usb/usb_host.h). Devices on the port or behind
// hubs on it (CONFIG_USB_HOST_HUBS_SUPPORTED), each with its own bus id
// ("1-1", "1-1.3", ...) and session; hubs are never listed. The port is
// full speed, so every device runs at full or low speed. Each claimed
// endpoint takes one of the S3's 8 host channels: a device that cannot get
// enough is refused at import and listed as unavailable until another
// session ends. See PROTOCOL.md section 6.2 for the control requests it
// handles itself, as the Linux stub does.
#pragma once

#include "ub_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

// Installs the USB Host Library, starts its tasks and returns the backend,
// or NULL on failure. Call once.
ub_backend_t *ub_usbhost_start(void);

// How many times a device could not even be set up because the host
// channels were used up (it never appears in the list).
int ub_usbhost_lost_devices(void);

#ifdef __cplusplus
}
#endif
