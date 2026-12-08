// The device backend: the part of the firmware that owns real USB devices.
// On the ESP32-S3 it wraps the ESP-IDF USB host library (component
// ubusbhost); in host tests a fake device stands in for it. The USB/IP
// session (ub_session.h) only talks to this interface.
#pragma once

#include <stdint.h>

#include "ub_usbip.h"

#ifdef __cplusplus
extern "C" {
#endif

// Endpoint transfer types, as in bmAttributes & 3.
#define UB_EP_CONTROL 0
#define UB_EP_ISO 1
#define UB_EP_BULK 2
#define UB_EP_INT 3

// Most devices a backend lists (hubs are never listed): as many as the
// largest backend can hold (the ESP32-P4's TinyUSB backend, 24).
#define UB_BACKEND_MAX_DEVICES 24

// Device lists are a few KB: on the ESP32 they go to PSRAM when there is
// some, so internal RAM stays for DMA and the network.
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
static inline void *ub_list_calloc(size_t n, size_t size)
{
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(n, size);
}
// The same for a buffer that grows (a session's replies): internal RAM is
// too small for one such buffer per device in use.
static inline void *ub_list_realloc(void *p, size_t size)
{
    void *q = heap_caps_realloc(p, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return q ? q : realloc(p, size);
}
#else
#include <stdlib.h>
static inline void *ub_list_calloc(size_t n, size_t size) { return calloc(n, size); }
static inline void *ub_list_realloc(void *p, size_t size) { return realloc(p, size); }
#endif

// A device the backend can share: the USB/IP record plus the strings the
// JSON device list shows.
typedef struct {
    ub_usb_device_t dev;
    char manufacturer[64];
    char product[64];
    char serial[64];
    // Empty when the device can be used; else why not (shown on the page,
    // and an import is refused with DEV_ERR).
    char unavailable[96];
    // Set by the node, not the backend: another device of the same model
    // without a serial number is plugged in too, so the key carries the bus
    // id ("vid:pid@busid", ub_device_key).
    uint8_t twin;
} ub_devinfo_t;

// One URB in flight. The session allocates it and owns it; the backend may
// use backend_priv while it holds the URB.
typedef struct ub_urb {
    uint32_t seqnum;
    uint8_t ep;        // 0..15
    uint8_t dir;       // UB_DIR_IN or UB_DIR_OUT
    uint8_t type;      // UB_EP_* of the endpoint
    uint32_t transfer_flags;
    int32_t length;    // transfer_buffer_length
    int32_t start_frame;
    int32_t interval;
    uint8_t setup[8];  // control transfers only
    uint8_t *buf;      // length bytes: OUT data, or room for IN data
    int32_t num_iso;   // iso descriptors in iso (iso endpoints only)
    ub_iso_desc_t *iso;

    // Filled by the backend before it calls the completion function.
    int32_t status;    // 0 or a negative Linux errno (UB_LINUX_*)
    int32_t actual_length;
    int32_t error_count;

    // Session bookkeeping, not for the backend.
    int unlinking;
    int completed; // guarded by the session's completion lock
    uint32_t unlink_seqnum;
    struct ub_urb *next;
    struct ub_urb *done_next;

    void *backend_priv;
} ub_urb_t;

// Called by the backend exactly once for every URB it accepted, from any
// thread, possibly before submit returns. Called with urb NULL when the open
// device has been unplugged: the session then ends, as the Linux stub drops
// the connection when its device disconnects.
typedef void (*ub_complete_fn)(void *arg, ub_urb_t *urb);

typedef struct ub_backend ub_backend_t;

// Several devices can be open at once, each by its own session; h is the
// handle open returned for that device.
typedef struct {
    // Fills up to max devices; returns how many, or a negative UB_ERR_*.
    int (*list)(ub_backend_t *b, ub_devinfo_t *out, int max);
    // Opens busid for one session. Returns UB_ST_OK (and *h) or another
    // UB_ST_* code for OP_REP_IMPORT. info receives the device record.
    int (*open)(ub_backend_t *b, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg, void **h);
    // Transfer type of an endpoint of the open device, or -1 when the
    // endpoint does not exist in the current configuration.
    int (*ep_type)(ub_backend_t *b, void *h, uint8_t ep, uint8_t dir);
    // Starts a transfer. Returns 0 when accepted (done will be called), or a
    // negative Linux errno to fail it at once (done will not be called).
    int (*submit)(ub_backend_t *b, void *h, ub_urb_t *urb);
    // Asks for a URB to be cancelled. done is still called for it, normally
    // with -ECONNRESET, possibly with a real result if it finished first.
    // It can race with completion: a backend must ignore an unlink for a URB
    // it has already completed.
    void (*unlink)(ub_backend_t *b, void *h, ub_urb_t *urb);
    // Ends the session: cancels everything outstanding and returns only
    // when done has been called for every accepted URB.
    void (*close)(ub_backend_t *b, void *h);
} ub_backend_ops_t;

struct ub_backend {
    const ub_backend_ops_t *ops;
    void *ctx;
};

#ifdef __cplusplus
}
#endif
