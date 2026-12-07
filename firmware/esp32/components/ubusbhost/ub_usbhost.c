// Device backend on the ESP-IDF USB Host Library. See ub_usbhost.h.
//
// A table of devices: whatever enumerates on the OTG port or behind hubs
// on it. Hubs are kept in the table (for the bus ids of the devices below
// them) but never listed. Every other device can be opened by its own
// session.
//
// Threading: transfer callbacks and device events run in the client task
// (inside usb_host_client_handle_events). submit, unlink and close run on
// the sessions' threads. One recursive mutex guards the table; it is never
// held across a call that may wait for the client task (halt, flush, clear,
// claim, release).
#include "ub_usbhost.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "ub_log.h"
#include "usb/usb_host.h"
#if CONFIG_IDF_TARGET_ESP32P4
#include "soc/usb_dwc_struct.h"
#endif

#define MAX_DEVS 12   // table entries, hubs included
#define MAX_EPS 32
#define MAX_IFACES 16
#define CLOSE_WAIT_MS 3000
// Transfer buffers must be internal DMA memory, so long bulk URBs
// (usb-storage sends up to 120 KiB) run as a series of chunks. The P4 has
// more internal RAM and a high speed port, where bigger chunks pay.
#if CONFIG_IDF_TARGET_ESP32P4
#define CHUNK 32768
#define PATH_PREFIX "/esp32p4/usb1/"
#define HOST_CHANNELS 16
#else
#define CHUNK 8192
#define PATH_PREFIX "/esp32s3/usb1/"
#define HOST_CHANNELS 8
#endif
#define EVQ 16

#define REASON_CHANNELS "not enough USB channels: unplug another device or use fewer hubs"

typedef struct udev udev_t;

typedef struct rec {
    struct rec *next;
    udev_t *d;
    ub_urb_t *urb;
    usb_transfer_t *xfer;
    uint8_t epaddr;
    int control;
    int num_bytes;  // of the transfer on the bus now (for resubmission after a flush)
    int offset;     // bytes of the URB done by earlier chunks (not control)
    int unlinked;   // the peer asked to cancel it
    int deferred;   // cancelled by a flush for another URB: submit again
    int orphan;     // the session gave up waiting: never touch urb
} rec_t;

typedef struct {
    uint8_t addr;
    uint8_t type;
    uint16_t mps;
    uint8_t iface;
} ep_t;

struct udev {
    struct uh *uh;
    int used;
    uint8_t addr;
    usb_device_handle_t dev;
    int is_hub;
    int gone;             // unplugged while open: close the handle later
    ub_devinfo_t info;
    char reason[96];      // why it cannot be used now, or ""
    uint16_t mps0;
    ep_t eps[MAX_EPS];
    int neps;
    uint8_t ifaces[MAX_IFACES];
    uint8_t alt[MAX_IFACES];
    uint8_t has_iso[MAX_IFACES];
    int nifaces;
    uint32_t claimed;     // bit per ifaces[] index

    // Session state.
    int open;
    int closing;
    ub_complete_fn done;
    void *done_arg;
    rec_t *inflight;
    int ninflight;
    uint32_t flushing;    // bit per endpoint index being flushed
};

typedef struct uh {
    ub_backend_t base;
    SemaphoreHandle_t lock;
    usb_host_client_handle_t client;
    udev_t d[MAX_DEVS];
    // Events from the callback, handled after usb_host_client_handle_events
    // returns (client task only, so no lock).
    uint8_t new_q[EVQ];
    int nnew;
    usb_device_handle_t gone_q[EVQ];
    int ngone;
} uh_t;

static void lock(uh_t *u) { xSemaphoreTakeRecursive(u->lock, portMAX_DELAY); }
static void unlock(uh_t *u) { xSemaphoreGiveRecursive(u->lock); }

static int ep_index(uint8_t addr) { return (addr & 0x0f) | ((addr & 0x80) ? 16 : 0); }

static const ep_t *find_ep(udev_t *d, uint8_t addr)
{
    for (int i = 0; i < d->neps; i++) {
        if (d->eps[i].addr == addr) {
            return &d->eps[i];
        }
    }
    return NULL;
}

static int32_t map_status(usb_transfer_status_t st)
{
    switch (st) {
    case USB_TRANSFER_STATUS_COMPLETED: return 0;
    case USB_TRANSFER_STATUS_STALL: return -UB_LINUX_EPIPE;
    case USB_TRANSFER_STATUS_OVERFLOW: return -UB_LINUX_EOVERFLOW;
    case USB_TRANSFER_STATUS_CANCELED: return -UB_LINUX_ECONNRESET;
    case USB_TRANSFER_STATUS_NO_DEVICE: return -UB_LINUX_ENODEV;
    case USB_TRANSFER_STATUS_TIMED_OUT: return -UB_LINUX_ETIME;
    default: return -UB_LINUX_EPROTO;
    }
}

static void utf16_to_str(const usb_str_desc_t *s, char *out, size_t cap)
{
    size_t o = 0;
    if (s != NULL) {
        int n = (s->bLength - 2) / 2;
        for (int i = 0; i < n && o + 1 < cap; i++) {
            uint16_t c = s->wData[i];
            out[o++] = c >= 0x20 && c < 0x7f ? (char)c : '?';
        }
    }
    while (o > 0 && out[o - 1] == ' ') {
        o--; // some devices pad their strings with spaces
    }
    out[o] = 0;
}

// ---- device discovery (client task) ----

static void parse_config(udev_t *d, const usb_config_desc_t *cfg)
{
    const uint8_t *p = (const uint8_t *)cfg;
    int total = cfg->wTotalLength;
    int cur_if = -1, cur_alt = 0, slot = -1;
    d->neps = 0;
    d->nifaces = 0;
    d->info.dev.num_interfaces = 0;
    for (int o = 0; o + 2 <= total;) {
        int len = p[o], type = p[o + 1];
        if (len < 2 || o + len > total) {
            break;
        }
        if (type == 4 && len >= 9) { // interface
            cur_if = p[o + 2];
            cur_alt = p[o + 3];
            if (cur_alt == 0 && d->nifaces < MAX_IFACES) {
                slot = d->nifaces++;
                d->ifaces[slot] = (uint8_t)cur_if;
                d->alt[slot] = 0;
                d->has_iso[slot] = 0;
                int k = d->info.dev.num_interfaces;
                if (k < UB_MAX_INTERFACES) {
                    d->info.dev.interfaces[k] = (ub_interface_t){p[o + 5], p[o + 6], p[o + 7]};
                    d->info.dev.num_interfaces++;
                }
            }
        } else if (type == 5 && len >= 7 && cur_alt == 0 && d->neps < MAX_EPS) { // endpoint
            ep_t *e = &d->eps[d->neps++];
            e->addr = p[o + 2];
            e->type = p[o + 3] & 3;
            e->mps = (uint16_t)((p[o + 4] | p[o + 5] << 8) & 0x7ff);
            e->iface = (uint8_t)cur_if;
            if (e->type == UB_EP_ISO && slot >= 0) {
                d->has_iso[slot] = 1;
            }
        }
        o += len;
    }
}

static udev_t *by_handle(uh_t *u, usb_device_handle_t h)
{
    for (int i = 0; i < MAX_DEVS; i++) {
        if (u->d[i].used && u->d[i].dev == h) {
            return &u->d[i];
        }
    }
    return NULL;
}

// Bus id as Linux names it: "1-1" on the port, "1-1.3" on port 3 of the hub
// there, "1-1.3.2" one level further. Hubs are not reported to clients, so
// walk up the parents (device info works on any handle).
static void make_busid(uh_t *u, const usb_device_info_t *di, char *out, size_t cap)
{
    (void)u;
    uint8_t ports[8];
    int n = 0;
    usb_parent_dev_info_t p = di->parent;
    while (p.dev_hdl != NULL && n < (int)sizeof(ports)) {
        ports[n++] = p.port_num;
        usb_device_info_t pi;
        if (usb_host_device_info(p.dev_hdl, &pi) != ESP_OK) {
            break;
        }
        p = pi.parent;
    }
    size_t o = (size_t)snprintf(out, cap, "1-1");
    for (int i = n - 1; i >= 0 && o < cap; i--) {
        o += (size_t)snprintf(out + o, cap - o, ".%u", ports[i]);
    }
}

// ---- channel accounting ----

// The library logs "No more HCD channels available" when a device cannot
// even get its control pipe (hubs take two channels each, every device one
// for its control endpoint). Such a device never reaches us, so count those
// messages to tell the user.
static volatile int no_channel_events;
static volatile int tt_events;
static vprintf_like_t prev_vprintf;

static int log_hook(const char *fmt, va_list ap)
{
    if (strstr(fmt, "No more HCD channels") != NULL) {
        no_channel_events++;
    } else if (strstr(fmt, "transaction translator") != NULL) {
        // A full or low speed device behind a high speed hub (hub.c).
        tt_events++;
    }
    return prev_vprintf(fmt, ap);
}

int ub_usbhost_lost_devices(void) { return no_channel_events; }
int ub_usbhost_tt_refused(void) { return tt_events; }
int ub_usbhost_channels(void) { return HOST_CHANNELS; }

static int port_high_speed;
int ub_usbhost_high_speed(void) { return port_high_speed; }

// Full speed mode on the P4's high speed port: HCFG.FSLSSupp makes the core
// skip the high speed handshake at port reset, so everything on the port,
// the board's hub included, runs at full speed. ESP-IDF sets the frame
// interval (HFIR) only for its full speed PHY; on the UTMI PHY the core
// would keep a high speed microframe interval, and transfers never finish.
// So, as Linux's dwc2 driver does, HFIR is set to 1 ms of PHY clocks once
// the port is enabled. The core keeps FSLSSupp until a soft reset, which
// the host library does when it recovers the port, so a small task watches
// both (every millisecond: the first transfer follows the port reset within
// a few).
#if CONFIG_IDF_TARGET_ESP32P4
static void force_full_speed(void)
{
    if (!port_high_speed && !USB_DWC_HS.hcfg_reg.fslssupp) {
        USB_DWC_HS.hcfg_reg.fslssupp = 1;
    }
}

static void fs_task(void *arg)
{
    (void)arg;
    int logged = 0;
    for (;;) {
        force_full_speed();
        // HPRT is only read: writing it back would clear its enable bit.
        usb_dwc_hprt_reg_t hprt = {.val = USB_DWC_HS.hprt_reg.val};
        if (hprt.prtena && hprt.prtspd == 1) { // enabled, full speed
            // UTMI+ at 16 bits runs at 30 MHz, at 8 bits at 60 MHz.
            uint32_t want = (USB_DWC_HS.gusbcfg_reg.phyif ? 30000u : 60000u) - 1u;
            usb_dwc_hfir_reg_t hfir = {.val = USB_DWC_HS.hfir_reg.val};
            if (hfir.frint != want) {
                uint32_t was = hfir.frint;
                hfir.frint = want;
                USB_DWC_HS.hfir_reg.val = hfir.val;
                if (logged < 3) {
                    logged++;
                    UB_LOGI("usb: full speed port: frame interval %u set to %u PHY clocks", (unsigned)was,
                            (unsigned)want);
                }
            }
        }
        vTaskDelay(1);
    }
}
#endif

// Not done: skipping devices with nothing to share (a USB-C dock's billboard
// device) through the enumeration filter would save a channel, but on IDF
// 5.5.6 aborting an enumeration behind an external hub stops the hub driver
// from enumerating anything after it.

static const char *speed_name(int s) { return s == UB_SPEED_LOW ? "low" : s == UB_SPEED_FULL ? "full" : "high"; }

static void device_arrived(uh_t *u, uint8_t addr)
{
    usb_device_handle_t dev;
    if (usb_host_device_open(u->client, addr, &dev) != ESP_OK) {
        UB_LOGW("usb: cannot open device at address %u", addr);
        return;
    }
    const usb_device_desc_t *dd;
    const usb_config_desc_t *cd;
    usb_device_info_t di;
    if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK || usb_host_get_active_config_descriptor(dev, &cd) != ESP_OK ||
        usb_host_device_info(dev, &di) != ESP_OK) {
        UB_LOGW("usb: device at address %u gave no descriptors", addr);
        usb_host_device_close(u->client, dev);
        return;
    }
    lock(u);
    udev_t *d = NULL;
    for (int i = 0; i < MAX_DEVS && d == NULL; i++) {
        if (!u->d[i].used) {
            d = &u->d[i];
        }
    }
    if (d == NULL) {
        unlock(u);
        UB_LOGW("usb: too many devices, %04x:%04x ignored", dd->idVendor, dd->idProduct);
        usb_host_device_close(u->client, dev);
        return;
    }
    memset(d, 0, sizeof(*d));
    d->uh = u;
    d->used = 1;
    d->addr = addr;
    d->dev = dev;
    d->is_hub = dd->bDeviceClass == 0x09; // hub class
    ub_usb_device_t *r = &d->info.dev;
    make_busid(u, &di, r->busid, sizeof(r->busid));
    snprintf(r->path, sizeof(r->path), PATH_PREFIX "%s", r->busid);
    r->busnum = 1;
    r->devnum = di.dev_addr;
    r->speed = di.speed == USB_SPEED_LOW ? UB_SPEED_LOW : di.speed == USB_SPEED_FULL ? UB_SPEED_FULL : UB_SPEED_HIGH;
    r->id_vendor = dd->idVendor;
    r->id_product = dd->idProduct;
    r->bcd_device = dd->bcdDevice;
    r->dev_class = dd->bDeviceClass;
    r->dev_subclass = dd->bDeviceSubClass;
    r->dev_protocol = dd->bDeviceProtocol;
    r->config_value = cd->bConfigurationValue;
    r->num_configs = dd->bNumConfigurations;
    parse_config(d, cd);
    utf16_to_str(di.str_desc_manufacturer, d->info.manufacturer, sizeof(d->info.manufacturer));
    utf16_to_str(di.str_desc_product, d->info.product, sizeof(d->info.product));
    utf16_to_str(di.str_desc_serial_num, d->info.serial, sizeof(d->info.serial));
    d->mps0 = dd->bMaxPacketSize0;
    unlock(u);
    UB_LOGI("usb: %s %s %04x:%04x %s %s (%s speed, %d interfaces, address %u)", d->is_hub ? "hub" : "device", r->busid,
            r->id_vendor, r->id_product, d->info.manufacturer, d->info.product, speed_name(r->speed),
            r->num_interfaces, addr);
}

static void device_left(uh_t *u, usb_device_handle_t h)
{
    lock(u);
    udev_t *d = by_handle(u, h);
    if (d == NULL) {
        unlock(u);
        return;
    }
    UB_LOGI("usb: %s %s %04x:%04x gone", d->is_hub ? "hub" : "device", d->info.dev.busid, d->info.dev.id_vendor,
            d->info.dev.id_product);
    if (d->is_hub) {
        UB_LOGI("usb: (a hub going takes its devices with it: unplugged, or a power fault on the port)");
    }
    if (d->open) {
        // The session ends; close() releases and closes the handle.
        d->gone = 1;
        if (d->done) {
            d->done(d->done_arg, NULL);
        }
        unlock(u);
        return;
    }
    d->used = 0;
    d->dev = NULL;
    unlock(u);
    usb_host_device_close(u->client, h);
}

static void client_event(const usb_host_client_event_msg_t *msg, void *arg)
{
    uh_t *u = arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV && u->nnew < EVQ) {
        u->new_q[u->nnew++] = msg->new_dev.address;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE && u->ngone < EVQ) {
        u->gone_q[u->ngone++] = msg->dev_gone.dev_hdl;
    }
}

static void client_task(void *arg)
{
    uh_t *u = arg;
    for (;;) {
        usb_host_client_handle_events(u->client, portMAX_DELAY);
        // Gone first: an address can be reused by a new device right away.
        for (int i = 0; i < u->ngone; i++) {
            device_left(u, u->gone_q[i]);
        }
        u->ngone = 0;
        for (int i = 0; i < u->nnew; i++) {
            device_arrived(u, u->new_q[i]);
        }
        u->nnew = 0;
    }
}

static void lib_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

// ---- backend operations ----

static int uh_list(ub_backend_t *b, ub_devinfo_t *out, int max)
{
    uh_t *u = (uh_t *)b;
    lock(u);
    int n = 0;
    for (int i = 0; i < MAX_DEVS && n < max; i++) {
        udev_t *d = &u->d[i];
        if (d->used && !d->is_hub && !d->gone) {
            out[n] = d->info;
            snprintf(out[n].unavailable, sizeof(out[n].unavailable), "%s", d->reason);
            n++;
        }
    }
    unlock(u);
    return n;
}

static void release_all(uh_t *u, udev_t *d, usb_device_handle_t dev, uint32_t claimed)
{
    for (int i = 0; i < d->nifaces; i++) {
        if (claimed & (1u << i)) {
            usb_host_interface_release(u->client, dev, d->ifaces[i]);
        }
    }
}

static int uh_open(ub_backend_t *b, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg, void **h)
{
    uh_t *u = (uh_t *)b;
    lock(u);
    udev_t *d = NULL;
    for (int i = 0; i < MAX_DEVS; i++) {
        if (u->d[i].used && !u->d[i].is_hub && !u->d[i].gone && strcmp(busid, u->d[i].info.dev.busid) == 0) {
            d = &u->d[i];
        }
    }
    if (d == NULL) {
        unlock(u);
        return UB_ST_NODEV;
    }
    if (d->open) {
        unlock(u);
        return UB_ST_DEV_BUSY;
    }
    d->open = 1; // reserved while claiming
    d->closing = 0;
    usb_device_handle_t dev = d->dev;
    unlock(u);
    // Every endpoint of a claimed interface takes one of the 8 host channels
    // until release. Interfaces with isochronous endpoints are not claimed
    // (not supported yet; e.g. Bluetooth SCO audio).
    uint32_t claimed = 0;
    esp_err_t err = ESP_OK;
    int failed_if = -1;
    for (int i = 0; i < d->nifaces; i++) {
        if (d->has_iso[i]) {
            continue;
        }
        err = usb_host_interface_claim(u->client, dev, d->ifaces[i], 0);
        if (err != ESP_OK) {
            failed_if = d->ifaces[i];
            break;
        }
        claimed |= 1u << i;
    }
    lock(u);
    if (err != ESP_OK) {
        d->open = 0;
        if (err == ESP_ERR_NOT_SUPPORTED) {
            snprintf(d->reason, sizeof(d->reason), "%s", REASON_CHANNELS);
        } else {
            snprintf(d->reason, sizeof(d->reason), "the ESP cannot set it up (interface %d: %s)", failed_if,
                     esp_err_to_name(err));
        }
        UB_LOGW("usb: %s: %s", busid, d->reason);
        unlock(u);
        release_all(u, d, dev, claimed);
        return UB_ST_DEV_ERR;
    }
    for (int i = 0; i < d->nifaces; i++) {
        d->alt[i] = 0;
    }
    d->claimed = claimed;
    d->reason[0] = 0;
    d->done = done;
    d->done_arg = arg;
    d->flushing = 0;
    *info = d->info;
    *h = d;
    unlock(u);
    return UB_ST_OK;
}

static int uh_ep_type(ub_backend_t *b, void *h, uint8_t ep, uint8_t dir)
{
    uh_t *u = (uh_t *)b;
    udev_t *d = h;
    lock(u);
    const ep_t *e = find_ep(d, (uint8_t)(ep | (dir == UB_DIR_IN ? 0x80 : 0)));
    int t = e ? e->type : -1;
    unlock(u);
    return t;
}

static void remove_rec(udev_t *d, rec_t *r)
{
    for (rec_t **pp = &d->inflight; *pp; pp = &(*pp)->next) {
        if (*pp == r) {
            *pp = r->next;
            d->ninflight--;
            return;
        }
    }
}

static int round_up(int n, int m) { return m > 0 && n % m ? n + (m - n % m) : n; }

// Sets up the next chunk of a bulk or interrupt URB in r->xfer. Lock held.
static void prepare_chunk(udev_t *d, rec_t *r)
{
    ub_urb_t *urb = r->urb;
    usb_transfer_t *x = r->xfer;
    int left = urb->length - r->offset;
    int n = left < CHUNK ? left : CHUNK;
    if (urb->dir == UB_DIR_IN) {
        const ep_t *e = find_ep(d, r->epaddr);
        int mps = e && e->mps ? e->mps : 64;
        n = round_up(n > 0 ? n : mps, mps);
        if (n > (int)x->data_buffer_size) {
            n = (int)x->data_buffer_size - (int)x->data_buffer_size % mps;
        }
    } else if (n > 0) {
        memcpy(x->data_buffer, urb->buf + r->offset, (size_t)n);
    }
    int last = r->offset + (urb->dir == UB_DIR_IN ? n : (n > 0 ? n : 0)) >= urb->length;
    x->flags = (urb->dir == UB_DIR_OUT && last && (urb->transfer_flags & UB_URB_ZERO_PACKET)) ? USB_TRANSFER_FLAG_ZERO_PACK : 0;
    x->num_bytes = n;
    r->num_bytes = n;
}

// Reports a finished URB. Lock held.
static void finish(udev_t *d, rec_t *r, int32_t status)
{
    usb_transfer_t *x = r->xfer;
    ub_urb_t *urb = r->urb;
    remove_rec(d, r);
    if (!r->orphan) {
        int actual;
        if (r->control) {
            actual = x->actual_num_bytes - 8;
            if (actual < 0) {
                actual = 0;
            }
            if (urb->dir == UB_DIR_IN) {
                if (actual > urb->length) {
                    actual = urb->length;
                    if (status == 0) {
                        status = -UB_LINUX_EOVERFLOW;
                    }
                }
                memcpy(urb->buf, x->data_buffer + 8, (size_t)actual);
            } else if (actual > urb->length) {
                actual = urb->length;
            }
        } else {
            actual = r->offset; // chunks are copied as they arrive
        }
        if (status == 0 && urb->dir == UB_DIR_IN && actual < urb->length && (urb->transfer_flags & UB_URB_SHORT_NOT_OK)) {
            status = -UB_LINUX_EREMOTEIO;
        }
        if (d->closing) {
            status = -UB_LINUX_ESHUTDOWN;
        }
        urb->status = status;
        urb->actual_length = actual;
        urb->error_count = 0;
        if (d->done) {
            d->done(d->done_arg, urb);
        }
    }
    usb_host_transfer_free(x);
    free(r);
}

static void xfer_cb(usb_transfer_t *x)
{
    rec_t *r = x->context;
    udev_t *d = r->d;
    uh_t *u = d->uh;
    lock(u);
    if (x->status == USB_TRANSFER_STATUS_CANCELED && !r->unlinked && !r->orphan && !d->closing && !r->control) {
        // Flushed because another URB on this endpoint was unlinked (the
        // library cannot cancel one transfer): run it again.
        if (d->flushing & (1u << ep_index(r->epaddr))) {
            r->deferred = 1;
            unlock(u);
            return;
        }
        x->num_bytes = r->num_bytes;
        if (usb_host_transfer_submit(x) == ESP_OK) {
            unlock(u);
            return;
        }
    }
    int32_t status = map_status(x->status);
    if (!r->control && !r->orphan) {
        // Take in this chunk, then go on with the next one if the URB wants
        // more and the device did not end it (short packet).
        ub_urb_t *urb = r->urb;
        int got = x->actual_num_bytes;
        int room = urb->length - r->offset;
        if (urb->dir == UB_DIR_IN) {
            int n = got < room ? got : room;
            if (n > 0) {
                memcpy(urb->buf + r->offset, x->data_buffer, (size_t)n);
            }
            if (got > room && status == 0) {
                status = -UB_LINUX_EOVERFLOW;
            }
            r->offset += n;
        } else {
            r->offset += got < room ? got : room;
        }
        int more = status == 0 && !r->unlinked && !d->closing && r->offset < urb->length && got == r->num_bytes;
        if (more) {
            prepare_chunk(d, r);
            if (usb_host_transfer_submit(x) == ESP_OK) {
                unlock(u);
                return;
            }
            status = -UB_LINUX_EPROTO;
        }
    }
    finish(d, r, status);
    unlock(u);
}

// Completes a URB without a transfer. Lock held.
static void complete_now(udev_t *d, ub_urb_t *urb, int32_t status, int32_t actual)
{
    urb->status = status;
    urb->actual_length = actual;
    urb->error_count = 0;
    d->done(d->done_arg, urb);
}

// Clears a halted endpoint on the host side (after a STALL, or before a
// CLEAR_FEATURE(ENDPOINT_HALT) is passed to the device); also resets its
// data toggle. Lock not held.
static void reset_endpoint(usb_device_handle_t dev, uint8_t addr)
{
    usb_host_endpoint_halt(dev, addr);
    usb_host_endpoint_flush(dev, addr);
    usb_host_endpoint_clear(dev, addr);
}

// Is this endpoint's interface claimed (so it has a pipe)?
static int ep_claimed(udev_t *d, const ep_t *e)
{
    for (int i = 0; i < d->nifaces; i++) {
        if (d->ifaces[i] == e->iface) {
            return (d->claimed >> i) & 1;
        }
    }
    return 0;
}

static int uh_submit(ub_backend_t *b, void *h, ub_urb_t *urb)
{
    uh_t *u = (uh_t *)b;
    udev_t *d = h;
    lock(u);
    if (!d->open || d->gone || d->closing) {
        unlock(u);
        return -UB_LINUX_ENODEV;
    }
    usb_device_handle_t dev = d->dev;
    int control = urb->type == UB_EP_CONTROL;
    uint8_t addr = (uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0));
    const ep_t *e = control ? NULL : find_ep(d, addr);
    if (!control && e == NULL) {
        unlock(u);
        return -UB_LINUX_EPIPE;
    }
    if (urb->type == UB_EP_ISO || (!control && !ep_claimed(d, e))) {
        unlock(u);
        return -UB_LINUX_EINVAL; // isochronous: not supported yet
    }
    if (control) {
        const uint8_t *s = urb->setup;
        uint8_t rt = s[0], req = s[1];
        uint16_t value = (uint16_t)(s[2] | s[3] << 8), index = (uint16_t)(s[4] | s[5] << 8);
        if (rt == 0x00 && req == 9) {
            // SET_CONFIGURATION: the library chose the configuration when it
            // enumerated the device; accept that one (and 0, on detach).
            int ok = value == 0 || value == d->info.dev.config_value;
            if (!ok) {
                UB_LOGW("usb: SET_CONFIGURATION %u refused (configuration %u is active)", value,
                        d->info.dev.config_value);
            }
            complete_now(d, urb, ok ? 0 : -UB_LINUX_EPIPE, 0);
            unlock(u);
            return 0;
        }
        if (rt == 0x23 && req == 3 && value == 4) {
            // Port reset from vhci: the device keeps its address and
            // configuration, which is what the peer sets up again anyway.
            complete_now(d, urb, 0, 0);
            unlock(u);
            return 0;
        }
        if (rt == 0x02 && req == 1 && value == 0 && find_ep(d, (uint8_t)index)) {
            // CLEAR_FEATURE(ENDPOINT_HALT): reset the host side pipe too.
            unlock(u);
            reset_endpoint(dev, (uint8_t)index);
            lock(u);
        }
        if (rt == 0x01 && req == 11) {
            // SET_INTERFACE: only alternate setting 0 is claimed for now; the
            // device resets the interface's data toggles, so do the same.
            for (int i = 0; i < d->nifaces; i++) {
                if (d->ifaces[i] != index) {
                    continue;
                }
                if (value != d->alt[i]) {
                    UB_LOGW("usb: alternate setting %u of interface %u not supported yet", value, index);
                    complete_now(d, urb, -UB_LINUX_EPIPE, 0);
                    unlock(u);
                    return 0;
                }
                if ((d->claimed >> i) & 1) {
                    uint8_t list[MAX_EPS];
                    int nl = 0;
                    for (int k = 0; k < d->neps; k++) {
                        if (d->eps[k].iface == index) {
                            list[nl++] = d->eps[k].addr;
                        }
                    }
                    unlock(u);
                    for (int k = 0; k < nl; k++) {
                        reset_endpoint(dev, list[k]);
                    }
                    lock(u);
                }
            }
        }
    }
    int mps = control ? (d->mps0 ? d->mps0 : 64) : (e->mps ? e->mps : 64);
    int size;
    if (control) {
        // Room for the setup packet; IN lengths rounded up to the packet size.
        int data = urb->dir == UB_DIR_IN ? round_up(urb->length, mps) : urb->length;
        size = 8 + data;
    } else {
        int len = urb->length < CHUNK ? urb->length : CHUNK;
        size = urb->dir == UB_DIR_IN ? round_up(len > 0 ? len : mps, mps) : (len > 0 ? len : 1);
    }
    usb_transfer_t *x;
    if (usb_host_transfer_alloc((size_t)size, 0, &x) != ESP_OK) {
        unlock(u);
        return -UB_LINUX_ENOMEM;
    }
    rec_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        usb_host_transfer_free(x);
        unlock(u);
        return -UB_LINUX_ENOMEM;
    }
    r->d = d;
    r->urb = urb;
    r->xfer = x;
    r->epaddr = control ? 0 : addr;
    r->control = control;
    x->device_handle = dev;
    x->bEndpointAddress = control ? 0 : addr;
    x->callback = xfer_cb;
    x->context = r;
    x->timeout_ms = 0;
    if (control) {
        memcpy(x->data_buffer, urb->setup, 8);
        if (urb->dir == UB_DIR_OUT && urb->length > 0) {
            memcpy(x->data_buffer + 8, urb->buf, (size_t)urb->length);
        }
        r->num_bytes = urb->dir == UB_DIR_IN ? size : 8 + urb->length;
        x->num_bytes = r->num_bytes;
        x->flags = 0;
    } else {
        prepare_chunk(d, r);
    }
    urb->backend_priv = r;
    r->next = d->inflight;
    d->inflight = r;
    d->ninflight++;
    esp_err_t err = control ? usb_host_transfer_submit_control(u->client, x) : usb_host_transfer_submit(x);
    if (err != ESP_OK && !control && err == ESP_ERR_INVALID_STATE) {
        // The endpoint halted after a STALL: clear it and try once more.
        unlock(u);
        reset_endpoint(dev, addr);
        lock(u);
        err = usb_host_transfer_submit(x);
    }
    if (err != ESP_OK) {
        remove_rec(d, r);
        unlock(u);
        usb_host_transfer_free(x);
        free(r);
        return -UB_LINUX_EPROTO;
    }
    unlock(u);
    return 0;
}

static void uh_unlink(ub_backend_t *b, void *h, ub_urb_t *urb)
{
    uh_t *u = (uh_t *)b;
    udev_t *d = h;
    lock(u);
    rec_t *r = NULL;
    for (rec_t *it = d->inflight; it; it = it->next) {
        if (it->urb == urb) {
            r = it;
            break;
        }
    }
    if (r == NULL || r->unlinked) {
        unlock(u); // already completed: nothing to cancel
        return;
    }
    r->unlinked = 1;
    if (r->control) {
        // Control transfers cannot be cancelled here; they finish quickly and
        // their result is reported in the RET_UNLINK.
        unlock(u);
        return;
    }
    uint8_t addr = r->epaddr;
    uint32_t bit = 1u << ep_index(addr);
    usb_device_handle_t dev = d->dev;
    d->flushing |= bit;
    unlock(u);
    // The library cancels every transfer queued on the endpoint; the others
    // come back as deferred and are submitted again below or in xfer_cb.
    reset_endpoint(dev, addr);
    lock(u);
    d->flushing &= ~bit;
    for (rec_t *it = d->inflight, *next; it; it = next) {
        next = it->next;
        if (it->deferred && it->epaddr == addr) {
            it->deferred = 0;
            it->xfer->num_bytes = it->num_bytes;
            if (usb_host_transfer_submit(it->xfer) != ESP_OK) {
                finish(d, it, -UB_LINUX_EPROTO);
            }
        }
    }
    unlock(u);
}

static void uh_close(ub_backend_t *b, void *h)
{
    uh_t *u = (uh_t *)b;
    udev_t *d = h;
    lock(u);
    if (!d->open) {
        unlock(u);
        return;
    }
    d->closing = 1;
    usb_device_handle_t dev = d->dev;
    int neps = 0;
    uint8_t eps[MAX_EPS];
    for (int i = 0; i < d->neps; i++) {
        if (d->eps[i].type != UB_EP_ISO && ep_claimed(d, &d->eps[i])) {
            eps[neps++] = d->eps[i].addr;
        }
    }
    // Deferred transfers are not on the bus: finish them now.
    for (rec_t *it = d->inflight, *next; it; it = next) {
        next = it->next;
        if (it->deferred) {
            finish(d, it, -UB_LINUX_ESHUTDOWN);
        }
    }
    int gone = d->gone;
    unlock(u);
    if (!gone) {
        for (int i = 0; i < neps; i++) {
            reset_endpoint(dev, eps[i]);
        }
    }
    for (int waited = 0; waited < CLOSE_WAIT_MS; waited += 10) {
        lock(u);
        int left = d->ninflight;
        unlock(u);
        if (left == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    lock(u);
    // Anything still out (a control transfer the device never answers) must
    // not touch the session's URBs once we return.
    for (rec_t *it = d->inflight; it; it = it->next) {
        it->orphan = 1;
        it->urb->status = -UB_LINUX_ESHUTDOWN;
        d->done(d->done_arg, it->urb);
    }
    d->done = NULL;
    uint32_t claimed = d->claimed;
    d->claimed = 0;
    gone = d->gone;
    unlock(u);
    release_all(u, d, dev, claimed);
    lock(u);
    d->open = 0;
    // Channels came free: devices refused for lack of them may try again.
    for (int i = 0; i < MAX_DEVS; i++) {
        if (u->d[i].used && strcmp(u->d[i].reason, REASON_CHANNELS) == 0) {
            u->d[i].reason[0] = 0;
        }
    }
    if (gone) {
        d->used = 0;
        d->dev = NULL;
        d->gone = 0;
    }
    unlock(u);
    if (gone) {
        usb_host_device_close(u->client, dev);
    }
}

static const ub_backend_ops_t uh_ops = {
    .list = uh_list,
    .open = uh_open,
    .ep_type = uh_ep_type,
    .submit = uh_submit,
    .unlink = uh_unlink,
    .close = uh_close,
};

ub_backend_t *ub_usbhost_start(int high_speed)
{
    static uh_t *u;
    if (u) {
        return &u->base;
    }
    u = calloc(1, sizeof(*u));
    if (u == NULL) {
        return NULL;
    }
    u->base.ops = &uh_ops;
    u->base.ctx = u;
    u->lock = xSemaphoreCreateRecursiveMutex();
    prev_vprintf = esp_log_set_vprintf(log_hook);
#if CONFIG_UB_USB_DEBUG_LOG
    static const char *const tags[] = {"USB HOST", "USBH", "HUB", "ENUM", "EXT_HUB", "EXT_PORT", "HCD DWC", "usb_phy"};
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
        esp_log_level_set(tags[i], ESP_LOG_DEBUG);
    }
#endif
#if CONFIG_IDF_TARGET_ESP32P4
    port_high_speed = high_speed != 0;
#else
    (void)high_speed; // the S3's port is full speed only
    port_high_speed = 0;
#endif
    usb_host_config_t hc = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
#if CONFIG_IDF_TARGET_ESP32P4
        // Powered below, once the speed is set.
        .root_port_unpowered = true,
#endif
    };
    if (usb_host_install(&hc) != ESP_OK) {
        UB_LOGE("usb: host library install failed");
        return NULL;
    }
#if CONFIG_IDF_TARGET_ESP32P4
    if (!port_high_speed) {
        force_full_speed();
        xTaskCreatePinnedToCore(fs_task, "usb_fs", 4096, NULL, 12, NULL, 0);
    }
    if (usb_host_lib_set_root_port_power(true) != ESP_OK) {
        UB_LOGE("usb: cannot power the USB port");
        return NULL;
    }
#endif
    xTaskCreatePinnedToCore(lib_task, "usb_lib", 4096, NULL, 10, NULL, 0);
    usb_host_client_config_t cc = {
        .is_synchronous = false,
        .max_num_event_msg = EVQ,
        .async = {.client_event_callback = client_event, .callback_arg = u},
    };
    if (usb_host_client_register(&cc, &u->client) != ESP_OK) {
        UB_LOGE("usb: client register failed");
        return NULL;
    }
    xTaskCreatePinnedToCore(client_task, "usb_client", 6144, u, 9, NULL, 0);
#if CONFIG_IDF_TARGET_ESP32P4
    UB_LOGI("usb: host ready on the high speed port, running at %s speed (hubs supported), waiting for devices",
            port_high_speed ? "high" : "full");
#else
    UB_LOGI("usb: host ready (hubs supported), waiting for devices");
#endif
    return &u->base;
}
