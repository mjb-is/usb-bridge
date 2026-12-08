// Device backend on TinyUSB's host stack (ESP32-P4). See ub_tusb.h.
//
// Threading: every TinyUSB call is made from TinyUSB's own task ("tusb"),
// where its callbacks (mount, unmount, transfer done) also run. The
// sessions' threads only change our tables under the lock and then ask the
// TinyUSB task to act (usbh_defer_func), so TinyUSB never sees two callers.
//
// TinyUSB runs one transfer per endpoint at a time, while USB/IP keeps
// several URBs in flight per endpoint (cdc_acm queues 16 bulk IN URBs): each
// endpoint has a queue here and the next URB starts when one finishes.
#include "ub_tusb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_private/usb_phy.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "tusb.h"
// After tusb.h, which it needs: usbh_defer_func, usbh_edpt_clear_stall.
#include "host/usbh_pvt.h"
#include "ub_log.h"

#define RHPORT 1          // the high speed OTG port
#define MAX_DEVS 12       // devices TinyUSB may mount (hubs are not ours)
#define MAX_EPS 32
#define MAX_IFACES 16
#define NQ 32             // queues: control (0), OUT 1..15, IN 16..31
#define CFG_MAX 1024
#define CLOSE_WAIT_MS 3000
// TinyUSB moves at most 65535 bytes per transfer (16 bit length), and
// usb-storage sends 120 KiB and more per command: longer URBs go in chunks
// of whole packets.
#define CHUNK 32768

typedef struct tdev tdev_t;

typedef struct rec {
    struct rec *next;
    ub_urb_t *urb;
    int unlinked;
    int zlp;                       // OUT: a zero length packet still to send
    int32_t offset;                // bytes of the URB done by earlier chunks
    int32_t chunk;                 // bytes of the chunk on the bus
    tusb_control_request_t setup;  // control: kept until the transfer ends
} rec_t;

typedef struct {
    rec_t *head, *tail;  // waiting
    rec_t *active;       // on the bus
    uint16_t gen;        // bumped when the active transfer is abandoned
    int opened;          // tuh_edpt_open done
} epq_t;

typedef struct {
    uint8_t addr, type, iface;
    uint16_t mps;
    uint16_t desc_off;   // the endpoint descriptor in cfg
} ep_t;

struct tdev {
    int used;
    uint8_t daddr;
    int ready;           // descriptors and strings read: listed
    int gone;            // unplugged while open
    ub_devinfo_t info;
    uint8_t cfg[CFG_MAX];
    uint16_t cfglen;
    ep_t eps[MAX_EPS];
    int neps;
    uint8_t ifaces[MAX_IFACES];
    uint8_t has_iso[MAX_IFACES];
    int nifaces;
    // strings, read one after another after mount
    uint8_t strbuf[256];
    int strstep;
    // session
    int open;
    int closing;
    ub_complete_fn done;
    void *done_arg;
    epq_t q[NQ];
    int inflight;        // URBs accepted and not yet completed
};

static SemaphoreHandle_t lk;
// About 30 KB: in PSRAM, and only when this backend is chosen.
static tdev_t *devs;
static ub_backend_t backend;

static void lock(void) { xSemaphoreTakeRecursive(lk, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGiveRecursive(lk); }

static int qindex(uint8_t ep_addr) { return (ep_addr & 0x0f) == 0 ? 0 : (ep_addr & 0x0f) | ((ep_addr & 0x80) ? 16 : 0); }

static tdev_t *by_addr(uint8_t daddr)
{
    for (int i = 0; i < MAX_DEVS; i++) {
        if (devs[i].used && !devs[i].gone && devs[i].daddr == daddr) {
            return &devs[i];
        }
    }
    return NULL;
}

static const ep_t *find_ep(tdev_t *d, uint8_t addr)
{
    for (int i = 0; i < d->neps; i++) {
        if (d->eps[i].addr == addr) {
            return &d->eps[i];
        }
    }
    return NULL;
}

static int32_t map_result(xfer_result_t r)
{
    switch (r) {
    case XFER_RESULT_SUCCESS: return 0;
    case XFER_RESULT_STALLED: return -UB_LINUX_EPIPE;
    case XFER_RESULT_TIMEOUT: return -UB_LINUX_ETIME;
    case XFER_RESULT_INVALID: return -UB_LINUX_EINVAL;
    default: return -UB_LINUX_EPROTO;
    }
}

// ---- device discovery (TinyUSB task) ----

// Bus id as Linux names it: "1-1" on the port, "1-1.3" behind a hub there.
static void make_busid(uint8_t daddr, char *out, size_t cap)
{
    uint8_t ports[8];
    int n = 0;
    tuh_bus_info_t bi;
    uint8_t a = daddr;
    while (n < (int)sizeof(ports) && tuh_bus_info_get(a, &bi) && bi.hub_addr != 0) {
        ports[n++] = bi.hub_port;
        a = bi.hub_addr;
    }
    size_t o = (size_t)snprintf(out, cap, "1-1");
    for (int i = n - 1; i >= 0 && o < cap; i--) {
        o += (size_t)snprintf(out + o, cap - o, ".%u", ports[i]);
    }
}

static void parse_config(tdev_t *d)
{
    const uint8_t *p = d->cfg;
    int total = d->cfglen;
    int cur_if = -1, cur_alt = 0, slot = -1;
    d->neps = 0;
    d->nifaces = 0;
    d->info.dev.num_interfaces = 0;
    for (int o = 0; o + 2 <= total;) {
        int len = p[o], type = p[o + 1];
        if (len < 2 || o + len > total) {
            break;
        }
        if (type == TUSB_DESC_INTERFACE && len >= 9) {
            cur_if = p[o + 2];
            cur_alt = p[o + 3];
            if (cur_alt == 0 && d->nifaces < MAX_IFACES) {
                slot = d->nifaces++;
                d->ifaces[slot] = (uint8_t)cur_if;
                d->has_iso[slot] = 0;
                int k = d->info.dev.num_interfaces;
                if (k < UB_MAX_INTERFACES) {
                    d->info.dev.interfaces[k] = (ub_interface_t){p[o + 5], p[o + 6], p[o + 7]};
                    d->info.dev.num_interfaces++;
                }
            }
        } else if (type == TUSB_DESC_ENDPOINT && len >= 7 && cur_alt == 0 && d->neps < MAX_EPS) {
            ep_t *e = &d->eps[d->neps++];
            e->addr = p[o + 2];
            e->type = p[o + 3] & 3;
            e->mps = (uint16_t)((p[o + 4] | p[o + 5] << 8) & 0x7ff);
            e->iface = (uint8_t)cur_if;
            e->desc_off = (uint16_t)o;
            if (e->type == UB_EP_ISO && slot >= 0) {
                d->has_iso[slot] = 1;
            }
        }
        o += len;
    }
}

static void utf16_to_str(const uint8_t *s, int got, char *out, size_t cap)
{
    size_t o = 0;
    int n = got >= 2 && s[1] == TUSB_DESC_STRING ? ((s[0] < got ? s[0] : got) - 2) / 2 : 0;
    for (int i = 0; i < n && o + 1 < cap; i++) {
        uint16_t c = (uint16_t)(s[2 + 2 * i] | s[3 + 2 * i] << 8);
        out[o++] = c >= 0x20 && c < 0x7f ? (char)c : '?';
    }
    while (o > 0 && out[o - 1] == ' ') {
        o--;
    }
    out[o] = 0;
}

static const char *speed_name(int s) { return s == UB_SPEED_LOW ? "low" : s == UB_SPEED_FULL ? "full" : "high"; }

static void next_string(tdev_t *d);

static void string_cb(tuh_xfer_t *x)
{
    lock();
    tdev_t *d = by_addr(x->daddr);
    if (d != NULL && !d->ready) {
        char *dst = d->strstep == 1 ? d->info.manufacturer : d->strstep == 2 ? d->info.product : d->info.serial;
        size_t cap = sizeof(d->info.manufacturer);
        if (x->result == XFER_RESULT_SUCCESS) {
            utf16_to_str(d->strbuf, (int)x->actual_len, dst, cap);
        }
        next_string(d);
    }
    unlock();
}

// Reads manufacturer, product and serial in turn; then the device is ready.
static void next_string(tdev_t *d)
{
    tusb_desc_device_t dd;
    tuh_descriptor_get_device_local(d->daddr, &dd);
    while (d->strstep < 3) {
        d->strstep++;
        uint8_t idx = d->strstep == 1 ? dd.iManufacturer : d->strstep == 2 ? dd.iProduct : dd.iSerialNumber;
        if (idx != 0 &&
            tuh_descriptor_get_string(d->daddr, idx, 0x0409, d->strbuf, sizeof(d->strbuf), string_cb, 0)) {
            return; // string_cb goes on
        }
    }
    d->ready = 1;
    ub_usb_device_t *r = &d->info.dev;
    UB_LOGI("usb: device %s %04x:%04x %s %s (%s speed, %d interfaces, address %u)", r->busid, r->id_vendor,
            r->id_product, d->info.manufacturer, d->info.product, speed_name(r->speed), r->num_interfaces, d->daddr);
}

bool tuh_enum_descriptor_configuration_cb(uint8_t daddr, uint8_t cfg_index, const tusb_desc_configuration_t *cfg)
{
    (void)cfg_index;
    lock();
    tdev_t *d = by_addr(daddr);
    if (d == NULL) {
        for (int i = 0; i < MAX_DEVS && d == NULL; i++) {
            if (!devs[i].used) {
                d = &devs[i];
                memset(d, 0, sizeof(*d));
                d->used = 1;
                d->daddr = daddr;
            }
        }
    }
    if (d != NULL) {
        uint16_t n = cfg->wTotalLength < CFG_MAX ? cfg->wTotalLength : CFG_MAX;
        n = n < CFG_TUH_ENUMERATION_BUFSIZE ? n : CFG_TUH_ENUMERATION_BUFSIZE;
        memcpy(d->cfg, cfg, n);
        d->cfglen = n;
    }
    unlock();
    return true; // go on with the configuration
}

void tuh_mount_cb(uint8_t daddr)
{
    tusb_desc_device_t dd;
    if (!tuh_descriptor_get_device_local(daddr, &dd)) {
        return;
    }
    lock();
    tdev_t *d = by_addr(daddr);
    if (d == NULL) {
        unlock();
        UB_LOGW("usb: device at address %u: no room or no configuration", daddr);
        return;
    }
    if (dd.bDeviceClass == TUSB_CLASS_HUB) {
        d->used = 0; // hubs are TinyUSB's
        unlock();
        return;
    }
    ub_usb_device_t *r = &d->info.dev;
    make_busid(daddr, r->busid, sizeof(r->busid));
    snprintf(r->path, sizeof(r->path), "/esp32p4/usb1/%s", r->busid);
    r->busnum = 1;
    r->devnum = daddr;
    tusb_speed_t sp = tuh_speed_get(daddr);
    r->speed = sp == TUSB_SPEED_LOW ? UB_SPEED_LOW : sp == TUSB_SPEED_FULL ? UB_SPEED_FULL : UB_SPEED_HIGH;
    r->id_vendor = dd.idVendor;
    r->id_product = dd.idProduct;
    r->bcd_device = dd.bcdDevice;
    r->dev_class = dd.bDeviceClass;
    r->dev_subclass = dd.bDeviceSubClass;
    r->dev_protocol = dd.bDeviceProtocol;
    r->config_value = d->cfglen >= 6 ? d->cfg[5] : 1;
    r->num_configs = dd.bNumConfigurations;
    parse_config(d);
    d->strstep = 0;
    next_string(d);
    unlock();
}

void tuh_umount_cb(uint8_t daddr)
{
    lock();
    tdev_t *d = by_addr(daddr);
    if (d == NULL) {
        unlock();
        return;
    }
    UB_LOGI("usb: device %s %04x:%04x gone", d->info.dev.busid, d->info.dev.id_vendor, d->info.dev.id_product);
    if (d->open) {
        d->gone = 1; // close() completes what is left and frees the entry
        if (d->done) {
            d->done(d->done_arg, NULL);
        }
    } else {
        d->used = 0;
    }
    unlock();
}

// ---- transfers (TinyUSB task) ----

static void pump(tdev_t *d);
static int send_chunk(tdev_t *d, int qi, rec_t *r, uint8_t addr);

// The device whose control transfer is in TinyUSB's hands, or NULL.
static tdev_t *ctrl_owner;

// d's control transfer is over: the next device's may go. Lock held.
static void ctrl_release(tdev_t *d)
{
    if (ctrl_owner != d) {
        return;
    }
    ctrl_owner = NULL;
    for (int i = 0; i < MAX_DEVS && ctrl_owner == NULL; i++) {
        if (devs[i].used && devs[i].q[0].head != NULL) {
            pump(&devs[i]);
        }
    }
}

// Reports a URB and forgets its record. Lock held.
static void finish(tdev_t *d, rec_t *r, int32_t status, int32_t actual)
{
    ub_urb_t *urb = r->urb;
    if (status == 0 && urb->dir == UB_DIR_IN && actual < urb->length && (urb->transfer_flags & UB_URB_SHORT_NOT_OK)) {
        status = -UB_LINUX_EREMOTEIO;
    }
    if (d->closing && status == 0) {
        status = -UB_LINUX_ESHUTDOWN;
    }
    urb->status = status;
    urb->actual_length = actual;
    urb->error_count = 0;
    d->inflight--;
    free(r);
    if (d->done) {
        d->done(d->done_arg, urb);
    }
}

static uintptr_t cookie(tdev_t *d, int qi) { return (uintptr_t)((d - devs) << 24 | qi << 16 | d->q[qi].gen); }

static void xfer_cb(tuh_xfer_t *x)
{
    uintptr_t c = x->user_data;
    int di = (int)(c >> 24), qi = (int)((c >> 16) & 0xff);
    uint16_t gen = (uint16_t)c;
    lock();
    if (di >= MAX_DEVS || qi >= NQ) {
        unlock();
        return;
    }
    tdev_t *d = &devs[di];
    epq_t *q = &d->q[qi];
    rec_t *r = q->active;
    if (!d->used || r == NULL || q->gen != gen) {
        unlock(); // abandoned (unlinked or closed): already reported
        return;
    }
    ub_urb_t *urb = r->urb;
    int32_t status = map_result(x->result);
    if (urb->type != UB_EP_CONTROL && r->chunk > 0) {
        // A chunk ended: take it in, and go on while the URB wants more and
        // the device did not end it with a short packet.
        int32_t got = (int32_t)x->actual_len;
        r->offset += got < r->chunk ? got : r->chunk;
        if (status == 0 && got == r->chunk && r->offset < urb->length && !r->unlinked && !d->closing) {
            if (send_chunk(d, qi, r, x->ep_addr) == 0) {
                unlock();
                return;
            }
            status = -UB_LINUX_EPROTO;
        }
        r->chunk = 0;
    }
    if (status == 0 && r->zlp) {
        // The data went out; now the zero length packet the URB asked for.
        r->zlp = 0;
        tuh_xfer_t z = {.daddr = d->daddr, .ep_addr = x->ep_addr, .buflen = 0, .buffer = NULL,
                        .complete_cb = xfer_cb, .user_data = cookie(d, qi)};
        if (tuh_edpt_xfer(&z)) {
            unlock();
            return;
        }
    }
    q->active = NULL;
    int32_t actual = (int32_t)x->actual_len;
    if (urb->type == UB_EP_CONTROL) {
        // CLEAR_FEATURE(ENDPOINT_HALT) and SET_INTERFACE reset the data
        // toggles on the device: do the same on the host side.
        const uint8_t *s = urb->setup;
        if (status == 0 && s[0] == 0x02 && s[1] == 1 && s[2] == 0 && s[3] == 0) {
            usbh_edpt_clear_stall(d->daddr, s[4]);
        } else if (status == 0 && s[0] == 0x01 && s[1] == 11) {
            for (int k = 0; k < d->neps; k++) {
                if (d->eps[k].iface == s[4] && d->q[qindex(d->eps[k].addr)].opened) {
                    usbh_edpt_clear_stall(d->daddr, d->eps[k].addr);
                }
            }
        }
    } else {
        actual = r->offset; // chunks, as they arrived (or went out)
    }
    finish(d, r, status, actual);
    pump(d);
    if (qi == 0) {
        ctrl_release(d);
    }
    unlock();
}

// Puts the next chunk of a bulk or interrupt URB on the bus. Lock held.
static int send_chunk(tdev_t *d, int qi, rec_t *r, uint8_t addr)
{
    ub_urb_t *urb = r->urb;
    int32_t left = urb->length - r->offset;
    r->chunk = left < CHUNK ? left : CHUNK;
    tuh_xfer_t x = {.daddr = d->daddr, .ep_addr = addr, .buflen = (uint32_t)r->chunk,
                    .buffer = r->chunk > 0 ? urb->buf + r->offset : NULL, .complete_cb = xfer_cb,
                    .user_data = cookie(d, qi)};
    return tuh_edpt_xfer(&x) ? 0 : -1;
}

// Starts r on queue qi. Lock held. 0 or a negative errno.
static int start(tdev_t *d, int qi, rec_t *r)
{
    ub_urb_t *urb = r->urb;
    epq_t *q = &d->q[qi];
    if (urb->type == UB_EP_CONTROL) {
        memcpy(&r->setup, urb->setup, 8);
        tuh_xfer_t x = {.daddr = d->daddr, .ep_addr = 0, .setup = &r->setup,
                        .buffer = urb->length > 0 ? urb->buf : NULL, .complete_cb = xfer_cb,
                        .user_data = cookie(d, qi)};
        q->active = r;
        ctrl_owner = d;
        if (!tuh_control_xfer(&x)) {
            q->active = NULL;
            ctrl_owner = NULL;
            return -UB_LINUX_EPROTO;
        }
        return 0;
    }
    uint8_t addr = (uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0));
    const ep_t *e = find_ep(d, addr);
    if (e == NULL) {
        return -UB_LINUX_EPIPE;
    }
    if (!q->opened) {
        if (!tuh_edpt_open(d->daddr, (const tusb_desc_endpoint_t *)&d->cfg[e->desc_off])) {
            return -UB_LINUX_EPROTO;
        }
        q->opened = 1;
    }
    r->zlp = urb->dir == UB_DIR_OUT && (urb->transfer_flags & UB_URB_ZERO_PACKET) && urb->length > 0 && e->mps &&
             urb->length % e->mps == 0;
    r->offset = 0;
    q->active = r;
    if (send_chunk(d, qi, r, addr) != 0) {
        q->active = NULL;
        return -UB_LINUX_EPROTO;
    }
    return 0;
}

// Brings the queues up to date: unlinked or closing URBs out, the next URB
// of each idle endpoint on the bus. Lock held, TinyUSB task.
static void pump(tdev_t *d)
{
    if (!d->used) {
        return;
    }
    for (int qi = 0; qi < NQ; qi++) {
        epq_t *q = &d->q[qi];
        // The transfer on the bus, if it is to go.
        rec_t *a = q->active;
        if (a != NULL && (a->unlinked || d->closing) && qi != 0 && !d->gone) {
            uint8_t addr = (uint8_t)(a->urb->ep | (a->urb->dir == UB_DIR_IN ? 0x80 : 0));
            if (tuh_edpt_abort_xfer(d->daddr, addr)) {
                q->active = NULL;
                q->gen++;
                finish(d, a, d->closing ? -UB_LINUX_ESHUTDOWN : -UB_LINUX_ECONNRESET, 0);
            }
        }
        // Waiting ones that are to go.
        for (rec_t **pp = &q->head; *pp;) {
            rec_t *r = *pp;
            if (r->unlinked || d->closing || d->gone) {
                *pp = r->next;
                if (q->tail == r) {
                    q->tail = NULL;
                    for (rec_t *t = q->head; t; t = t->next) {
                        q->tail = t;
                    }
                }
                finish(d, r, r->unlinked && !d->closing && !d->gone ? -UB_LINUX_ECONNRESET : -UB_LINUX_ESHUTDOWN, 0);
            } else {
                pp = &r->next;
            }
        }
        // The next one. Control transfers: one at a time for all devices
        // (TinyUSB has one control slot and a short queue behind it).
        while (q->active == NULL && q->head != NULL && !d->closing && !d->gone && !(qi == 0 && ctrl_owner != NULL)) {
            rec_t *r = q->head;
            q->head = r->next;
            if (q->head == NULL) {
                q->tail = NULL;
            }
            int err = start(d, qi, r);
            if (err != 0) {
                finish(d, r, err, 0);
            }
        }
    }
}

static void pump_cb(void *arg)
{
    lock();
    pump((tdev_t *)arg);
    unlock();
}

static volatile int restarting; // TinyUSB is being started again: its queue may be gone

// Asks the TinyUSB task to run fn (never while TinyUSB is restarting: the
// restart holds the lock and completes everything itself).
static void defer(void (*fn)(void *), void *arg)
{
    lock();
    if (!restarting) {
        usbh_defer_func(fn, arg, false);
    }
    unlock();
}

static void kick(tdev_t *d) { defer(pump_cb, d); }

// ---- backend operations (sessions' threads) ----

static int t_list(ub_backend_t *b, ub_devinfo_t *out, int max)
{
    (void)b;
    lock();
    int n = 0;
    for (int i = 0; i < MAX_DEVS && n < max; i++) {
        tdev_t *d = &devs[i];
        if (d->used && d->ready && !d->gone) {
            out[n] = d->info;
            out[n].unavailable[0] = 0;
            n++;
        }
    }
    unlock();
    return n;
}

static int t_open(ub_backend_t *b, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg, void **h)
{
    (void)b;
    lock();
    tdev_t *d = NULL;
    for (int i = 0; i < MAX_DEVS; i++) {
        if (devs[i].used && devs[i].ready && !devs[i].gone && strcmp(busid, devs[i].info.dev.busid) == 0) {
            d = &devs[i];
        }
    }
    if (d == NULL) {
        unlock();
        return UB_ST_NODEV;
    }
    if (d->open) {
        unlock();
        return UB_ST_DEV_BUSY;
    }
    d->open = 1;
    d->closing = 0;
    d->done = done;
    d->done_arg = arg;
    d->inflight = 0;
    memset(d->q, 0, sizeof(d->q));
    *info = d->info;
    *h = d;
    unlock();
    return UB_ST_OK;
}

static int t_ep_type(ub_backend_t *b, void *h, uint8_t ep, uint8_t dir)
{
    (void)b;
    tdev_t *d = h;
    lock();
    const ep_t *e = find_ep(d, (uint8_t)(ep | (dir == UB_DIR_IN ? 0x80 : 0)));
    int t = e ? e->type : -1;
    unlock();
    return t;
}

static int t_submit(ub_backend_t *b, void *h, ub_urb_t *urb)
{
    (void)b;
    tdev_t *d = h;
    lock();
    if (!d->open || d->gone || d->closing) {
        unlock();
        return -UB_LINUX_ENODEV;
    }
    int control = urb->type == UB_EP_CONTROL;
    if (urb->type == UB_EP_ISO) {
        unlock();
        return -UB_LINUX_EINVAL; // isochronous: not supported
    }
    if (!control && find_ep(d, (uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0))) == NULL) {
        unlock();
        return -UB_LINUX_EPIPE;
    }
    rec_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        unlock();
        return -UB_LINUX_ENOMEM;
    }
    r->urb = urb;
    urb->backend_priv = r;
    d->inflight++;
    if (control) {
        const uint8_t *s = urb->setup;
        uint16_t value = (uint16_t)(s[2] | s[3] << 8);
        // Requests the host stack has done or must not pass on, as the
        // ESP-IDF backend does (PROTOCOL.md 6.2).
        if (s[0] == 0x00 && s[1] == 9) { // SET_CONFIGURATION
            int ok = value == 0 || value == d->info.dev.config_value;
            finish(d, r, ok ? 0 : -UB_LINUX_EPIPE, 0);
            unlock();
            return 0;
        }
        if (s[0] == 0x23 && s[1] == 3 && value == 4) { // port reset from vhci
            finish(d, r, 0, 0);
            unlock();
            return 0;
        }
        if (s[0] == 0x01 && s[1] == 11 && value != 0) { // SET_INTERFACE to another alternate setting
            UB_LOGW("usb: alternate setting %u of interface %u not supported yet", value, s[4]);
            finish(d, r, -UB_LINUX_EPIPE, 0);
            unlock();
            return 0;
        }
    }
    int qi = control ? 0 : qindex((uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0)));
    epq_t *q = &d->q[qi];
    if (q->tail) {
        q->tail->next = r;
    } else {
        q->head = r;
    }
    q->tail = r;
    unlock();
    kick(d);
    return 0;
}

static void t_unlink(ub_backend_t *b, void *h, ub_urb_t *urb)
{
    (void)b;
    tdev_t *d = h;
    lock();
    for (int qi = 0; qi < NQ; qi++) {
        epq_t *q = &d->q[qi];
        if (q->active && q->active->urb == urb) {
            // Control transfers cannot be cancelled: they finish quickly.
            if (qi != 0) {
                q->active->unlinked = 1;
            }
            unlock();
            kick(d);
            return;
        }
        for (rec_t *r = q->head; r; r = r->next) {
            if (r->urb == urb) {
                r->unlinked = 1;
                unlock();
                kick(d);
                return;
            }
        }
    }
    unlock(); // already completed
}

static void close_cb(void *arg)
{
    tdev_t *d = arg;
    lock();
    pump(d); // aborts and completes everything, as closing is set
    if (!d->gone) {
        for (int k = 0; k < d->neps; k++) {
            epq_t *q = &d->q[qindex(d->eps[k].addr)];
            if (q->opened && q->active == NULL) {
                tuh_edpt_close(d->daddr, d->eps[k].addr);
                q->opened = 0;
            }
        }
    }
    unlock();
}

static void t_close(ub_backend_t *b, void *h)
{
    (void)b;
    tdev_t *d = h;
    lock();
    if (!d->open) {
        unlock();
        return;
    }
    d->closing = 1;
    unlock();
    defer(close_cb, d);
    for (int waited = 0; waited < CLOSE_WAIT_MS; waited += 10) {
        lock();
        int left = d->inflight;
        unlock();
        if (left == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    lock();
    // Anything still out (a control transfer the device never answers, or
    // the device is gone): report it now; a late callback finds nothing.
    for (int qi = 0; qi < NQ; qi++) {
        epq_t *q = &d->q[qi];
        if (q->active) {
            rec_t *a = q->active;
            q->active = NULL;
            q->gen++;
            finish(d, a, -UB_LINUX_ESHUTDOWN, 0);
            if (qi == 0 && ctrl_owner == d) {
                // Let the other devices' control transfers go (from the
                // TinyUSB task: this is a session's thread).
                ctrl_owner = NULL;
                for (int i = 0; i < MAX_DEVS; i++) {
                    if (devs[i].used && &devs[i] != d && devs[i].q[0].head != NULL) {
                        kick(&devs[i]);
                    }
                }
            }
        }
        while (q->head) {
            rec_t *r = q->head;
            q->head = r->next;
            finish(d, r, -UB_LINUX_ESHUTDOWN, 0);
        }
        q->tail = NULL;
    }
    d->done = NULL;
    d->open = 0;
    d->closing = 0;
    if (d->gone) {
        d->used = 0;
        d->gone = 0;
    }
    unlock();
}

static const ub_backend_ops_t ops = {
    .list = t_list,
    .open = t_open,
    .ep_type = t_ep_type,
    .submit = t_submit,
    .unlink = t_unlink,
    .close = t_close,
};

// ---- stuck setup watchdog (TinyUSB task) ----
//
// The USB 2 drive on the test board sometimes never answers its first
// request after a port reset; TinyUSB gives up on it after two tries, and
// from then on even the other ports' new devices fail at address 0. So every
// 2 s the hubs are asked for their ports' status; a port with a device
// connected for 10 s and nothing mounted behind it restarts TinyUSB (as a
// replug of everything: open sessions end and the peers attach again). At
// most 4 tries in a row; a scan without a stuck port starts the count again.

#define WD_PORTS 7
static struct {
    uint8_t hub;          // hub address being asked, 0 when idle
    uint8_t port;
    TickType_t since[CFG_TUH_DEVICE_MAX + CFG_TUH_HUB + 1][WD_PORTS + 1];
    int stuck;            // a port stuck long enough in this scan
    int tries;
    tusb_control_request_t setup;
} wd;
CFG_TUH_MEM_SECTION static struct {
    TUH_EPBUF_DEF(buf, 64);
} wdx;
static TickType_t last_scan;

static int port_has_device(uint8_t hub, uint8_t port)
{
    for (uint8_t a = 1; a <= CFG_TUH_DEVICE_MAX + CFG_TUH_HUB; a++) {
        tuh_bus_info_t bi;
        if (tuh_mounted(a) && tuh_bus_info_get(a, &bi) && bi.hub_addr == hub && bi.hub_port == port) {
            return 1;
        }
    }
    return 0;
}

static void wd_next(void);

static void wd_cb(tuh_xfer_t *x)
{
    if (x->result == XFER_RESULT_SUCCESS && x->actual_len >= 2) {
        uint16_t st = (uint16_t)(wdx.buf[0] | wdx.buf[1] << 8);
        TickType_t *s = &wd.since[wd.hub][wd.port];
        if ((st & 1) && !port_has_device(wd.hub, wd.port)) {
            if (*s == 0) {
                *s = xTaskGetTickCount();
            } else if (xTaskGetTickCount() - *s >= pdMS_TO_TICKS(10000)) {
                wd.stuck = 1;
            }
        } else {
            *s = 0;
        }
    }
    wd.port++;
    wd_next();
}

// Asks the next port (GET_STATUS, hub class); at the end of a scan decides.
static void wd_next(void)
{
    for (; wd.hub <= CFG_TUH_DEVICE_MAX + CFG_TUH_HUB; wd.hub++, wd.port = 1) {
        tusb_desc_device_t dd;
        if (!tuh_mounted(wd.hub) || !tuh_descriptor_get_device_local(wd.hub, &dd) || dd.bDeviceClass != TUSB_CLASS_HUB) {
            continue;
        }
        if (wd.port <= WD_PORTS) {
            wd.setup = (tusb_control_request_t){.bmRequestType = 0xA3, .bRequest = 0, .wValue = 0,
                                                .wIndex = wd.port, .wLength = 4};
            tuh_xfer_t x = {.daddr = wd.hub, .ep_addr = 0, .setup = &wd.setup, .buffer = wdx.buf,
                            .complete_cb = wd_cb, .user_data = 0};
            if (tuh_control_xfer(&x)) {
                return; // wd_cb goes on
            }
        }
    }
    // Scan done. The count of tries starts again only when no port waits.
    int pending = 0;
    for (size_t h = 0; h < sizeof(wd.since) / sizeof(wd.since[0]); h++) {
        for (int p = 0; p <= WD_PORTS; p++) {
            pending |= wd.since[h][p] != 0;
        }
    }
    if (!wd.stuck) {
        if (!pending) {
            wd.tries = 0;
        }
    } else if (wd.tries < 4) {
        wd.tries++;
        UB_LOGW("usb: a device behind the hub did not answer during setup: starting TinyUSB again (try %d of 4)",
                wd.tries);
        restarting = 1;
    }
    wd.hub = 0;
}

static void wd_scan(void)
{
    if (wd.hub != 0) {
        return; // a scan is still going
    }
    wd.stuck = 0;
    wd.hub = 1;
    wd.port = 1;
    wd_next();
}

// ---- start ----

static tusb_rhport_init_t rinit = {.role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_HIGH};

// TinyUSB again from scratch (TinyUSB task, outside tuh_task). Open
// sessions end as on an unplug.
static void restart_stack(void)
{
    lock(); // held throughout: sessions wait, and defer() sees restarting
    for (int i = 0; i < MAX_DEVS; i++) {
        tdev_t *d = &devs[i];
        if (d->used && d->open && !d->gone) {
            d->gone = 1;
            if (d->done) {
                d->done(d->done_arg, NULL);
            }
        } else if (d->used && !d->open) {
            d->used = 0;
        }
    }
    tuh_deinit(RHPORT);
    ctrl_owner = NULL;
    memset(wd.since, 0, sizeof(wd.since));
    wd.hub = 0;
    vTaskDelay(pdMS_TO_TICKS(500));
    if (!tusb_init(RHPORT, &rinit)) {
        UB_LOGE("usb: TinyUSB did not start again");
    }
    last_scan = xTaskGetTickCount();
    restarting = 0;
    unlock();
}

static void tusb_task(void *arg)
{
    (void)arg;
    for (;;) {
        tuh_task_ext(100, false);
        if (restarting) {
            restart_stack();
        } else if (xTaskGetTickCount() - last_scan >= pdMS_TO_TICKS(2000)) {
            last_scan = xTaskGetTickCount();
            wd_scan();
        }
    }
}

ub_backend_t *ub_tusb_start(void)
{
    static int started;
    if (started) {
        return &backend;
    }
    lk = xSemaphoreCreateRecursiveMutex();
    devs = heap_caps_calloc(MAX_DEVS, sizeof(tdev_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (devs == NULL) {
        devs = calloc(MAX_DEVS, sizeof(tdev_t));
    }
    if (devs == NULL || lk == NULL) {
        UB_LOGE("usb: TinyUSB backend: out of memory");
        return NULL;
    }
    usb_phy_config_t pc = {
        .controller = USB_PHY_CTRL_OTG,
        .target = USB_PHY_TARGET_UTMI,
        .otg_mode = USB_OTG_MODE_HOST,
        .otg_speed = USB_PHY_SPEED_UNDEFINED,
    };
    static usb_phy_handle_t phy;
    if (usb_new_phy(&pc, &phy) != ESP_OK) {
        UB_LOGE("usb: TinyUSB: the USB PHY did not start");
        return NULL;
    }
    if (!tusb_init(RHPORT, &rinit)) {
        UB_LOGE("usb: TinyUSB host did not start");
        return NULL;
    }
    xTaskCreatePinnedToCore(tusb_task, "tusb", 6144, NULL, 10, NULL, 0);
    backend.ops = &ops;
    backend.ctx = NULL;
    started = 1;
    UB_LOGI("usb: host ready on the high speed port with TinyUSB (high speed, hubs with split transactions), "
            "waiting for devices");
    return &backend;
}
