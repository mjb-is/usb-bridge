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
    int placed;           // bus id known (see place_all); not listed before
    uint8_t hub_port;     // port on its hub (0: the board's own port)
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
    int ninflight;        // records in inflight, orphans included
    int norphans;         // of those, left by an ended session (never answered)
    uint32_t flushing;    // bit per endpoint index being flushed
    int iso_told;         // the isochronous refusal was logged in this session
    int bot_busy;         // a storage command was sent and its status not yet read
};

typedef struct uh {
    ub_backend_t base;
    SemaphoreHandle_t lock;
    usb_host_client_handle_t client;
    udev_t d[MAX_DEVS];
    int restarts;         // port restarts in a row without a device answering again
    // A port restart is claimed (restart_port, or the P4 watchdog's cycle):
    // opens wait, and nobody else switches the port. Set and cleared by its
    // owner only, under the lock; cleared before port_mx is given back.
    int restarting;
    unsigned port_cycles; // port switched off and on, by anyone (under the lock)
    // Held by whoever may switch the port or use the watchdog's hub handles:
    // restart_port, and the P4's stuck setup watchdog for each scan.
    SemaphoreHandle_t port_mx;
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
//
// The USB Host Library (esp-usb 1.6.1, IDF-10023) leaves the parent handle
// NULL for every device and keeps only the port number on the parent hub:
// 0 on the board's own port, 1 and up behind a hub. So a device behind a hub
// is not named here; place_all finds its hub by asking the hubs. Returns 1
// when the bus id is known.
static int make_busid(uh_t *u, const usb_device_info_t *di, char *out, size_t cap)
{
    (void)u;
    if (di->parent.dev_hdl == NULL && di->parent.port_num != 0) {
        out[0] = 0;
        return 0;
    }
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
    return 1;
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

// Given when a device behind a hub arrives: the hub task names it at once.
static SemaphoreHandle_t place_sem;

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
    d->hub_port = di.parent.port_num;
    d->placed = make_busid(u, &di, r->busid, sizeof(r->busid));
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
    int placed = d->placed;
    unlock(u);
    char where[sizeof(r->busid) + 20];
    if (placed) {
        snprintf(where, sizeof(where), "%s", r->busid);
    } else {
        snprintf(where, sizeof(where), "on port %u of a hub", (unsigned)di.parent.port_num);
    }
    UB_LOGI("usb: %s %s %04x:%04x %s %s (%s speed, %d interfaces, address %u)", d->is_hub ? "hub" : "device", where,
            r->id_vendor, r->id_product, d->info.manufacturer, d->info.product, speed_name(r->speed),
            r->num_interfaces, addr);
    if (!placed) {
        xSemaphoreGive(place_sem); // place_all names it
    }
}

// Hubs the hub task has opened (the host library never reports hubs to
// clients, so it finds them by address). Under the table lock. Only a holder
// of port_mx (the hub task's scan, restart_port) opens or closes them, so the
// task never asks a hub through a handle closed under it and nothing closes
// one twice; a hub that went is only marked here and closed by the next scan.
#define MAX_HUBS 6
static struct {
    usb_device_handle_t dev;
    uint8_t addr;
    uint8_t gone;   // reported gone: close it at the next scan
    uint8_t port;   // port on its own hub (0: the board's own port)
    uint8_t placed; // busid known
    char busid[sizeof(((ub_usb_device_t *)0)->busid)];
} hubc[MAX_HUBS];

// Closes the watchdog's hub handles: every one (all), or those gone. With
// port_mx held.
static void close_hubs(uh_t *u, int all)
{
    for (int i = 0; i < MAX_HUBS; i++) {
        lock(u);
        usb_device_handle_t h = hubc[i].dev;
        int go = h != NULL && (all || hubc[i].gone);
        if (go) {
            hubc[i].dev = NULL;
            hubc[i].gone = 0;
        }
        uint8_t addr = hubc[i].addr;
        unlock(u);
        if (go) {
            esp_err_t e = usb_host_device_close(u->client, h);
            UB_LOGI("usb: hub task let go of the hub at address %u (%s)", addr, esp_err_to_name(e));
        }
    }
}

static void device_left(uh_t *u, usb_device_handle_t h)
{
    lock(u);
    udev_t *d = by_handle(u, h);
    if (d == NULL) {
        for (int i = 0; i < MAX_HUBS; i++) {
            if (hubc[i].dev == h) {
                hubc[i].gone = 1; // a hub the hub task had open: it closes it
                UB_LOGI("usb: hub at address %u gone", hubc[i].addr);
                break;
            }
        }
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

// ---- hub task: bus ids behind hubs, and the stuck setup watchdog (P4) ----
//
// Every 2 s, and at once when a device arrives behind a hub, the task opens
// the hubs it has not opened yet and names what is behind them (place_all).
//
// Stuck setup watchdog, P4 only. On the Waveshare board a USB 2 drive behind the hub, with the hub at full
// speed, sometimes never answers the first request of its setup (about one
// start in two). The host library has no timeout there and sets up one
// device at a time, so every port after it stays dark too. This task asks
// each hub for its ports' status every 2 s; a port with a device connected
// and enabled but nothing set up behind it for 6 s is stuck, and the USB
// port is powered off and on again, so everything is set up afresh. At
// most 4 tries in a row; a scan without a stuck port starts the count
// again.

typedef struct {
    SemaphoreHandle_t done;
    int status;
    uint8_t data[8];
} wd_req_t;

static wd_req_t wd_q; // static: a transfer that never finishes may still write here

static void wd_cb(usb_transfer_t *x)
{
    wd_req_t *q = x->context;
    int n = x->actual_num_bytes - 8;
    q->status = x->status;
    memset(q->data, 0, sizeof(q->data));
    if (n > 0) {
        memcpy(q->data, x->data_buffer + 8, n > 8 ? 8 : (size_t)n);
    }
    usb_host_transfer_free(x);
    xSemaphoreGive(q->done);
}

// One control IN request to a hub (up to 8 bytes into wd_q.data): 0 or -1.
static int wd_ctrl(uh_t *u, usb_device_handle_t dev, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len)
{
    usb_transfer_t *x;
    if (usb_host_transfer_alloc(8 + 64, 0, &x) != ESP_OK) {
        return -1;
    }
    uint8_t *s = x->data_buffer;
    s[0] = rt;
    s[1] = req;
    s[2] = (uint8_t)val;
    s[3] = (uint8_t)(val >> 8);
    s[4] = (uint8_t)idx;
    s[5] = (uint8_t)(idx >> 8);
    s[6] = (uint8_t)len;
    s[7] = (uint8_t)(len >> 8);
    x->num_bytes = 8 + 64; // IN: rounded up to the hub's packet size
    x->device_handle = dev;
    x->bEndpointAddress = 0;
    x->callback = wd_cb;
    x->context = &wd_q;
    x->timeout_ms = 0;
    xSemaphoreTake(wd_q.done, 0);
    if (usb_host_transfer_submit_control(u->client, x) != ESP_OK) {
        usb_host_transfer_free(x);
        return -1;
    }
    if (xSemaphoreTake(wd_q.done, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return -1; // still with the library, which frees it in wd_cb
    }
    return wd_q.status == USB_TRANSFER_STATUS_COMPLETED ? 0 : -1;
}

// Opens the hubs on the bus that are not open yet (into hubc).
static void wd_find_hubs(uh_t *u)
{
    uint8_t addrs[16];
    int n = 0;
    if (usb_host_device_addr_list_fill(sizeof(addrs), addrs, &n) != ESP_OK) {
        return;
    }
    for (int a = 0; a < n; a++) {
        int known = 0;
        lock(u);
        for (int i = 0; i < MAX_DEVS; i++) {
            known |= u->d[i].used && u->d[i].addr == addrs[a];
        }
        for (int i = 0; i < MAX_HUBS; i++) {
            known |= hubc[i].dev != NULL && hubc[i].addr == addrs[a];
        }
        unlock(u);
        if (known) {
            continue;
        }
        usb_device_handle_t h;
        if (usb_host_device_open(u->client, addrs[a], &h) != ESP_OK) {
            continue;
        }
        const usb_device_desc_t *dd;
        usb_device_info_t di;
        int keep = 0;
        if (usb_host_get_device_descriptor(h, &dd) == ESP_OK && dd->bDeviceClass == 0x09 &&
            usb_host_device_info(h, &di) == ESP_OK) {
            lock(u);
            for (int i = 0; i < MAX_HUBS && !keep; i++) {
                if (hubc[i].dev == NULL) {
                    hubc[i].dev = h;
                    hubc[i].addr = addrs[a];
                    hubc[i].port = di.parent.port_num;
                    hubc[i].placed = (uint8_t)make_busid(u, &di, hubc[i].busid, sizeof(hubc[i].busid));
                    keep = 1;
                }
            }
            unlock(u);
        }
        if (!keep) {
            usb_host_device_close(u->client, h);
        }
    }
}

// One control request to a hub with no data stage (SET_FEATURE and the like): 0 or -1.
static int wd_ctrl_nodata(uh_t *u, usb_device_handle_t dev, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx)
{
    usb_transfer_t *x;
    if (usb_host_transfer_alloc(8, 0, &x) != ESP_OK) {
        return -1;
    }
    uint8_t *s = x->data_buffer;
    s[0] = rt;
    s[1] = req;
    s[2] = (uint8_t)val;
    s[3] = (uint8_t)(val >> 8);
    s[4] = (uint8_t)idx;
    s[5] = (uint8_t)(idx >> 8);
    s[6] = 0;
    s[7] = 0;
    x->num_bytes = 8;
    x->device_handle = dev;
    x->bEndpointAddress = 0;
    x->callback = wd_cb;
    x->context = &wd_q;
    x->timeout_ms = 0;
    xSemaphoreTake(wd_q.done, 0);
    if (usb_host_transfer_submit_control(u->client, x) != ESP_OK) {
        usb_host_transfer_free(x);
        return -1;
    }
    if (xSemaphoreTake(wd_q.done, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return -1; // still with the library, which frees it in wd_cb
    }
    return wd_q.status == USB_TRANSFER_STATUS_COMPLETED ? 0 : -1;
}

// A device plugged into a running hub is reset by the host library the moment
// it connects, without the settle time USB asks for (about 100 ms). Some
// devices (a CSR Bluetooth adapter) then miss the first request; the library
// disables the port and waits for an unplug, so the device is never set up.
// At start the library waits for the hub's power first, which is why the same
// device is found then. So: a hub port with a device connected but the port
// disabled for about 2 s is reset here (SET_FEATURE PORT_RESET), by now well after
// the device settled; the library sees the reset finish and sets the device up
// as usual. Only that port is touched. At most 3 tries per plug in. With
// port_mx held.
static void retry_dead_ports(uh_t *u)
{
    static TickType_t since[MAX_HUBS][8];
    static uint8_t tries[MAX_HUBS][8];
    static usb_device_handle_t seen[MAX_HUBS];
    TickType_t now = xTaskGetTickCount();
    for (int i = 0; i < MAX_HUBS; i++) {
        char id[sizeof(hubc[0].busid)];
        lock(u);
        usb_device_handle_t h = hubc[i].placed ? hubc[i].dev : NULL;
        snprintf(id, sizeof(id), "%s", hubc[i].busid);
        unlock(u);
        if (h != seen[i]) { // another hub in this slot (or none): start afresh
            seen[i] = h;
            memset(since[i], 0, sizeof(since[i]));
            memset(tries[i], 0, sizeof(tries[i]));
        }
        if (h == NULL || wd_ctrl(u, h, 0xA0, 6, 0x2900, 0, 8) != 0) {
            continue; // hub descriptor: bNbrPorts is byte 2
        }
        int nports = wd_q.data[2];
        nports = nports < 1 ? 1 : nports > 7 ? 7 : nports;
        for (int p = 1; p <= nports; p++) {
            if (wd_ctrl(u, h, 0xA3, 0, 0, (uint16_t)p, 4) != 0) {
                continue; // GET_STATUS of the port
            }
            int status = wd_q.data[0] | wd_q.data[1] << 8;
            // Connected (bit 0), not enabled (bit 1), not in reset (bit 4).
            if ((status & 0x13) != 0x01) {
                since[i][p] = 0;
                if (!(status & 1) || (status & 2)) {
                    tries[i][p] = 0; // unplugged, or set up: a new plug in starts again
                }
                continue;
            }
            if (since[i][p] == 0) {
                since[i][p] = now;
                continue;
            }
            // 1.5 s: the next scan (every 2 s) after the first sighting.
            if (now - since[i][p] < pdMS_TO_TICKS(1500) || tries[i][p] >= 3) {
                continue;
            }
            tries[i][p]++;
            since[i][p] = 0;
            int r = wd_ctrl_nodata(u, h, 0x23, 3, 4, (uint16_t)p); // SET_FEATURE PORT_RESET
            UB_LOGW("usb: the device on %s.%d did not answer when it was plugged in: resetting that hub port "
                    "(try %d of 3)%s",
                    id, p, tries[i][p], r == 0 ? "" : ", the hub refused");
        }
    }
}

#if !CONFIG_IDF_TARGET_ESP32P4
// Clients hear nothing when a hub goes, and a handle still open keeps the
// library from freeing it: the board's port then stays dark until a restart.
// So each scan asks every open hub for its hub descriptor and lets go of one
// that does not answer; it is found again if it is back. (The P4's stuck
// setup check in wd_task does the same.) With port_mx held.
static void drop_gone_hubs(uh_t *u)
{
    for (int i = 0; i < MAX_HUBS; i++) {
        lock(u);
        usb_device_handle_t h = hubc[i].dev;
        uint8_t addr = hubc[i].addr;
        unlock(u);
        if (h == NULL || wd_ctrl(u, h, 0xA0, 6, 0x2900, 0, 8) == 0) {
            continue;
        }
        lock(u);
        int mine = hubc[i].dev == h;
        if (mine) {
            hubc[i].dev = NULL;
            hubc[i].gone = 0;
        }
        unlock(u);
        if (mine) {
            esp_err_t e = usb_host_device_close(u->client, h);
            UB_LOGI("usb: hub at address %u does not answer: let go of it (%s)", addr, esp_err_to_name(e));
        }
    }
}
#endif

// Whether a hub or device already has this bus id. Under the lock.
static int busid_taken(uh_t *u, const char *id)
{
    for (int k = 0; k < MAX_DEVS; k++) {
        if (u->d[k].used && u->d[k].placed && !u->d[k].gone && strcmp(u->d[k].info.dev.busid, id) == 0) {
            return 1;
        }
    }
    for (int k = 0; k < MAX_HUBS; k++) {
        if (hubc[k].dev != NULL && hubc[k].placed && strcmp(hubc[k].busid, id) == 0) {
            return 1;
        }
    }
    return 0;
}

// The bus id for something on port p of a hub: the first named hub with a
// device connected and enabled on port p and nothing named there yet. 1 when
// found. Asks the hubs (control requests), so never on the client task.
static int place_one(uh_t *u, uint8_t p, char *out, size_t cap)
{
    for (int i = 0; i < MAX_HUBS; i++) {
        char want[sizeof(hubc[0].busid)];
        lock(u);
        usb_device_handle_t h = hubc[i].placed ? hubc[i].dev : NULL;
        int fits = h != NULL && snprintf(want, sizeof(want), "%s.%u", hubc[i].busid, (unsigned)p) < (int)sizeof(want) &&
                   !busid_taken(u, want);
        unlock(u);
        if (!fits) {
            continue;
        }
        if (wd_ctrl(u, h, 0xA3, 0, 0, p, 4) != 0) {
            continue; // GET_STATUS of the port: no such port, or the hub went
        }
        int status = wd_q.data[0] | wd_q.data[1] << 8;
        if ((status & 3) == 3) { // connected and enabled
            snprintf(out, cap, "%s", want);
            return 1;
        }
    }
    return 0;
}

// Names the hubs and devices behind hubs that have no bus id yet, hubs
// first and in order of address (a hub is set up before what is behind it),
// until a round names nothing more. What has no hub to go on waits for the
// next scan. Only the hub task calls this, with port_mx held.
static void place_all(uh_t *u)
{
    for (int round = 0; round < 8; round++) {
        int named = 0;
        for (;;) { // hubs, lowest address first
            int best = -1;
            lock(u);
            for (int i = 0; i < MAX_HUBS; i++) {
                if (hubc[i].dev != NULL && !hubc[i].placed && hubc[i].port != 0 &&
                    (best < 0 || hubc[i].addr < hubc[best].addr)) {
                    best = i;
                }
            }
            uint8_t p = best >= 0 ? hubc[best].port : 0;
            unlock(u);
            char id[sizeof(hubc[0].busid)];
            if (best < 0 || !place_one(u, p, id, sizeof(id))) {
                break;
            }
            lock(u);
            hubc[best].placed = 1;
            snprintf(hubc[best].busid, sizeof(hubc[best].busid), "%s", id);
            unlock(u);
            UB_LOGI("usb: hub at address %u is %s", hubc[best].addr, id);
            named++;
        }
        for (int i = 0; i < MAX_DEVS; i++) {
            lock(u);
            udev_t *d = &u->d[i];
            int want = d->used && !d->placed && !d->gone;
            uint8_t p = d->hub_port, addr = d->addr;
            unlock(u);
            char id[sizeof(hubc[0].busid)];
            if (!want || !place_one(u, p, id, sizeof(id))) {
                continue;
            }
            lock(u);
            if (d->used && !d->placed && d->addr == addr) {
                snprintf(d->info.dev.busid, sizeof(d->info.dev.busid), "%s", id);
                snprintf(d->info.dev.path, sizeof(d->info.dev.path), PATH_PREFIX "%s", id);
                d->placed = 1;
                named++;
                UB_LOGI("usb: device %04x:%04x at address %u is %s", d->info.dev.id_vendor, d->info.dev.id_product,
                        addr, id);
            }
            unlock(u);
        }
        if (named == 0) {
            break;
        }
    }
}

static void wd_task(void *arg)
{
    uh_t *u = arg;
    wd_q.done = xSemaphoreCreateBinary();
#if CONFIG_IDF_TARGET_ESP32P4
    static TickType_t since[MAX_HUBS][8];
    int tries = 0;
#endif
    for (;;) {
        // Every 2 s, or at once for a device that needs naming.
        xSemaphoreTake(place_sem, pdMS_TO_TICKS(2000));
        // Each scan holds port_mx: restart_port neither switches the port
        // nor closes these hub handles meanwhile. While it does, skip.
        if (xSemaphoreTake(u->port_mx, 0) != pdTRUE) {
            continue;
        }
        close_hubs(u, 0); // hubs reported gone since the last scan
#if !CONFIG_IDF_TARGET_ESP32P4
        drop_gone_hubs(u);
#endif
        wd_find_hubs(u);
        place_all(u);
        retry_dead_ports(u);
#if !CONFIG_IDF_TARGET_ESP32P4
        xSemaphoreGive(u->port_mx);
    }
}
#else
        usb_device_handle_t hubs[MAX_HUBS] = {0};
        char ids[MAX_HUBS][sizeof(hubc[0].busid)];
        lock(u);
        for (int i = 0; i < MAX_HUBS; i++) {
            hubs[i] = hubc[i].placed ? hubc[i].dev : NULL; // not named yet: its ports wait
            snprintf(ids[i], sizeof(ids[i]), "%s", hubc[i].busid);
        }
        unlock(u);
        int stuck = 0;
        char stuck_id[sizeof(ids[0]) + 4] = "";
        TickType_t now = xTaskGetTickCount();
        for (int i = 0; i < MAX_HUBS; i++) {
            if (hubs[i] == NULL) {
                memset(since[i], 0, sizeof(since[i]));
                continue;
            }
            // Hub descriptor: bNbrPorts is byte 2.
            if (wd_ctrl(u, hubs[i], 0xA0, 6, 0x2900, 0, 8) != 0) {
                // Gone (unplugged, or the port went off): let go of it, so
                // the library can free it; it is found again if it is back.
                // (Only this scan closes it: port_mx is held.)
                lock(u);
                int mine = hubc[i].dev == hubs[i];
                if (mine) {
                    hubc[i].dev = NULL;
                    hubc[i].gone = 0;
                }
                unlock(u);
                if (mine) {
                    usb_host_device_close(u->client, hubs[i]);
                }
                memset(since[i], 0, sizeof(since[i]));
                continue;
            }
            int nports = wd_q.data[2];
            nports = nports < 1 ? 1 : nports > 7 ? 7 : nports;
            for (int p = 1; p <= nports; p++) {
                if (wd_ctrl(u, hubs[i], 0xA3, 0, 0, (uint16_t)p, 4) != 0) {
                    continue; // GET_STATUS of the port
                }
                int status = wd_q.data[0] | wd_q.data[1] << 8;
                char want[sizeof(ids[0]) + 4];
                snprintf(want, sizeof(want), "%s.%u", ids[i], (unsigned)(p & 7));
                int present = 0, full = 1;
                lock(u);
                for (int k = 0; k < MAX_DEVS; k++) {
                    if (u->d[k].used && strcmp(u->d[k].info.dev.busid, want) == 0) {
                        present = 1;
                    }
                    // Set up but not named yet (place_all): it may be this one.
                    if (u->d[k].used && !u->d[k].placed && u->d[k].hub_port == p) {
                        present = 1;
                    }
                    if (!u->d[k].used) {
                        full = 0;
                    }
                }
                for (int k = 0; k < MAX_HUBS; k++) {
                    present |= hubc[k].dev != NULL && strcmp(hubc[k].busid, want) == 0;
                    present |= hubc[k].dev != NULL && !hubc[k].placed && hubc[k].port == p;
                }
                unlock(u);
                if ((status & 3) == 3 && !present && !full) { // connected and enabled, nothing set up
                    if (since[i][p] == 0) {
                        since[i][p] = now;
                    } else if (now - since[i][p] >= pdMS_TO_TICKS(6000)) {
                        stuck = 1;
                        snprintf(stuck_id, sizeof(stuck_id), "%s", want);
                    }
                } else {
                    since[i][p] = 0;
                }
            }
        }
        if (!stuck) {
            // The count of tries starts again only when no port waits: right
            // after a restart the stuck port is not stuck long enough yet.
            int pending = 0;
            for (int i = 0; i < MAX_HUBS; i++) {
                for (int p = 0; p < 8; p++) {
                    pending |= since[i][p] != 0;
                }
            }
            if (!pending) {
                tries = 0;
            }
            goto done;
        }
        if (tries >= 4) {
            goto done; // gave up; a scan without a stuck port starts again
        }
        lock(u);
        if (u->restarting) {
            // restart_port has claimed the port and waits for this scan to
            // end: its restart sets everything up afresh as well.
            unlock(u);
            goto done;
        }
        u->restarting = 1; // ours now: sessions wait to open
        unlock(u);
        tries++;
        UB_LOGW("usb: the device on %s did not answer during setup: starting the USB port again (try %d of 4)",
                stuck_id, tries);
        memset(since, 0, sizeof(since));
        // Let go of the hubs first: clients hear nothing when a hub goes,
        // and an open handle would keep it from being freed.
        close_hubs(u, 1);
        usb_host_lib_set_root_port_power(false);
        vTaskDelay(pdMS_TO_TICKS(1000));
        force_full_speed();
        usb_host_lib_set_root_port_power(true);
        lock(u);
        u->port_cycles++;
        u->restarting = 0; // ours, cleared with port_mx still held
        unlock(u);
        vTaskDelay(pdMS_TO_TICKS(4000)); // time to set everything up again
    done:
        xSemaphoreGive(u->port_mx);
    }
}
#endif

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
        if (d->used && d->placed && !d->is_hub && !d->gone) {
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

static void reset_endpoint(usb_device_handle_t dev, uint8_t addr, int toggle);
static int ep_claimed(udev_t *d, const ep_t *e);
static int storage_ep(udev_t *d, uint8_t addr);

// A control request without a data stage, waited for (up to 1 s): 0, -1
// when the device refused it, CTRL_SILENT when it did not answer at all.
// The request lives on the heap with two references, the caller's and the
// transfer's: whichever lets go second frees it, so a request that finishes
// after the caller gave up still has somewhere to write.
#define CTRL_SILENT (-2)

typedef struct {
    SemaphoreHandle_t done;
    int status;
    int actual; // bytes received (drain_in)
    int refs; // let go of so far (atomic): the second one frees
} nodata_req_t;

static void nodata_put(nodata_req_t *q)
{
    if (__atomic_add_fetch(&q->refs, 1, __ATOMIC_ACQ_REL) == 2) {
        vSemaphoreDelete(q->done);
        free(q);
    }
}

static void nodata_cb(usb_transfer_t *x)
{
    nodata_req_t *q = x->context;
    q->status = x->status;
    usb_host_transfer_free(x);
    xSemaphoreGive(q->done);
    nodata_put(q);
}

static int ctrl_nodata(uh_t *u, usb_device_handle_t dev, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx)
{
    nodata_req_t *q = calloc(1, sizeof(*q));
    usb_transfer_t *x = NULL;
    if (q == NULL || (q->done = xSemaphoreCreateBinary()) == NULL || usb_host_transfer_alloc(8, 0, &x) != ESP_OK) {
        if (q && q->done) {
            vSemaphoreDelete(q->done);
        }
        free(q);
        return -1;
    }
    uint8_t *s = x->data_buffer;
    s[0] = rt;
    s[1] = req;
    s[2] = (uint8_t)val;
    s[3] = (uint8_t)(val >> 8);
    s[4] = (uint8_t)idx;
    s[5] = (uint8_t)(idx >> 8);
    s[6] = 0;
    s[7] = 0;
    x->num_bytes = 8;
    x->device_handle = dev;
    x->bEndpointAddress = 0;
    x->callback = nodata_cb;
    x->context = q;
    x->timeout_ms = 0;
    if (usb_host_transfer_submit_control(u->client, x) != ESP_OK) {
        usb_host_transfer_free(x);
        vSemaphoreDelete(q->done);
        free(q);
        return -1;
    }
    if (xSemaphoreTake(q->done, pdMS_TO_TICKS(1000)) != pdTRUE) {
        nodata_put(q); // the transfer frees it if it ever ends
        return CTRL_SILENT;
    }
    int ok = q->status == USB_TRANSFER_STATUS_COMPLETED;
    nodata_put(q);
    return ok ? 0 : -1;
}

static void drain_cb(usb_transfer_t *x)
{
    nodata_req_t *q = x->context;
    q->status = x->status;
    q->actual = x->actual_num_bytes;
    usb_host_transfer_free(x);
    xSemaphoreGive(q->done);
    nodata_put(q);
}

// One read of up to 4 KiB from bulk IN endpoint ep, given up after 200 ms
// (the endpoint is then halted and flushed, which ends it). The bytes read,
// 0 when nothing came, -1 on an error. The interface is claimed.
#define DRAIN_CHUNK 4096
#define DRAIN_MAX (1024 * 1024) // more than any read Linux sends (240 KiB at most)
#define DRAIN_MS 3000           // 240 KiB at full speed takes well under 1 s

static int drain_in(uh_t *u, usb_device_handle_t dev, uint8_t ep, uint16_t mps)
{
    (void)u;
    nodata_req_t *q = calloc(1, sizeof(*q));
    usb_transfer_t *x = NULL;
    int size = DRAIN_CHUNK - DRAIN_CHUNK % (mps ? mps : 64);
    if (q == NULL || (q->done = xSemaphoreCreateBinary()) == NULL || usb_host_transfer_alloc(size, 0, &x) != ESP_OK) {
        if (q && q->done) {
            vSemaphoreDelete(q->done);
        }
        free(q);
        return -1;
    }
    x->num_bytes = size;
    x->device_handle = dev;
    x->bEndpointAddress = ep;
    x->callback = drain_cb;
    x->context = q;
    x->timeout_ms = 0;
    if (usb_host_transfer_submit(x) != ESP_OK) {
        usb_host_transfer_free(x);
        vSemaphoreDelete(q->done);
        free(q);
        return -1;
    }
    int got;
    if (xSemaphoreTake(q->done, pdMS_TO_TICKS(200)) == pdTRUE) {
        got = q->status == USB_TRANSFER_STATUS_COMPLETED ? q->actual : -1;
    } else {
        // Nothing waiting: cancel the read (our toggle stays where it is, as
        // the device's does) and wait for it to come back.
        reset_endpoint(dev, ep, 0);
        got = 0;
        if (xSemaphoreTake(q->done, pdMS_TO_TICKS(500)) == pdTRUE && q->status == USB_TRANSFER_STATUS_COMPLETED) {
            got = q->actual; // it finished just as the wait ran out: count it
        }
    }
    nodata_put(q);
    return got;
}

// Reset Recovery of a Bulk-Only drive cut short in a command (BOT 5.3.4):
// Bulk-Only Mass Storage Reset, CLEAR_FEATURE(ENDPOINT_HALT) on both bulk
// endpoints (data toggles back to DATA0 on both sides), then whatever the
// drive still holds of the old command's data is read and dropped, so the
// next command's reply is not preceded by it. Used at the end of a session,
// while the interface is still claimed. 1 when done (how says what was
// done), 0 when the drive did not take it (the caller restarts the port).
//
// Why not just the port restart: a SanDisk Ultra cut in a read's data stage
// and then set up afresh by a port restart (a bus reset, VBUS stays on)
// took every later command block and never sent data again, also after a
// storage reset, until its power was cut (12/12). Sent at a session start
// without the drain (10/12) the reset left the old read's data in front of
// the next reply.
static int bot_recover(uh_t *u, usb_device_handle_t dev, uint8_t iface, uint8_t in, uint8_t out, uint16_t mps,
                       char *how, size_t cap)
{
    int r = ctrl_nodata(u, dev, 0x21, 0xff, 0, iface);
    if (r != 0) {
        snprintf(how, cap, "storage reset %s", r == CTRL_SILENT ? "not answered" : "refused");
        return 0;
    }
    if (ctrl_nodata(u, dev, 0x02, 1, 0, in) != 0 || ctrl_nodata(u, dev, 0x02, 1, 0, out) != 0) {
        snprintf(how, cap, "storage reset ok, clearing its endpoints failed");
        return 0;
    }
    reset_endpoint(dev, in, 1);
    reset_endpoint(dev, out, 1);
    // Until nothing more comes: a SanDisk Ultra went on sending the rest of
    // a cut read after the storage reset, well past 32 KiB (12/12).
    // Also bounded in time, so a drive trickling short packets cannot hold
    // the session's end: past DRAIN_MS the port is restarted instead.
    int drained = 0, too_long = 0;
    TickType_t t0 = xTaskGetTickCount();
    while (drained < DRAIN_MAX) {
        if (xTaskGetTickCount() - t0 > pdMS_TO_TICKS(DRAIN_MS)) {
            too_long = 1;
            break;
        }
        int got = drain_in(u, dev, in, mps);
        if (got <= 0) {
            if (got < 0) {
                // A stall or error: clear it again so the next session starts clean.
                ctrl_nodata(u, dev, 0x02, 1, 0, in);
                reset_endpoint(dev, in, 1);
            }
            break;
        }
        drained += got;
    }
    if (drained >= DRAIN_MAX || too_long) {
        snprintf(how, cap, "storage reset ok, but it kept sending data (%d bytes dropped)", drained);
        return 0; // the port restart is all that is left
    }
    snprintf(how, cap, "storage reset ok, %d bytes of the old command dropped", drained);
    return 1;
}

// At the start of a session: every endpoint of a claimed interface gets
// CLEAR_FEATURE(ENDPOINT_HALT), which sets the device's data toggle back to
// DATA0 (USB 2.0 9.4.5), as our freshly claimed pipes are. The using
// machine's SET_CONFIGURATION, which would do the same, is answered here and
// not passed on; without this, after an earlier session the toggles differ
// and the first bulk transfer is lost. Lock not held.
//
// (A Bulk-Only Mass Storage Reset here at every start was tried on 10 and
// 11/12: one drive then returned part of the old read's data, another
// stopped answering altogether. A drive cut short now gets a Reset Recovery
// with a drain at the end of its session, or a port restart: see uh_close
// and bot_recover.)
//
// Returns 1 when the device did not answer at all (its control endpoint is
// silent: only a port reset brings it back), else 0. Logs one line.
static int reset_toggles(uh_t *u, udev_t *d, usb_device_handle_t dev)
{
    uint8_t list[MAX_EPS];
    int n = 0;
    char busid[sizeof(d->info.dev.busid)];
    lock(u);
    snprintf(busid, sizeof(busid), "%s", d->info.dev.busid);
    for (int k = 0; k < d->neps && n < MAX_EPS; k++) {
        if (d->eps[k].type != UB_EP_ISO && ep_claimed(d, &d->eps[k])) {
            list[n++] = d->eps[k].addr;
        }
    }
    unlock(u);
    char text[160];
    size_t o = 0;
    int silent = 0;
    TickType_t t0 = xTaskGetTickCount();
    for (int k = 0; k < n && !silent && o < sizeof(text); k++) {
        int r = ctrl_nodata(u, dev, 0x02, 1, 0, list[k]);
        if (r == 0) {
            reset_endpoint(dev, list[k], 1);
        }
        silent = r == CTRL_SILENT;
        o += (size_t)snprintf(text + o, sizeof(text) - o, " clear 0x%02x %s,", list[k],
                              r == 0 ? "ok" : silent ? "no answer" : "refused");
    }
    if (o > 0 && o < sizeof(text)) {
        text[o - 1] = 0; // the last comma
    }
    unsigned ms = (unsigned)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
    if (silent) {
        UB_LOGW("usb: %s session start:%s (%u ms): the device does not answer", busid, o ? text : " nothing to reset", ms);
    } else {
        UB_LOGI("usb: %s session start:%s (%u ms)", busid, o ? text : " nothing to reset", ms);
    }
    return silent;
}

// Powers the USB port off and on, so every device on it is set up afresh
// with a real bus reset: the only cure for a device that stopped answering
// even on its control endpoint (the using machine's port reset is answered
// here and never reaches it). Every device on the port goes and comes back,
// so only when no other device is in use. 0 when done, -1 when not.
// Lock not held.
#define MAX_RESTARTS 3

static void wait_restart(uh_t *u);

static int restart_port(uh_t *u, udev_t *d, const char *why)
{
    char busid[sizeof(d->info.dev.busid)];
    lock(u);
    snprintf(busid, sizeof(busid), "%s", d->info.dev.busid);
    uint16_t vid = d->info.dev.id_vendor, pid = d->info.dev.id_product;
    int busy = 0;
    for (int i = 0; i < MAX_DEVS; i++) {
        busy |= &u->d[i] != d && u->d[i].used && u->d[i].open;
    }
    int tries = u->restarts, already = u->restarting;
    unsigned cycles = u->port_cycles;
    if (!busy && !already && tries < MAX_RESTARTS) {
        u->restarts++;
        u->restarting = 1; // set under the lock: one restart at a time, and opens wait
    }
    unlock(u);
    if (already) {
        // Someone else's restart sets this device up afresh as well: wait
        // for it rather than switch the port a second time.
        UB_LOGI("usb: %s %04x:%04x %s; the port is being restarted already", busid, vid, pid, why);
        wait_restart(u);
        return 0;
    }
    if (busy) {
        UB_LOGW("usb: %s %04x:%04x %s; another device is in use, so the port is not restarted: unplug it and plug it "
                "in again",
                busid, vid, pid, why);
        return -1;
    }
    if (tries >= MAX_RESTARTS) {
        UB_LOGW("usb: %s %04x:%04x %s, also after %d port restarts: unplug it and plug it in again", busid, vid, pid,
                why, MAX_RESTARTS);
        return -1;
    }
    // The P4's watchdog scan holds port_mx while it uses its hub handles or
    // switches the port itself: wait for it to finish (a scan takes seconds).
    if (xSemaphoreTake(u->port_mx, pdMS_TO_TICKS(15000)) != pdTRUE) {
        lock(u);
        u->restarting = 0;
        unlock(u);
        UB_LOGW("usb: %s %04x:%04x %s; the port is busy, not restarted", busid, vid, pid, why);
        return -1;
    }
    lock(u);
    int cycled = u->port_cycles != cycles;
    if (cycled) {
        u->restarting = 0; // before port_mx goes back
    }
    unlock(u);
    if (cycled) {
        // Switched off and on while we waited (the P4 watchdog, which
        // started before our claim): the device was set up afresh already.
        xSemaphoreGive(u->port_mx);
        UB_LOGI("usb: %s %04x:%04x %s; the port was restarted meanwhile", busid, vid, pid, why);
        return 0;
    }
    UB_LOGW("usb: %s %04x:%04x %s: restarting the USB port so it is set up afresh", busid, vid, pid, why);
    // Let go of the hubs the hub task holds: an open handle would keep a
    // hub from being freed.
    close_hubs(u, 1);
    int ok = usb_host_lib_set_root_port_power(false) == ESP_OK;
    if (!ok) {
        UB_LOGW("usb: the port could not be switched off");
    } else {
        vTaskDelay(pdMS_TO_TICKS(500));
#if CONFIG_IDF_TARGET_ESP32P4
        force_full_speed();
#endif
        ok = usb_host_lib_set_root_port_power(true) == ESP_OK;
        if (!ok) {
            UB_LOGW("usb: the port could not be switched on again");
        }
    }
    lock(u);
    u->port_cycles++;
    u->restarting = 0; // before port_mx goes back, so no other cycle can start in between
    unlock(u);
    xSemaphoreGive(u->port_mx);
    return ok ? 0 : -1;
}

// Waits (up to 5 s) while the port is being restarted, so a session does
// not open a device that is about to go. Lock not held.
static void wait_restart(uh_t *u)
{
    for (int w = 0; w < 50; w++) {
        lock(u);
        int r = u->restarting;
        unlock(u);
        if (!r) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// After restart_port: waits up to 8 s for the old entry (old, with handle
// was) to go and a device with the same bus id, vendor and product to be
// set up again. Lock not held.
static udev_t *wait_back(uh_t *u, udev_t *old, usb_device_handle_t was, const char *busid, uint16_t vid, uint16_t pid)
{
    int seen_gone = 0; // latched: the device may come back in the same entry with the same handle
    for (int waited = 0; waited < 8000; waited += 100) {
        vTaskDelay(pdMS_TO_TICKS(100));
        lock(u);
        seen_gone |= !(old->used && old->dev == was);
        if (!seen_gone) {
            unlock(u); // not gone yet
            continue;
        }
        for (int i = 0; i < MAX_DEVS; i++) {
            udev_t *e = &u->d[i];
            if (e->used && !e->gone && !e->open && !e->is_hub && e->info.dev.id_vendor == vid &&
                e->info.dev.id_product == pid && strcmp(e->info.dev.busid, busid) == 0) {
                unlock(u);
                return e;
            }
        }
        unlock(u);
    }
    return NULL;
}

static int open_dev(uh_t *u, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg, void **h,
                    int may_restart)
{
    wait_restart(u);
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
    d->iso_told = 0;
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
    if (reset_toggles(u, d, dev) == 0) {
        lock(u);
        u->restarts = 0;
        // A cut command an earlier session's end could not cure (port
        // restart refused) is not this session's: it sets it again if so.
        d->bot_busy = 0;
        unlock(u);
        return UB_ST_OK;
    }
    // The device does not answer: give it back, restart the port, and open
    // it again once it is set up afresh (once; the requests reset_toggles
    // gave up on stay with the library until the port goes off).
    uint16_t vid = d->info.dev.id_vendor, pid = d->info.dev.id_product;
    char bid[sizeof(d->info.dev.busid)];
    snprintf(bid, sizeof(bid), "%s", d->info.dev.busid);
    lock(u);
    d->done = NULL;
    d->claimed = 0;
    unlock(u);
    release_all(u, d, dev, claimed);
    lock(u);
    d->open = 0;
    snprintf(d->reason, sizeof(d->reason), "it does not answer: unplug it and plug it in again");
    unlock(u);
    if (!may_restart || restart_port(u, d, "does not answer at the start of a session") != 0) {
        return UB_ST_DEV_ERR;
    }
    udev_t *e = wait_back(u, d, dev, bid, vid, pid);
    if (e == NULL) {
        UB_LOGW("usb: %s %04x:%04x did not come back after the port restart", bid, vid, pid);
        return UB_ST_NODEV;
    }
    UB_LOGI("usb: %s %04x:%04x set up again after the port restart", bid, vid, pid);
    return open_dev(u, busid, info, done, arg, h, 0);
}

static int uh_open(ub_backend_t *b, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg, void **h)
{
    return open_dev((uh_t *)b, busid, info, done, arg, h, 1);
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

// Takes r off the device's list; an orphan also off its count. (A record
// may outlive its device's entry: the entry is reused once the device goes,
// so one not on the list changes nothing.)
static void remove_rec(udev_t *d, rec_t *r)
{
    for (rec_t **pp = &d->inflight; *pp; pp = &(*pp)->next) {
        if (*pp == r) {
            *pp = r->next;
            d->ninflight--;
            d->norphans -= r->orphan != 0;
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
        if (status == 0 && !r->control && urb->dir == UB_DIR_IN && actual == 13 && memcmp(urb->buf, "USBS", 4) == 0 &&
            storage_ep(d, r->epaddr)) {
            d->bot_busy = 0; // the command's status (Bulk-Only CSW) has been read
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

// Halts, flushes and clears an endpoint on the host side. With toggle set it
// also sets our data toggle back to DATA0: only where the device does the
// same, after CLEAR_FEATURE(ENDPOINT_HALT) or SET_INTERFACE (USB 2.0 9.4.5,
// 9.1.1.5). A cancelled transfer leaves the device's toggle where it was, so
// ours stays too. Lock not held.
static void reset_endpoint(usb_device_handle_t dev, uint8_t addr, int toggle)
{
    usb_host_endpoint_halt(dev, addr);
    usb_host_endpoint_flush(dev, addr);
#ifdef USB_HOST_RESET_ENDPOINT_PID_SUPPORTED
    // Clearing the pipe alone keeps the toggle it had (ESP-IDF 5.5 had no
    // way to reset it; esp-usb 1.6.1 adds this call).
    if (toggle) {
        usb_host_endpoint_reset_data_toggle(dev, addr);
    }
#else
    (void)toggle;
#endif
    usb_host_endpoint_clear(dev, addr);
}

// Is this an endpoint of a USB storage interface (class 8: Bulk-Only or
// UAS)? Lock held.
static int storage_ep(udev_t *d, uint8_t addr)
{
    const ep_t *e = find_ep(d, addr);
    for (int i = 0; e && i < d->nifaces && i < d->info.dev.num_interfaces; i++) {
        if (d->ifaces[i] == e->iface) {
            return d->info.dev.interfaces[i].cls == 0x08;
        }
    }
    return 0;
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
    if (urb->type == UB_EP_ISO) {
        // Isochronous (audio, video): only the ESP32-P4's TinyUSB backend
        // (USB speed Mixed) carries it. Said once per session, not per URB.
        if (!d->iso_told) {
            d->iso_told = 1;
            UB_LOGW("usb: %s: isochronous transfers (audio, video) are refused with this USB backend; the "
                    "ESP32-P4 with USB speed Mixed carries them",
                    d->info.dev.busid);
        }
        unlock(u);
        return -UB_LINUX_EINVAL;
    }
    if (!control && !ep_claimed(d, e)) {
        unlock(u);
        return -UB_LINUX_EINVAL;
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
            reset_endpoint(dev, (uint8_t)index, 1);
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
                    UB_LOGW("usb: alternate setting %u of interface %u refused: this USB backend keeps setting 0 "
                            "(audio and video need the ESP32-P4 with USB speed Mixed)",
                            value, index);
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
                        reset_endpoint(dev, list[k], 1);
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
    if (!control && urb->dir == UB_DIR_OUT && urb->length == 31 && memcmp(urb->buf, "USBC", 4) == 0 &&
        storage_ep(d, addr)) {
        d->bot_busy = 1; // a storage command (Bulk-Only CBW) goes out
    }
    urb->backend_priv = r;
    r->next = d->inflight;
    d->inflight = r;
    d->ninflight++;
    esp_err_t err = control ? usb_host_transfer_submit_control(u->client, x) : usb_host_transfer_submit(x);
    if (err != ESP_OK && !control && err == ESP_ERR_INVALID_STATE) {
        // The endpoint halted after a STALL: clear it and try once more.
        unlock(u);
        reset_endpoint(dev, addr, 0);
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
    reset_endpoint(dev, addr, 0);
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
    // A storage command cut short (the using machine detached in the middle
    // of a read, or with a command sent, also between its stages when no
    // transfer is out): the drive stays in that command, and the next
    // session's first command never gets through (seen with two USB
    // sticks). A Reset Recovery ends it (bot_recover), else a real port
    // reset.
    int cut = d->bot_busy;
    for (rec_t *it = d->inflight; it; it = it->next) {
        cut |= !it->control && !it->orphan && !it->deferred && storage_ep(d, it->epaddr);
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
            reset_endpoint(dev, eps[i], 0);
        }
    }
    // Orphans of an earlier session are not waited for: they belong to no one.
    for (int waited = 0; waited < CLOSE_WAIT_MS; waited += 10) {
        lock(u);
        int left = d->ninflight - d->norphans;
        unlock(u);
        if (left == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    lock(u);
    // Anything still out (a control transfer the device never answers) must
    // not touch the session's URBs once we return. An orphan of an earlier
    // session is skipped: its URB was freed with that session, and writing
    // to it (or handing it to this session) corrupted whatever had taken
    // that memory since (a crash in the network stack, 11/12).
    int left = 0;
    for (rec_t *it = d->inflight; it; it = it->next) {
        if (it->orphan) {
            left++;
            continue;
        }
        it->orphan = 1;
        d->norphans++;
        left++;
        it->urb->status = -UB_LINUX_ESHUTDOWN;
        d->done(d->done_arg, it->urb);
    }
    d->done = NULL;
    uint32_t claimed = d->claimed;
    gone = d->gone;
    char busid[sizeof(d->info.dev.busid)];
    snprintf(busid, sizeof(busid), "%s", d->info.dev.busid);
    // The Bulk-Only interface and its bulk endpoints, for a Reset Recovery.
    int bot_i = -1;
    uint8_t bin = 0, bout = 0;
    uint16_t bmps = 64;
    for (int i = 0; i < d->nifaces && i < d->info.dev.num_interfaces && bot_i < 0; i++) {
        const ub_interface_t *it = &d->info.dev.interfaces[i];
        if (((claimed >> i) & 1) && it->cls == 0x08 && it->proto == 0x50) {
            bot_i = i;
        }
    }
    for (int k = 0; bot_i >= 0 && k < d->neps; k++) {
        if (d->eps[k].iface == d->ifaces[bot_i] && d->eps[k].type == UB_EP_BULK) {
            if (d->eps[k].addr & 0x80) {
                bin = d->eps[k].addr;
                bmps = d->eps[k].mps ? d->eps[k].mps : 64;
            } else {
                bout = d->eps[k].addr;
            }
        }
    }
    uint8_t bot_if = bot_i >= 0 ? d->ifaces[bot_i] : 0;
    unlock(u);
    // A Bulk-Only drive cut short: Reset Recovery while the interface is
    // still ours, so the next session finds it between commands. Only if
    // that fails is the port restarted (below).
    int recovered = 0;
    char how[96] = "";
    if (cut && !gone && left == 0 && bot_i >= 0 && bin && bout) {
        recovered = bot_recover(u, dev, bot_if, bin, bout, bmps, how, sizeof(how));
    }
    lock(u);
    d->claimed = 0;
    if (recovered) {
        d->bot_busy = 0;
    }
    unlock(u);
    release_all(u, d, dev, claimed);
    if (left > 0) {
        UB_LOGW("usb: %s session end: %d request%s never answered (left with the USB library)", busid, left,
                left == 1 ? "" : "s");
    } else if (cut) {
        UB_LOGI("usb: %s session end: a storage command was cut short%s%s", busid, how[0] ? ": " : "", how);
    } else {
        UB_LOGI("usb: %s session end: every request answered", busid);
    }
    lock(u);
    // Read again: the device may have gone during the recovery or release
    // (device_left only marks it while it is open), and is then closed here,
    // not restarted. Under the same lock as open = 0, so it cannot change
    // between.
    gone = d->gone;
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
    } else if (left > 0 || (cut && !recovered)) {
        // Its control endpoint is stuck, or a drive is in the middle of a
        // command: set it up afresh now, while no session wants it, so the
        // next one finds it working.
        restart_port(u, d, left > 0 ? "left requests unanswered at the end of a session"
                                    : "was detached in the middle of a storage command");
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
    u->port_mx = xSemaphoreCreateMutex();
    place_sem = xSemaphoreCreateBinary();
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
    xTaskCreatePinnedToCore(wd_task, "usb_wd", 4096, u, 5, NULL, 0);
#if CONFIG_IDF_TARGET_ESP32P4
    UB_LOGI("usb: host ready on the high speed port, running at %s speed (hubs supported), waiting for devices",
            port_high_speed ? "high" : "full");
#else
    UB_LOGI("usb: host ready (hubs supported), waiting for devices");
#endif
    return &u->base;
}
