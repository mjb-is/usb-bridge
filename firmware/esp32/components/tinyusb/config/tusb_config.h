// TinyUSB configuration for usb-bridge on the ESP32-P4: host only, on the
// high speed OTG port (root port 1), hubs with split transactions for full
// and low speed devices behind them. No class drivers: the backend
// (components/ubtusb) moves every transfer itself through the raw endpoint
// API, as USB/IP needs.
#pragma once

#define CFG_TUSB_OS_INC_PATH freertos/
#ifndef CFG_TUSB_DEBUG
#define CFG_TUSB_DEBUG 0
#endif

#define CFG_TUH_ENABLED 1
#define CFG_TUH_MAX_SPEED OPT_MODE_HIGH_SPEED
#define BOARD_TUH_RHPORT 1

// Raw transfers on any endpoint, with callbacks.
#define CFG_TUH_API_EDPT_XFER 1
// The whole configuration descriptor is kept at enumeration.
#define CFG_TUH_ENUMERATION_BUFSIZE 1024

// Hubs: the board's own hub plus one more level.
#define CFG_TUH_HUB 3
#define CFG_TUH_DEVICE_MAX 12
#define CFG_TUH_ENDPOINT_MAX 16

// Control transfers waiting while another is on the bus (TinyUSB runs one
// at a time for all devices): room for the hub driver's own requests; the
// backend itself keeps at most one control transfer in TinyUSB's hands.
#define CFG_TUH_CONTROL_PENDING_QUEUE_SZ 8

#define CFG_TUH_CDC 0
#define CFG_TUH_HID 0
#define CFG_TUH_MSC 0
#define CFG_TUH_VENDOR 0
