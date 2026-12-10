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
// The whole configuration descriptor is kept at enumeration (webcams and
// audio devices go past 1 KB).
#define CFG_TUH_ENUMERATION_BUFSIZE 2048

// Hubs: the board's own hub, a hub on it, and a dock on that (docks often
// hold two hubs inside), with room to spare: up to 10 hubs (a stress test
// had 7, one of them inside a headset) and 24 devices. Each address costs
// about 350 bytes of internal RAM in TinyUSB's device table. More than 5
// hubs works but is not advised (see the README).
#define CFG_TUH_HUB 10
#define CFG_TUH_DEVICE_MAX 24
#define CFG_TUH_ENDPOINT_MAX 16
// Endpoints the DWC2 driver keeps open at once, for all devices together:
// each device and hub has its control endpoint, each hub its status
// endpoint, and each attached device all of its endpoints. The default 16
// ran out with five hubs and six devices (a dock on a hub), and the next
// device then failed at address 0. Hardware channels are separate.
// Room for 24 devices with about 4 endpoints each attached, plus 10 hubs'
// control and status endpoints: 24 * 5 + 10 * 2 = 140.
#define CFG_TUH_DWC2_ENDPOINT_MAX 140

// Control transfers waiting while another is on the bus (TinyUSB runs one
// at a time for all devices): room for the hub driver's own requests; the
// backend itself keeps at most one control transfer in TinyUSB's hands.
#define CFG_TUH_CONTROL_PENDING_QUEUE_SZ 8

// Events for the TinyUSB task (transfer completions, our deferred calls).
// Each isochronous packet is one completion, up to 1000 a second per
// stream: twice the default 16, so a burst never makes a caller wait.
#define CFG_TUH_TASK_QUEUE_SZ 32

#define CFG_TUH_CDC 0
#define CFG_TUH_HID 0
#define CFG_TUH_MSC 0
#define CFG_TUH_VENDOR 0
