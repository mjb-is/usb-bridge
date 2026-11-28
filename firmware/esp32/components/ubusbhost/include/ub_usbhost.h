// The device backend for the ESP32-S3's USB OTG port in host mode, on the
// ESP-IDF USB Host Library (usb/usb_host.h). One device, plugged straight
// into the port (no hub), full or low speed. See PROTOCOL.md section 6.2
// for the control requests it handles itself, as the Linux stub does.
#pragma once

#include "ub_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

// Installs the USB Host Library, starts its tasks and returns the backend,
// or NULL on failure. Call once.
ub_backend_t *ub_usbhost_start(void);

#ifdef __cplusplus
}
#endif
