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
//
// Isochronous endpoints (audio): TinyUSB moves one packet per transfer, in
// the endpoint's service interval. An isochronous URB carries several
// packets (snd-usb-audio sends a few milliseconds' worth, and keeps several
// URBs in flight), so its packets go one after another from the completion
// callback, and the next URB of the queue follows the last packet the same
// way, so the stream has no gap while URBs are queued. A packet that could
// not go in its frame (the callback came too late) is reported as missed
// (-EXDEV) in the URB, as Linux host controllers do, and the stream keeps to
// the device's clock. The alternate setting picks the endpoints:
// SET_INTERFACE closes the old setting's endpoints and the new ones open on
// their first URB.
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
// The (micro)frame number, for isochronous timing.
#include "host/hcd.h"
// Hub requests: switching one port off and on.
#include "host/hub.h"
#include "ub_log.h"
#include "ub_throttle.h"

#define RHPORT 1          // the high speed OTG port
// Devices TinyUSB may mount (hubs take no entry), with room for a device
// being set up again while its old entry is still in use.
#define MAX_DEVS (CFG_TUH_DEVICE_MAX + 4)
#define MAX_EPS 64        // of every alternate setting
#define MAX_IFACES 16
#define NQ 32             // queues: control (0), OUT 1..15, IN 16..31
#define CFG_MAX CFG_TUH_ENUMERATION_BUFSIZE
#define CLOSE_WAIT_MS 3000
// TinyUSB moves at most 65535 bytes per transfer (16 bit length), and
// usb-storage sends 120 KiB and more per command: longer URBs go in chunks
// of whole packets.
#define CHUNK 32768

// Isochronous streams, for the whole board: endpoints streaming at once,
// URBs queued per endpoint (snd-usb-audio keeps up to 12 in flight), and
// bytes queued (in PSRAM). A stream only starts (SET_INTERFACE to a setting
// with isochronous endpoints) while internal RAM has the 48 KB the node
// keeps for new sessions (UB_SESSION_MIN_INTERNAL) and some to spare: its
// URBs and buffers are in PSRAM, but its traffic uses network buffers.
#define ISO_EPS_MAX 4
#define ISO_QUEUE_MAX 24
#define ISO_BYTES_MAX (512 * 1024)
#define ISO_MIN_INTERNAL (56 * 1024)

// Bulk transfers while an isochronous stream runs: limited to a rate set by
// ub_throttle (components/ubproto) from how the stream fares, in chunks of
// THR_CHUNK, so a drive being read never makes audio late. A chunk waits for
// tokens at most a few tens of milliseconds at the floor rate, far inside a
// SCSI command's timeout. Off with CONFIG_UB_USB_BULK_THROTTLE.
#ifdef CONFIG_UB_USB_BULK_THROTTLE
#define THR_ENABLED 1
#else
#define THR_ENABLED 0
#endif
#define THR_CHUNK 4096
#define THR_START (512 * 1024)
#define THR_MIN (64 * 1024)
#define THR_MAX (8 * 1024 * 1024)

typedef struct tdev tdev_t;

typedef struct rec {
    struct rec *next;
    ub_urb_t *urb;
    int unlinked;
    int zlp;                       // OUT: a zero length packet still to send
    int32_t offset;                // bytes of the URB done by earlier chunks
    int32_t chunk;                 // bytes of the chunk on the bus
    tusb_control_request_t setup;  // control: kept until the transfer ends
    int pk;                        // isochronous: the packet on the bus (or next)
    int32_t start_frame;           // isochronous: frame of its first packet, -1 before
    int parked;                    // bulk: its next chunk waits for the throttle's tokens
} rec_t;

typedef struct {
    rec_t *head, *tail;  // waiting
    rec_t *active;       // on the bus
    uint16_t gen;        // bumped when the active transfer is abandoned
    int opened;          // tuh_edpt_open done
    int8_t ep_i;         // the eps[] entry it was opened with
    // Isochronous only.
    uint8_t iso;         // opened as isochronous (counted in iso_open)
    uint8_t slot_known;  // slot holds the frame of the packet on the bus
    uint8_t ran_empty;   // the last URB ended with none waiting
    uint16_t slot;       // that frame (11 bits)
    uint16_t ival;       // frames between packets
    uint16_t mps;
    uint16_t skip;       // packets found missed, to report before the next one goes
    int nurbs;           // URBs queued or on the bus
    TickType_t since;    // when the packet on the bus was handed to TinyUSB
    uint32_t pkts, late, errs, empty, stuck; // for the log when it closes
} epq_t;

typedef struct {
    uint8_t addr, type, iface, alt;
    uint8_t interval;    // bInterval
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
    uint8_t alt[MAX_IFACES];     // the alternate setting in use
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
// Isochronous endpoints open and bytes of isochronous URBs held, board wide
// (under the lock).
static int iso_open;
static int32_t iso_bytes;
// For the bulk throttle (under the lock): running counts of late isochronous
// packets and empty queues, the controller, and its token bucket.
static uint32_t iso_late_total, iso_empty_total;
static ub_throttle_t thr;
static int thr_on;          // limiting now (a stream runs)
static int64_t thr_tokens;  // bytes bulk may still move
static int thr_parked;      // some bulk chunk waits for tokens
static uint32_t thr_bytes;  // bulk bytes moved while limiting
static void (*net_pressure)(uint32_t *waits, uint32_t *drops);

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

static int iface_slot(const tdev_t *d, uint8_t ifnum)
{
    for (int i = 0; i < d->nifaces; i++) {
        if (d->ifaces[i] == ifnum) {
            return i;
        }
    }
    return -1;
}

static uint8_t cur_alt(const tdev_t *d, uint8_t ifnum)
{
    int s = iface_slot(d, ifnum);
    return s >= 0 ? d->alt[s] : 0;
}

// The endpoint at addr in the alternate setting now in use of its interface.
static const ep_t *find_ep(tdev_t *d, uint8_t addr)
{
    for (int i = 0; i < d->neps; i++) {
        if (d->eps[i].addr == addr && d->eps[i].alt == cur_alt(d, d->eps[i].iface)) {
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
            slot = iface_slot(d, (uint8_t)cur_if);
            if (cur_alt == 0 && slot < 0 && d->nifaces < MAX_IFACES) {
                slot = d->nifaces++;
                d->ifaces[slot] = (uint8_t)cur_if;
                d->has_iso[slot] = 0;
                d->alt[slot] = 0;
                int k = d->info.dev.num_interfaces;
                if (k < UB_MAX_INTERFACES) {
                    d->info.dev.interfaces[k] = (ub_interface_t){p[o + 5], p[o + 6], p[o + 7]};
                    d->info.dev.num_interfaces++;
                }
            }
        } else if (type == TUSB_DESC_ENDPOINT && len >= 7) {
            // Every alternate setting's endpoints: audio and video streams
            // have theirs only in settings 1 and up.
            if (d->neps >= MAX_EPS) {
                UB_LOGW("usb: device at address %u has more than %d endpoints in all its settings: the rest are "
                        "not used",
                        d->daddr, MAX_EPS);
                break;
            }
            ep_t *e = &d->eps[d->neps++];
            e->addr = p[o + 2];
            e->type = p[o + 3] & 3;
            e->mps = (uint16_t)((p[o + 4] | p[o + 5] << 8) & 0x7ff);
            e->interval = p[o + 6];
            e->iface = (uint8_t)cur_if;
            e->alt = (uint8_t)cur_alt;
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
    // Hubs are TinyUSB's own: no entry in our table (TinyUSB does not call
    // tuh_mount_cb for them, so an entry taken here would never be freed).
    tusb_desc_device_t hd;
    if (tuh_descriptor_get_device_local(daddr, &hd) && hd.bDeviceClass == TUSB_CLASS_HUB) {
        return true;
    }
#ifdef CONFIG_UB_USB_TEST_REFUSE_ID
    if (CONFIG_UB_USB_TEST_REFUSE_ID[0]) {
        // Test only (menuconfig): this device's first setups are turned down.
        static int refused;
        uint16_t vid = 0, pid = 0;
        char id[10];
        tuh_vid_pid_get(daddr, &vid, &pid);
        snprintf(id, sizeof(id), "%04x:%04x", vid, pid);
        if (strcmp(id, CONFIG_UB_USB_TEST_REFUSE_ID) == 0 && refused < CONFIG_UB_USB_TEST_REFUSE_TIMES) {
            refused++;
            UB_LOGW("usb: test: turning down setup %d of %d of %s", refused, CONFIG_UB_USB_TEST_REFUSE_TIMES, id);
            return false;
        }
    }
#endif
    lock();
    // A slot taken by a setup that then failed (the device is neither set
    // up nor being set up now) was never given back: free those first, so
    // failed setups never use up the table.
    for (int i = 0; i < MAX_DEVS; i++) {
        tdev_t *s = &devs[i];
        if (s->used && !s->ready && !s->open && s->daddr != daddr && !tuh_mounted(s->daddr)) {
            s->used = 0;
        }
    }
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
    if (d == NULL) {
        UB_LOGW("usb: no room in the device table (%d entries): the device at address %u is not listed", MAX_DEVS,
                daddr);
    } else {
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

static void wd_hub_gone(uint8_t daddr);

void tuh_umount_cb(uint8_t daddr)
{
    if (daddr > CFG_TUH_DEVICE_MAX) {
        wd_hub_gone(daddr); // TinyUSB task: the watchdog's own tables
    }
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
    if (status == 0 && urb->type != UB_EP_ISO && urb->dir == UB_DIR_IN && actual < urb->length &&
        (urb->transfer_flags & UB_URB_SHORT_NOT_OK)) {
        status = -UB_LINUX_EREMOTEIO;
    }
    if (d->closing && status == 0) {
        status = -UB_LINUX_ESHUTDOWN;
    }
    urb->status = status;
    urb->actual_length = actual;
    urb->error_count = 0;
    if (urb->type == UB_EP_ISO) {
        // Each packet carries its own result (those never sent still have
        // -EXDEV from t_submit); the URB's status is 0 unless it was
        // cancelled.
        int32_t total = 0;
        for (int i = 0; i < urb->num_iso; i++) {
            total += (int32_t)urb->iso[i].actual_length;
            urb->error_count += urb->iso[i].status != 0;
        }
        urb->actual_length = total;
        urb->start_frame = r->start_frame >= 0 ? r->start_frame : 0;
        iso_bytes -= urb->length;
        d->q[qindex((uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0)))].nurbs--;
    }
    d->inflight--;
    free(r);
    if (d->done) {
        d->done(d->done_arg, urb);
    }
}

static uintptr_t cookie(tdev_t *d, int qi) { return (uintptr_t)((d - devs) << 24 | qi << 16 | d->q[qi].gen); }

static void xfer_cb(tuh_xfer_t *x);

// ---- isochronous (TinyUSB task) ----

// The microframe counter: 14 bits, 8 per 1 ms frame.
static uint16_t uframe_now(void)
{
    uint32_t f = hcd_frame_number(RHPORT);
    return (uint16_t)((hcd_port_speed_get(RHPORT) == TUSB_SPEED_HIGH ? f : f << 3) & 0x3fff);
}

// Frames between an isochronous endpoint's packets.
static uint16_t iso_ival(const tdev_t *d, const ep_t *e)
{
    uint8_t b = e->interval < 1 ? 1 : e->interval > 16 ? 16 : e->interval;
    uint32_t n = 1u << (b - 1);
    if (d->info.dev.speed == UB_SPEED_HIGH) {
        n /= 8; // microframes
    }
    return (uint16_t)(n < 1 ? 1 : n > 1024 ? 1024 : n);
}

// Why this isochronous endpoint cannot be served, or NULL.
static const char *iso_unsupported(const tdev_t *d, const ep_t *e)
{
    uint16_t raw = (uint16_t)(d->cfg[e->desc_off + 4] | d->cfg[e->desc_off + 5] << 8);
    if ((raw >> 11) & 3) {
        return "it sends more than one packet per microframe (high bandwidth), which this host does not do";
    }
    if (d->info.dev.speed == UB_SPEED_HIGH && e->interval < 4) {
        // Every packet is started from the completion of the one before:
        // 1 ms apart works, 125 microseconds does not.
        return "it wants a packet more often than every 1 ms, faster than this bridge serves";
    }
    return NULL;
}

// Whether alternate setting alt of interface ifnum can be served; writes why
// not into why. Lock held.
static int iso_alt_ok(tdev_t *d, uint8_t ifnum, uint8_t alt, char *why, size_t cap)
{
    int need = 0, have = 0;
    for (int i = 0; i < d->neps; i++) {
        const ep_t *e = &d->eps[i];
        if (e->iface != ifnum || e->alt != alt || e->type != UB_EP_ISO) {
            continue;
        }
        const char *no = iso_unsupported(d, e);
        if (no != NULL) {
            snprintf(why, cap, "endpoint 0x%02x: %s", e->addr, no);
            return 0;
        }
        need++;
    }
    if (need == 0) {
        return 1;
    }
    for (int qi = 1; qi < NQ; qi++) {
        if (d->q[qi].opened && d->q[qi].iso && d->eps[d->q[qi].ep_i].iface == ifnum) {
            have++; // closed by this request
        }
    }
    if (iso_open - have + need > ISO_EPS_MAX) {
        snprintf(why, cap, "too many audio or video streams on the board at once (at most %d endpoints)",
                 ISO_EPS_MAX);
        return 0;
    }
    size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_int < ISO_MIN_INTERNAL && alt != cur_alt(d, ifnum)) {
        // (The setting already in use again only resets toggles: allowed.)
        snprintf(why, cap, "only %u KB of internal RAM free, a stream starts with %d KB free", (unsigned)(free_int / 1024),
                 ISO_MIN_INTERNAL / 1024);
        return 0;
    }
    return 1;
}

// After a packet completed, at microframe now: whether the next one can
// still go in the slot after it. If that slot's frame has passed, TinyUSB
// sends the packet in a later service interval (it keeps the endpoint's
// phase), and the slots in between are reported as missed (q->skip). A slot
// is only counted as gone once the last microframe of its frame has started:
// counting one too many would put a gap into data that has none.
static void iso_plan(epq_t *q, uint16_t now)
{
    uint16_t next = (uint16_t)((q->slot + q->ival) & 0x7ff);
    uint16_t du = (uint16_t)((now - (uint16_t)(next * 8 + 7)) & 0x3fff);
    uint32_t k = 0;
    if (du < 0x2000) {
        k = du / (q->ival * 8u) + 1;
    }
    if (k > 4096) {
        k = 4096;
    }
    q->skip = (uint16_t)(q->skip + k < 0xffff ? q->skip + k : 0xffff);
    q->late += k;
    iso_late_total += k;
    q->slot = (uint16_t)((next + q->ival * k) & 0x7ff);
}

// Reports the packets found missed, then puts the next packet of r on the
// bus. 0 when one is on the bus, 1 when none is left. Lock held.
static int iso_next(tdev_t *d, int qi, rec_t *r)
{
    epq_t *q = &d->q[qi];
    ub_urb_t *u = r->urb;
    uint8_t addr = (uint8_t)(u->ep | (u->dir == UB_DIR_IN ? 0x80 : 0));
    for (; r->pk < u->num_iso; r->pk++) {
        ub_iso_desc_t *p = &u->iso[r->pk];
        if (q->skip > 0) {
            q->skip--;
            p->status = -UB_LINUX_EXDEV; // its frame went by
            continue;
        }
        if (p->length > q->mps) {
            p->status = -UB_LINUX_EMSGSIZE;
            q->errs++;
            continue;
        }
        tuh_xfer_t x = {.daddr = d->daddr, .ep_addr = addr, .buflen = p->length,
                        .buffer = p->length > 0 ? u->buf + p->offset : NULL, .complete_cb = xfer_cb,
                        .user_data = cookie(d, qi)};
        if (tuh_edpt_xfer(&x)) {
            q->since = xTaskGetTickCount();
            if (r->start_frame < 0) {
                r->start_frame = q->slot_known ? q->slot : (uframe_now() >> 3) & 0x7ff;
            }
            return 0;
        }
        p->status = -UB_LINUX_EPROTO;
        q->errs++;
    }
    return 1;
}

// A packet of the queue's active URB completed: note it and put the next
// packet, or the next URB's first, on the bus. Lock held.
static void iso_done(tdev_t *d, int qi, rec_t *r, const tuh_xfer_t *x)
{
    epq_t *q = &d->q[qi];
    ub_urb_t *u = r->urb;
    ub_iso_desc_t *p = &u->iso[r->pk];
    int32_t st = map_result(x->result);
    uint32_t got = x->actual_len < p->length ? x->actual_len : p->length;
    p->status = st;
    p->actual_length = st == 0 ? got : 0;
    q->pkts++;
    q->errs += st != 0;
    r->pk++;
    uint16_t now = uframe_now();
    if (!q->slot_known) {
        q->slot = (uint16_t)((now >> 3) & 0x7ff); // the frame it went in, or the one after
        q->slot_known = 1;
    }
    int unlinked = r->unlinked;
    int stop = d->closing || d->gone;
    int planned = 0;
    if (!stop && !unlinked && r->pk < u->num_iso) {
        iso_plan(q, now);
        planned = 1;
        if (iso_next(d, qi, r) == 0) {
            return;
        }
    }
    q->active = NULL;
    finish(d, r, unlinked ? -UB_LINUX_ECONNRESET : 0, 0);
    if (q->head != NULL && !stop) {
        if (!planned) {
            iso_plan(q, now); // the next URB's first packet follows at once
        }
    } else {
        q->slot_known = 0;
        q->skip = 0;
        q->ran_empty = !stop && !unlinked;
    }
    pump(d);
}

// An isochronous packet ends within a few frames. One that has not ended
// after ISO_STUCK_MS (its completion was lost, or the transfer never went)
// would hold the whole stream (the using machine gives up after 10 s): it
// is taken off the bus, reported failed, and the stream goes on. TinyUSB
// task, from its loop.
#define ISO_STUCK_MS 50
static void iso_watch(void)
{
    if (iso_open == 0) {
        return;
    }
    lock();
    TickType_t now = xTaskGetTickCount();
    for (int i = 0; i < MAX_DEVS; i++) {
        tdev_t *d = &devs[i];
        if (!d->used || !d->open || d->gone || d->closing) {
            continue;
        }
        for (int qi = 1; qi < NQ; qi++) {
            epq_t *q = &d->q[qi];
            rec_t *r = q->active;
            if (!q->iso || r == NULL || now - q->since < pdMS_TO_TICKS(ISO_STUCK_MS)) {
                continue;
            }
            ub_urb_t *u = r->urb;
            uint8_t addr = (uint8_t)(u->ep | (u->dir == UB_DIR_IN ? 0x80 : 0));
            tuh_edpt_abort_xfer(d->daddr, addr);
            q->gen++; // a completion that still comes is ignored
            if (q->stuck++ < 5) {
                UB_LOGW("usb: %s: isochronous packet on endpoint 0x%02x did not end in %d ms: dropped, the stream "
                        "goes on",
                        d->info.dev.busid, addr, ISO_STUCK_MS);
            }
            u->iso[r->pk].status = -UB_LINUX_EPROTO;
            u->iso[r->pk].actual_length = 0;
            q->errs++;
            r->pk++;
            q->slot_known = 0;
            q->skip = 0;
            if (!r->unlinked && r->pk < u->num_iso && iso_next(d, qi, r) == 0) {
                continue;
            }
            q->active = NULL;
            finish(d, r, r->unlinked ? -UB_LINUX_ECONNRESET : 0, 0);
            pump(d);
        }
    }
    unlock();
}

// The queue's endpoint is closed (or went with its device): forget it, and
// for an isochronous one say what its stream went through. Lock held.
static void q_forget(tdev_t *d, int qi)
{
    epq_t *q = &d->q[qi];
    if (q->opened && q->iso) {
        iso_open--;
        UB_LOGI("usb: %s: isochronous endpoint 0x%02x stopped: %u packets, %u missed (late), %u failed, %u never "
                "ended, queue ran empty %u times",
                d->info.dev.busid, d->eps[q->ep_i].addr, (unsigned)q->pkts, (unsigned)q->late, (unsigned)q->errs,
                (unsigned)q->stuck, (unsigned)q->empty);
    }
    q->opened = 0;
    q->iso = 0;
    q->slot_known = 0;
    q->skip = 0;
    q->ran_empty = 0;
}

// Closes the queue's endpoint and fails what it holds. TinyUSB task, lock held.
static void q_close(tdev_t *d, int qi, int32_t status)
{
    epq_t *q = &d->q[qi];
    if (!d->gone) {
        tuh_edpt_close(d->daddr, d->eps[q->ep_i].addr); // also stops what is on the bus
    }
    q->gen++;
    rec_t *a = q->active;
    q->active = NULL;
    if (a != NULL) {
        finish(d, a, status, 0);
    }
    while (q->head) {
        rec_t *r = q->head;
        q->head = r->next;
        finish(d, r, status, 0);
    }
    q->tail = NULL;
    q_forget(d, qi);
}

// SET_INTERFACE went through: a new setting closes the old one's endpoints
// (their URBs fail), and its own open with their first URB. The same
// setting again only resets the data toggles, as the device does. Lock held.
static void set_alt(tdev_t *d, uint8_t ifnum, uint8_t alt)
{
    int si = iface_slot(d, ifnum);
    uint8_t old = si >= 0 ? d->alt[si] : 0;
    for (int qi = 1; qi < NQ; qi++) {
        epq_t *q = &d->q[qi];
        if (!q->opened || d->eps[q->ep_i].iface != ifnum) {
            continue;
        }
        if (alt == old) {
            usbh_edpt_clear_stall(d->daddr, d->eps[q->ep_i].addr);
        } else {
            q_close(d, qi, -UB_LINUX_ESHUTDOWN);
        }
    }
    if (si >= 0) {
        d->alt[si] = alt;
    }
}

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
    if (urb->type == UB_EP_ISO) {
        iso_done(d, qi, r, x);
        unlock();
        return;
    }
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
            set_alt(d, s[4], s[2]);
        } else if (status == 0 && s[0] == 0x00 && s[1] == 9) {
            // SET_CONFIGURATION (the active one, see t_submit): every
            // interface is back in setting 0, every endpoint at DATA0.
            for (int k = 0; k < d->nifaces; k++) {
                set_alt(d, d->ifaces[k], 0);
            }
            for (int k = 1; k < NQ; k++) {
                if (d->q[k].opened) {
                    usbh_edpt_clear_stall(d->daddr, d->eps[d->q[k].ep_i].addr);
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
    if (thr_on && urb->type == UB_EP_BULK) {
        // Audio streams: small chunks, each paid for with tokens; without
        // tokens it waits (parked) for thr_tick.
        if (r->chunk > THR_CHUNK) {
            r->chunk = THR_CHUNK;
        }
        if (thr_tokens <= 0) {
            r->parked = 1;
            r->chunk = 0;
            thr_parked = 1;
            return 0;
        }
        thr_tokens -= r->chunk;
        thr_bytes += (uint32_t)r->chunk;
    }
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
    if (e == NULL || e->type != urb->type) {
        // Gone with a SET_INTERFACE since the URB was read, or the address
        // has another type in the new setting.
        return -UB_LINUX_EPIPE;
    }
    if (urb->type == UB_EP_ISO) {
        if (!q->opened) {
            const char *no = iso_unsupported(d, e);
            if (no != NULL || iso_open >= ISO_EPS_MAX) {
                UB_LOGW("usb: %s: isochronous endpoint 0x%02x refused: %s", d->info.dev.busid, addr,
                        no ? no : "too many streams on the board at once");
                return -UB_LINUX_ENOSPC;
            }
            if (!tuh_edpt_open(d->daddr, (const tusb_desc_endpoint_t *)&d->cfg[e->desc_off])) {
                // The DWC2 driver keeps room on the hub's transaction
                // translator for each full speed stream behind it.
                UB_LOGW("usb: %s: isochronous endpoint 0x%02x (%u bytes) could not be opened: no room left in the "
                        "frame on its hub, or no endpoint slot",
                        d->info.dev.busid, addr, e->mps);
                return -UB_LINUX_ENOSPC;
            }
            q->opened = 1;
            q->ep_i = (int8_t)(e - d->eps);
            q->iso = 1;
            iso_open++;
            q->mps = e->mps;
            q->ival = iso_ival(d, e);
            q->slot_known = 0;
            q->skip = 0;
            q->pkts = q->late = q->errs = q->empty = q->stuck = 0;
            UB_LOGI("usb: %s: isochronous %s endpoint 0x%02x started: up to %u bytes every %u ms", d->info.dev.busid,
                    (addr & 0x80) ? "IN" : "OUT", addr, e->mps, q->ival);
        } else if (q->ran_empty) {
            q->empty++; // the stream had stopped for want of URBs
            iso_empty_total++;
        }
        q->ran_empty = 0;
        r->pk = 0;
        r->start_frame = -1;
        q->active = r;
        if (iso_next(d, qi, r) != 0) {
            q->active = NULL;
            finish(d, r, 0, 0); // every packet already reported (missed or refused)
        }
        return 0;
    }
    if (!q->opened) {
        if (!tuh_edpt_open(d->daddr, (const tusb_desc_endpoint_t *)&d->cfg[e->desc_off])) {
            return -UB_LINUX_EPROTO;
        }
        q->opened = 1;
        q->ep_i = (int8_t)(e - d->eps);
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
        // (A parked chunk of a device that is gone is finished here too:
        // no callback will ever come for it.)
        if (a != NULL && (a->unlinked || d->closing) && qi != 0 && (!d->gone || a->parked)) {
            uint8_t addr = (uint8_t)(a->urb->ep | (a->urb->dir == UB_DIR_IN ? 0x80 : 0));
            // A parked chunk has nothing on the bus to abort.
            if (a->parked || tuh_edpt_abort_xfer(d->daddr, addr)) {
                q->active = NULL;
                q->gen++;
                q->slot_known = 0; // an isochronous stream starts over with the next URB
                q->skip = 0;
                q->ran_empty = 0;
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
        if (q->active == NULL && q->head == NULL) {
            // Nothing left of an isochronous stream: the next URB starts a
            // new one (its slot is found when its first packet completes).
            q->slot_known = 0;
            q->skip = 0;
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

// A USB-C billboard device (class 0x11): a dock or adapter tells with it
// that its display (alternate) mode is not in use, as on a USB-A port.
// Nothing to share.
#define BILLBOARD_WHY "USB-C display mode not available here (billboard)"
static int is_billboard(const tdev_t *d)
{
    const ub_usb_device_t *r = &d->info.dev;
    if (r->dev_class == 0x11) {
        return 1;
    }
    for (int k = 0; k < r->num_interfaces; k++) {
        if (r->interfaces[k].cls != 0x11) {
            return 0;
        }
    }
    return r->num_interfaces > 0;
}

static int t_list(ub_backend_t *b, ub_devinfo_t *out, int max)
{
    (void)b;
    lock();
    int n = 0;
    for (int i = 0; i < MAX_DEVS && n < max; i++) {
        tdev_t *d = &devs[i];
        if (d->used && d->ready && !d->gone) {
            out[n] = d->info;
            snprintf(out[n].unavailable, sizeof(out[n].unavailable), "%s", is_billboard(d) ? BILLBOARD_WHY : "");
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
    if (is_billboard(d)) {
        unlock();
        return UB_ST_NODEV; // never shared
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
    // The generations carry on: a late callback of the last session's
    // transfer must not match this session's first one.
    uint16_t gens[NQ];
    for (int i = 0; i < NQ; i++) {
        gens[i] = (uint16_t)(d->q[i].gen + 1);
    }
    memset(d->q, 0, sizeof(d->q));
    for (int i = 0; i < NQ; i++) {
        d->q[i].gen = gens[i];
    }
    // As the using machine sees a new device: every interface in setting 0
    // (its SET_CONFIGURATION, passed to the device, makes that true there).
    memset(d->alt, 0, sizeof(d->alt));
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
    int iso = urb->type == UB_EP_ISO;
    if (!control && find_ep(d, (uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0))) == NULL) {
        unlock();
        return -UB_LINUX_EPIPE;
    }
    if (iso) {
        // Bounded per endpoint and for the board, so a stream never grows
        // without end while the device or the network falls behind.
        epq_t *q = &d->q[qindex((uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0)))];
        if (urb->num_iso <= 0 || q->nurbs >= ISO_QUEUE_MAX || iso_bytes + urb->length > ISO_BYTES_MAX) {
            unlock();
            return -UB_LINUX_ENOMEM;
        }
    }
    // Isochronous records come and go a few hundred times a second: PSRAM.
    rec_t *r = iso ? ub_list_calloc(1, sizeof(*r)) : calloc(1, sizeof(*r));
    if (r == NULL) {
        unlock();
        return -UB_LINUX_ENOMEM;
    }
    r->urb = urb;
    r->start_frame = -1;
    urb->backend_priv = r;
    d->inflight++;
    if (iso) {
        for (int i = 0; i < urb->num_iso; i++) {
            urb->iso[i].actual_length = 0;
            urb->iso[i].status = -UB_LINUX_EXDEV; // until it is sent or received
        }
        iso_bytes += urb->length;
        d->q[qindex((uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0)))].nurbs++;
    }
    if (control) {
        const uint8_t *s = urb->setup;
        uint16_t value = (uint16_t)(s[2] | s[3] << 8);
        // Requests the host stack has done or must not pass on, as the
        // ESP-IDF backend does (PROTOCOL.md 6.2).
        if (s[0] == 0x00 && s[1] == 9 && !(value != 0 && value == d->info.dev.config_value)) {
            // SET_CONFIGURATION to 0 is answered here; to another
            // configuration is refused (not supported yet).
            finish(d, r, value == 0 ? 0 : -UB_LINUX_EPIPE, 0);
            unlock();
            return 0;
        }
        // SET_CONFIGURATION to the active configuration goes to the device:
        // it sets the data toggle of every endpoint back to DATA0 (USB 2.0
        // 9.1.1.5), and xfer_cb does the same on our side. A new session
        // needs that: after an earlier session the toggles are anywhere, and
        // the first bulk transfer would be lost (a storage device then gets
        // reset again and again by the using machine).
        if (s[0] == 0x23 && s[1] == 3 && value == 4) { // port reset from vhci
            finish(d, r, 0, 0);
            unlock();
            return 0;
        }
        if (s[0] == 0x01 && s[1] == 11) {
            // SET_INTERFACE goes to the device; xfer_cb then closes the old
            // setting's endpoints (set_alt). A setting with isochronous
            // endpoints the board cannot serve now is refused here, before
            // the device starts a stream: the using machine sees a stall.
            char why[128];
            if (!iso_alt_ok(d, s[4], (uint8_t)value, why, sizeof(why))) {
                UB_LOGW("usb: %s: alternate setting %u of interface %u refused: %s", d->info.dev.busid, value, s[4],
                        why);
                finish(d, r, -UB_LINUX_EPIPE, 0);
                unlock();
                return 0;
            }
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
    for (int qi = 1; qi < NQ; qi++) {
        epq_t *q = &d->q[qi];
        if (q->opened && q->active == NULL) {
            if (!d->gone) {
                tuh_edpt_close(d->daddr, d->eps[q->ep_i].addr);
            }
            q_forget(d, qi);
        }
    }
    unlock();
}

// An endpoint t_close could not close (its transfer never ended): closed
// now, unless a new session has the device. TinyUSB task.
static void late_close_cb(void *arg)
{
    uintptr_t v = (uintptr_t)arg;
    lock();
    tdev_t *d = by_addr((uint8_t)(v >> 8));
    // Also when a new session has the device: it is queued ahead of that
    // session's first transfer, and an open of its own would be a second
    // entry (and for a split isochronous endpoint a second reservation).
    if (d != NULL) {
        tuh_edpt_close(d->daddr, (uint8_t)v);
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
        if (qi != 0 && q->opened) {
            if (!d->gone) {
                // From the TinyUSB task: a held isochronous endpoint would
                // keep its share of the hub's frame.
                defer(late_close_cb, (void *)(uintptr_t)(d->daddr << 8 | d->eps[q->ep_i].addr));
            }
            q_forget(d, qi);
        }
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

// ---- hubs: their ports, limits and the stuck setup watchdog (TinyUSB task) ----
//
// Every 2 s each hub is asked for its descriptor (once) and its ports'
// status (GET_STATUS). That gives the page its tree, notes over-current,
// and finds ports where a device is connected but not set up after 10 s.
// The USB 2 drive on the test board sometimes never answers its first
// request after a port reset, and TinyUSB then gives up on it. Such a port
// is switched off and on (PORT_POWER, which also works logically on a hub
// that switches all ports together), at most twice. If that does not help
// and other ports wait too (setup itself stuck), TinyUSB starts again (as a
// replug of everything: open sessions end and the peers attach again), at
// most 4 times in a row; if only that port waits, it alone is given up. A port that
// TinyUSB left unconfigured for lack of room (tuh_enum_failed_cb) is never
// counted: neither would give it room.

#define WD_PORTS UB_TUSB_HUB_PORTS
#define NADDR (CFG_TUH_DEVICE_MAX + CFG_TUH_HUB + 1)
#define STUCK_MS 10000
#define CYCLE_OFF_MS 1000
#define CYCLES_MAX 2
#define UB_TUSB_AUTO_RETRY_S CONFIG_UB_USB_AUTO_RETRY_S
#define UB_STR_(x) #x
#define UB_STR(x) UB_STR_(x)
typedef struct {
    TickType_t since;     // connected without a device since (0: not waiting)
    uint16_t status;      // last wPortStatus
    uint8_t limit;        // UB_TUSB_PORT_LIMIT_* while TinyUSB left it unconfigured
    uint8_t cycles;       // power cycles in a row
    uint8_t no_answer;    // given up on it
    uint8_t oc;           // over-current now
    uint8_t off;          // switched off by us after a limit (see tuh_enum_failed_cb); on again by retry or restart
    uint8_t off_pending;  // switch it off at the next tick
    uint8_t retry_pending; // switch it on again at the next tick (ub_tusb_port_retry)
    uint8_t cycle_pending; // switch it off and on at the next tick (Retry on a port that did not answer)
    uint8_t auto_retry;   // the pending retry is the automatic one (for the log)
    TickType_t off_at;    // when it was switched off (for the automatic retry)
} wport_t;
static struct {
    uint8_t hub;          // hub address being asked, 0 when idle
    uint8_t port;
    wport_t p[NADDR][WD_PORTS + 1];
    int stuck;            // a port still stuck after its power cycles, in this scan
    uint8_t stuck_hub, stuck_port;
    int tries;
    tusb_control_request_t setup;
    // the port being switched off and on: 1 off asked, 2 off (on at cyc_on_at), 3 on asked
    int cyc;
    uint8_t cyc_hub, cyc_port;
    TickType_t cyc_on_at;
    tusb_control_request_t hsetup;
} wd;
// Hub descriptors, read once per hub.
static struct {
    uint8_t read;
    uint8_t nports;
    uint8_t power;        // 0 all ports together, 1 per port, 2 not switched
} hubd[NADDR];
CFG_TUH_MEM_SECTION static struct {
    TUH_EPBUF_DEF(buf, 64);
} wdx;
static TickType_t last_scan;
static TickType_t restarted_at; // the last restart of TinyUSB by the watchdog
// The tree for the page: made at the end of each scan, read under the lock.
static ub_tusb_hub_t hubsnap[CFG_TUH_HUB];
static int nhubsnap;
static ub_tusb_usage_t usage_snap; // the DWC2 figures, read in the TinyUSB task

static int is_hub(uint8_t a)
{
    tusb_desc_device_t dd;
    return a > CFG_TUH_DEVICE_MAX && tuh_mounted(a) && tuh_descriptor_get_device_local(a, &dd) &&
           dd.bDeviceClass == TUSB_CLASS_HUB;
}

static int port_has_device(uint8_t hub, uint8_t port)
{
    for (uint8_t a = 1; a < NADDR; a++) {
        tuh_bus_info_t bi;
        if (tuh_mounted(a) && tuh_bus_info_get(a, &bi) && bi.hub_addr == hub && bi.hub_port == port) {
            return 1;
        }
    }
    return 0;
}

// "1-1.3 port 2", or "the port" for the root.
static void port_name(uint8_t hub, uint8_t port, char *out, size_t cap)
{
    if (hub == 0) {
        snprintf(out, cap, "the port");
        return;
    }
    char b[32];
    make_busid(hub, b, sizeof(b));
    snprintf(out, cap, "%s port %u", b, port);
}

static void note_oc(uint8_t hub, uint8_t port, int active)
{
    if (hub >= NADDR || port > WD_PORTS) {
        return;
    }
    wport_t *w = &wd.p[hub][port];
    if (w->oc == (active != 0)) {
        return;
    }
    w->oc = active != 0;
    char n[48];
    port_name(hub, port, n, sizeof(n));
    if (port == 0) {
        if (active) {
            UB_LOGW("usb: over-current on hub %s: a device draws more than it can give (use a powered hub)", n);
        } else {
            UB_LOGI("usb: over-current on hub %s is over", n);
        }
    } else if (active) {
        UB_LOGW("usb: over-current on %s: the hub switched it off (a device draws too much: use a powered hub)", n);
    } else {
        UB_LOGI("usb: over-current on %s is over", n);
    }
}

// TinyUSB (patch 2, see components/tinyusb/VENDORED.md).
void tuh_hub_over_current_cb(uint8_t hub_addr, uint8_t hub_port, bool active) { note_oc(hub_addr, hub_port, active); }

// TinyUSB (patches 3 and 5, see VENDORED.md): a device left unconfigured for lack of
// room; TinyUSB disables its hub port and goes on with the other ports. Some
// devices then reconnect by themselves (a Yealink CP700 with a too long
// descriptor did, 2.3 s after the port was disabled: C_PORT_CONNECTION with
// the port still connected), and the hub driver sets them up again, every
// few seconds. So the port's power is also switched off here: it stays off,
// with the reason on the page, until Retry (ub_tusb_port_retry), the
// automatic retry (off_tick, every UB_TUSB_AUTO_RETRY_S) or a restart. The
// watchdog never power cycles such a port.
void tuh_enum_failed_cb(uint8_t rhport, uint8_t hub_addr, uint8_t hub_port, uint8_t reason)
{
    (void)rhport;
    char n[48];
    port_name(hub_addr, hub_port, n, sizeof(n));
    int limit = reason == TUH_ENUM_FAIL_NO_ADDRESS ? UB_TUSB_PORT_LIMIT_ADDR : UB_TUSB_PORT_LIMIT_CONFIG;
    int on_hub = hub_addr != 0 && hub_addr < NADDR && hub_port >= 1 && hub_port <= WD_PORTS;
    const char *after = on_hub ? "that port is switched off and tried again every " UB_STR(UB_TUSB_AUTO_RETRY_S)
                                 " s (Retry on the page does it now)"
                               : "the board's port stays unused until the device is unplugged";
    if (reason == TUH_ENUM_FAIL_NO_ADDRESS) {
        UB_LOGW("usb: the device on %s was not set up: too many devices or hubs (at most %d devices and %d hubs); %s",
                n, CFG_TUH_DEVICE_MAX, CFG_TUH_HUB, after);
    } else {
        UB_LOGW("usb: the device on %s was not set up: its configuration descriptor is longer than %d bytes; %s", n,
                CFG_TUH_ENUMERATION_BUFSIZE, after);
    }
    if (hub_addr < NADDR && hub_port <= WD_PORTS) {
        wport_t *w = &wd.p[hub_addr][hub_port];
        w->limit = (uint8_t)limit;
        w->since = 0;
        w->off_pending = (uint8_t)on_hub;
    }
}

static void off_cb(tuh_xfer_t *x)
{
    if (x->result != XFER_RESULT_SUCCESS) {
        UB_LOGW("usb: the hub did not switch port %u's power", (unsigned)x->setup->wIndex);
    }
}

static void retry_take(void);

// From the task loop: switch off the ports refused for a limit, and on
// again those asked for by Retry. A port switched off is also switched on
// again by itself every UB_TUSB_AUTO_RETRY_S: room may have come free, and a
// device unplugged from a port without power is only noticed that way.
static void cyc_begin(uint8_t hub, uint8_t port);
static void off_tick(void)
{
    retry_take();
    TickType_t now = xTaskGetTickCount();
    for (uint8_t a = 1; a < NADDR; a++) {
        for (uint8_t p = 1; p <= WD_PORTS; p++) {
            wport_t *w = &wd.p[a][p];
            if (w->cycle_pending) {
                if (wd.cyc) {
                    return; // another port is being switched off and on: next tick
                }
                // A fresh start for this port: switched off and on now, then the
                // watchdog's own tries again if it still does not answer.
                w->cycle_pending = 0;
                w->no_answer = 0;
                w->cycles = 0;
                w->since = 0;
                char n[48];
                port_name(a, p, n, sizeof(n));
                UB_LOGI("usb: %s switched off and on (Retry)", n);
                cyc_begin(a, p);
                return;
            }
            if (w->off && !w->retry_pending && is_hub(a) &&
                now - w->off_at >= pdMS_TO_TICKS(UB_TUSB_AUTO_RETRY_S * 1000)) {
                w->retry_pending = 1;
                w->auto_retry = 1;
            }
            if (w->retry_pending) {
                if (hub_port_set_feature(a, p, HUB_FEATURE_PORT_POWER, off_cb, 0)) {
                    char n[48];
                    port_name(a, p, n, sizeof(n));
                    UB_LOGI("usb: %s switched on again (%s)", n,
                            w->auto_retry ? "automatic retry, every " UB_STR(UB_TUSB_AUTO_RETRY_S) " s" : "Retry");
                    w->retry_pending = 0;
                    w->auto_retry = 0;
                    w->off = 0;
                    w->off_pending = 0;
                    w->limit = 0;
                    w->since = 0;
                }
                return; // one request per tick
            }
            if (w->off_pending) {
                if (hub_port_clear_feature(a, p, HUB_FEATURE_PORT_POWER, off_cb, 0)) {
                    w->off_pending = 0;
                    w->off = 1;
                    w->off_at = now;
                }
                return;
            }
        }
    }
}

// Retry asked by the page (another task): taken up by retry_take() in the
// TinyUSB task, which owns the hub tables.
static char retry_busid[32];
static int retry_port;

int ub_tusb_port_retry(const char *hub_busid, int port)
{
    int r = -1;
    lock();
    for (int i = 0; i < nhubsnap; i++) {
        if (strcmp(hubsnap[i].busid, hub_busid) == 0 && port >= 1 && port <= hubsnap[i].ports &&
            (hubsnap[i].state[port] == UB_TUSB_PORT_LIMIT_ADDR || hubsnap[i].state[port] == UB_TUSB_PORT_LIMIT_CONFIG ||
             hubsnap[i].state[port] == UB_TUSB_PORT_NO_ANSWER)) {
            snprintf(retry_busid, sizeof(retry_busid), "%s", hub_busid);
            retry_port = port;
            r = 0;
        }
    }
    unlock();
    return r;
}

static void retry_take(void)
{
    char b[32];
    int port;
    lock();
    snprintf(b, sizeof(b), "%s", retry_busid);
    port = retry_port;
    retry_busid[0] = 0;
    unlock();
    if (!b[0]) {
        return;
    }
    for (uint8_t a = CFG_TUH_DEVICE_MAX + 1; a < NADDR; a++) {
        char h[32];
        if (is_hub(a)) {
            make_busid(a, h, sizeof(h));
            if (strcmp(h, b) == 0) {
                if (wd.p[a][port].no_answer) {
                    wd.p[a][port].cycle_pending = 1;
                } else {
                    wd.p[a][port].retry_pending = 1;
                }
            }
        }
    }
}

const char *ub_tusb_port_state_name(int s)
{
    switch (s) {
    case UB_TUSB_PORT_SETTING_UP: return "setting up";
    case UB_TUSB_PORT_LIMIT_ADDR: return "not set up: too many devices or hubs";
    case UB_TUSB_PORT_LIMIT_CONFIG: return "not set up: descriptor too long";
    case UB_TUSB_PORT_NO_ANSWER: return "not set up: did not answer";
    case UB_TUSB_PORT_OVER_CURRENT: return "off: over-current";
    default: return "";
    }
}

// In the DWC2 driver (patch 7, components/tinyusb/VENDORED.md).
void hcd_dwc2_usage(uint8_t rhport, uint16_t *edpt_used, uint16_t *edpt_max, uint8_t *ch_used, uint8_t *ch_max);

void ub_tusb_usage(ub_tusb_usage_t *u)
{
    memset(u, 0, sizeof(*u));
    lock();
    for (int i = 0; i < MAX_DEVS; i++) {
        u->dev_slots_used += devs[i].used ? 1 : 0;
    }
    u->dev_slots = MAX_DEVS;
    u->dev_max = CFG_TUH_DEVICE_MAX;
    u->hub_max = CFG_TUH_HUB;
    u->hubs = nhubsnap;
    u->ep_used = usage_snap.ep_used;
    u->ep_max = usage_snap.ep_max;
    u->ch_used = usage_snap.ch_used;
    u->ch_max = usage_snap.ch_max;
    u->setup_busy = usage_snap.setup_busy;
    unlock();
}

int ub_tusb_hubs(ub_tusb_hub_t *out, int max)
{
    lock();
    int n = nhubsnap < max ? nhubsnap : max;
    memcpy(out, hubsnap, (size_t)n * sizeof(*out));
    unlock();
    return n;
}

// The tree from the last scan (TinyUSB task).
static void snapshot(void)
{
    static const char *const power[] = {"all ports together", "per port", "not switched"};
    static ub_tusb_hub_t t[CFG_TUH_HUB]; // only the TinyUSB task runs this; off its stack
    int n = 0;
    for (uint8_t a = CFG_TUH_DEVICE_MAX + 1; a < NADDR && n < CFG_TUH_HUB; a++) {
        if (!is_hub(a)) {
            continue;
        }
        ub_tusb_hub_t *h = &t[n++];
        memset(h, 0, sizeof(*h));
        make_busid(a, h->busid, sizeof(h->busid));
        tuh_vid_pid_get(a, &h->vid, &h->pid);
        h->ports = hubd[a].nports;
        tusb_speed_t sp = tuh_speed_get(a);
        h->speed = sp == TUSB_SPEED_LOW ? UB_SPEED_LOW : sp == TUSB_SPEED_FULL ? UB_SPEED_FULL : UB_SPEED_HIGH;
        h->power = hubd[a].read ? power[hubd[a].power] : "";
        for (uint8_t p = 1; p <= WD_PORTS && p <= hubd[a].nports; p++) {
            const wport_t *w = &wd.p[a][p];
            h->status[p] = w->status;
            h->state[p] = w->limit                ? w->limit
                          : w->no_answer          ? UB_TUSB_PORT_NO_ANSWER
                          : w->oc                 ? UB_TUSB_PORT_OVER_CURRENT
                          : port_has_device(a, p) ? UB_TUSB_PORT_DEVICE
                          : (w->status & 1)       ? UB_TUSB_PORT_SETTING_UP
                                                  : UB_TUSB_PORT_EMPTY;
        }
    }
    ub_tusb_usage_t us = {0};
    hcd_dwc2_usage(RHPORT, &us.ep_used, &us.ep_max, &us.ch_used, &us.ch_max);
    us.setup_busy = tuh_enum_busy(NULL, NULL);
    lock();
    memcpy(hubsnap, t, (size_t)n * sizeof(t[0]));
    nhubsnap = n;
    usage_snap = us;
    unlock();
}

// ---- switching one port off and on ----

static void cyc_cb(tuh_xfer_t *x)
{
    if (wd.cyc == 1) {
        if (x->result != XFER_RESULT_SUCCESS) {
            UB_LOGW("usb: the hub did not switch the port off");
        }
        wd.cyc = 2;
        wd.cyc_on_at = xTaskGetTickCount() + pdMS_TO_TICKS(CYCLE_OFF_MS);
    } else {
        wd.cyc = 0;
    }
}

static void cyc_start(uint8_t hub, uint8_t port, int n)
{
    char nm[48];
    port_name(hub, port, nm, sizeof(nm));
    UB_LOGW("usb: the device on %s did not answer during setup: switching that port off and on (try %d of %d)", nm, n,
            CYCLES_MAX);
    cyc_begin(hub, port);
}

static void cyc_begin(uint8_t hub, uint8_t port)
{
    wd.cyc_hub = hub;
    wd.cyc_port = port;
    wd.cyc = 1;
    if (!hub_port_clear_feature(hub, port, HUB_FEATURE_PORT_POWER, cyc_cb, 0)) {
        wd.cyc = 0;
    }
}

// From the task loop: switch the port on again once it has been off long enough.
static void cyc_tick(void)
{
    if (wd.cyc == 2 && (int32_t)(xTaskGetTickCount() - wd.cyc_on_at) >= 0) {
        wd.cyc = 3;
        if (!hub_port_set_feature(wd.cyc_hub, wd.cyc_port, HUB_FEATURE_PORT_POWER, cyc_cb, 0)) {
            wd.cyc = 2; // try again next time round
        }
    }
}

// ---- the scan ----

static void wd_next(void);

static void hd_cb(tuh_xfer_t *x)
{
    uint8_t a = wd.hub;
    hubd[a].read = 1;
    if (x->result == XFER_RESULT_SUCCESS && x->actual_len >= 5) {
        uint16_t ch = (uint16_t)(wdx.buf[3] | wdx.buf[4] << 8);
        hubd[a].nports = wdx.buf[2];
        hubd[a].power = (ch & 3) == 0 ? 0 : (ch & 3) == 1 ? 1 : 2;
        char b[32];
        make_busid(a, b, sizeof(b));
        uint16_t vid = 0, pid = 0;
        tuh_vid_pid_get(a, &vid, &pid);
        static const char *const power[] = {"all ports together", "per port", "not switched"};
        static const char *const oc[] = {"for all ports", "per port", "none", "none"};
        UB_LOGI("usb: hub %s %04x:%04x, %u ports, port power %s, over-current protection %s", b, vid, pid,
                hubd[a].nports, power[hubd[a].power], oc[(ch >> 3) & 3]);
    } else {
        hubd[a].nports = WD_PORTS; // unknown: ask them all
        hubd[a].power = 0;
    }
    wd_next();
}

static void wd_cb(tuh_xfer_t *x)
{
    uint8_t h = wd.hub, p = wd.port;
    if (x->result == XFER_RESULT_SUCCESS && x->actual_len >= 2) {
        uint16_t st = (uint16_t)(wdx.buf[0] | wdx.buf[1] << 8);
        wport_t *w = &wd.p[h][p];
        w->status = st;
        note_oc(h, p, (st >> 3) & 1);
        TickType_t now = xTaskGetTickCount();
        int cycling = wd.cyc && wd.cyc_hub == h && wd.cyc_port == p;
        // TinyUSB still setting this port up: never switch it off under that
        // (a setup cut short could hold the others); a setup that never ends
        // is caught at the end of the scan.
        uint8_t eh = 0, ep = 0;
        cycling |= tuh_enum_busy(&eh, &ep) && eh == h && ep == p;
        if (!(st & 1)) {
            // switched off by us after a limit: keep the reason until Retry
            if (!cycling && !w->off && !w->off_pending) {
                // nothing there (unplugged): forget what this port went through
                w->since = 0;
                w->limit = 0;
                w->cycles = 0;
                w->no_answer = 0;
            }
        } else if (port_has_device(h, p)) {
            w->since = 0;
            w->cycles = 0;
            w->no_answer = 0;
        } else if (w->limit || w->no_answer || cycling || wd.cyc) {
            w->since = 0; // not counted, or wait until the other port is back on
        } else if (w->since == 0) {
            w->since = now;
        } else if (now - w->since >= pdMS_TO_TICKS(STUCK_MS)) {
            w->since = 0;
            if (w->cycles < CYCLES_MAX) {
                w->cycles++;
                cyc_start(h, p, w->cycles);
            } else {
                wd.stuck = 1;
                wd.stuck_hub = h;
                wd.stuck_port = p;
            }
        }
    }
    wd.port++;
    wd_next();
}

// Asks the next hub for its descriptor (once) and its ports' status; at the
// end of a scan decides.
static void wd_next(void)
{
    for (; wd.hub < NADDR; wd.hub++, wd.port = 1) {
        if (!is_hub(wd.hub)) {
            continue;
        }
        if (!hubd[wd.hub].read) {
            wd.hsetup = (tusb_control_request_t){.bmRequestType = 0xA0, .bRequest = TUSB_REQ_GET_DESCRIPTOR,
                                                 .wValue = 0x2900, .wIndex = 0, .wLength = 9};
            tuh_xfer_t x = {.daddr = wd.hub, .ep_addr = 0, .setup = &wd.hsetup, .buffer = wdx.buf,
                            .complete_cb = hd_cb, .user_data = 0};
            if (tuh_control_xfer(&x)) {
                return; // hd_cb goes on
            }
            hubd[wd.hub].read = 1;
            hubd[wd.hub].nports = WD_PORTS;
        }
        if (wd.port <= WD_PORTS && wd.port <= hubd[wd.hub].nports) {
            wd.setup = (tusb_control_request_t){.bmRequestType = 0xA3, .bRequest = 0, .wValue = 0,
                                                .wIndex = wd.port, .wLength = 4};
            tuh_xfer_t x = {.daddr = wd.hub, .ep_addr = 0, .setup = &wd.setup, .buffer = wdx.buf,
                            .complete_cb = wd_cb, .user_data = 0};
            if (tuh_control_xfer(&x)) {
                return; // wd_cb goes on
            }
        }
    }
    // Scan done. Other ports waiting too: setup itself may be stuck, which
    // only a restart of TinyUSB clears; else only this port is given up.
    // The count of tries starts again a minute after a restart with no port
    // waiting.
    int pending = 0, others = 0;
    for (int h = 0; h < NADDR; h++) {
        for (int p = 0; p <= WD_PORTS; p++) {
            int w = wd.p[h][p].since != 0 || wd.p[h][p].cycles != 0;
            pending |= w;
            others |= w && wd.p[h][p].since != 0 && !(wd.stuck && h == wd.stuck_hub && p == wd.stuck_port);
        }
    }
    // One setup that never ends holds every other setup and, through the
    // hubs' paused status polls, every plug and unplug: only a restart
    // clears it.
    static TickType_t busy_since;
    static uint8_t busy_h, busy_p;
    uint8_t eh = 0, ep = 0;
    if (!tuh_enum_busy(&eh, &ep)) {
        busy_since = 0;
    } else if (busy_since == 0 || eh != busy_h || ep != busy_p) {
        busy_since = xTaskGetTickCount();
        busy_h = eh;
        busy_p = ep;
    } else if (xTaskGetTickCount() - busy_since >= pdMS_TO_TICKS(30000) && wd.tries < 4) {
        char n[48];
        port_name(eh, ep, n, sizeof(n));
        wd.tries++;
        UB_LOGW("usb: setting up the device on %s has not ended in 30 s, which holds every other device: starting "
                "TinyUSB again (try %d of 4)",
                n, wd.tries);
        busy_since = 0;
        restarting = 1;
    }
    if (!wd.stuck) {
        if (!pending && xTaskGetTickCount() - restarted_at >= pdMS_TO_TICKS(60000)) {
            wd.tries = 0;
        }
    } else if (!others) {
        char n[48];
        port_name(wd.stuck_hub, wd.stuck_port, n, sizeof(n));
        UB_LOGW("usb: giving up on the device on %s: it does not answer during setup, the other ports are fine "
                "(unplug it and plug it in again)",
                n);
        wd.p[wd.stuck_hub][wd.stuck_port].no_answer = 1;
    } else if (wd.tries < 4) {
        wd.tries++;
        UB_LOGW("usb: a device behind the hub still did not answer during setup: starting TinyUSB again (try %d of 4)",
                wd.tries);
        restarting = 1;
    } else {
        char n[48];
        port_name(wd.stuck_hub, wd.stuck_port, n, sizeof(n));
        UB_LOGW("usb: giving up on the device on %s: it does not answer during setup (unplug it and plug it in again)",
                n);
        wd.p[wd.stuck_hub][wd.stuck_port].no_answer = 1;
    }
    snapshot();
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

// A hub gone: what was known about it and its ports goes too.
static void wd_hub_gone(uint8_t daddr)
{
    if (daddr < NADDR) {
        memset(&hubd[daddr], 0, sizeof(hubd[daddr]));
        memset(wd.p[daddr], 0, sizeof(wd.p[daddr]));
        if (wd.cyc && wd.cyc_hub == daddr) {
            wd.cyc = 0;
        }
    }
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
    memset(wd.p, 0, sizeof(wd.p));
    memset(hubd, 0, sizeof(hubd));
    wd.hub = 0;
    wd.cyc = 0;
    nhubsnap = 0;
    vTaskDelay(pdMS_TO_TICKS(500));
    if (!tusb_init(RHPORT, &rinit)) {
        UB_LOGE("usb: TinyUSB did not start again");
    }
    last_scan = xTaskGetTickCount();
    restarted_at = last_scan;
    restarting = 0;
    unlock();
}

void ub_tusb_set_net_pressure(void (*counts)(uint32_t *waits, uint32_t *drops)) { net_pressure = counts; }

uint32_t ub_tusb_bulk_limit(void)
{
    lock();
    uint32_t r = thr_on ? thr.rate : 0;
    unlock();
    return r;
}

// The bulk throttle, from the task loop (at least every 10 ms while a stream
// runs): on while an isochronous endpoint is open, tokens refilled at the
// rate, the rate stepped every 100 ms, parked chunks sent once there are
// tokens again (or at once when the stream has ended).
static void thr_tick(void)
{
    static TickType_t last_refill, last_step, last_log;
    static uint32_t late0, empty0, net0, drop0;          // counts at the last step
    static uint32_t log_late, log_empty, log_net, log_drop, log_bytes; // since the last log line
    TickType_t now = xTaskGetTickCount();
    uint32_t net = 0, drop = 0;
    if (net_pressure) {
        net_pressure(&net, &drop);
    }
    lock();
    int want = THR_ENABLED && iso_open > 0;
    if (want != thr_on) {
        thr_on = want;
        if (want) {
            ub_throttle_init(&thr, THR_START, THR_MIN, THR_MAX);
            thr_tokens = THR_CHUNK;
            last_refill = last_step = last_log = now;
            late0 = iso_late_total;
            empty0 = iso_empty_total;
            net0 = net;
            drop0 = drop;
            log_late = log_empty = log_net = log_drop = log_bytes = thr_bytes = 0;
            UB_LOGI("usb: audio is streaming: bulk transfers are limited so it stays on time (from %u KB/s)",
                    (unsigned)(THR_START / 1024));
        } else {
            UB_LOGI("usb: no audio stream any more: bulk transfers at full speed");
        }
    }
    if (thr_on) {
        int64_t add = (int64_t)thr.rate * (int64_t)(now - last_refill) / configTICK_RATE_HZ;
        if (add > 0) {
            last_refill = now;
            int64_t cap = thr.rate / 50 > THR_CHUNK ? thr.rate / 50 : THR_CHUNK; // 20 ms worth
            thr_tokens = thr_tokens + add > cap ? cap : thr_tokens + add;
        }
        if (now - last_step >= pdMS_TO_TICKS(100)) {
            ub_throttle_signals_t s = {.late = iso_late_total - late0, .empty = iso_empty_total - empty0,
                                       .net_waits = net - net0, .net_drops = drop - drop0};
            late0 = iso_late_total;
            empty0 = iso_empty_total;
            net0 = net;
            drop0 = drop;
            log_late += s.late;
            log_empty += s.empty;
            log_net += s.net_waits;
            log_drop += s.net_drops;
            ub_throttle_step(&thr, &s);
            last_step = now;
        }
        if (now - last_log >= pdMS_TO_TICKS(10000)) {
            log_bytes = thr_bytes;
            thr_bytes = 0;
            UB_LOGI("usb: audio is streaming: bulk limit now %u KB/s; last 10 s: bulk %u KB/s, %u late packets, "
                    "queue empty %u times, %u network waits, %u dropped",
                    (unsigned)(thr.rate / 1024), (unsigned)(log_bytes / 10240), (unsigned)log_late,
                    (unsigned)log_empty, (unsigned)log_net, (unsigned)log_drop);
            log_late = log_empty = log_net = log_drop = 0;
            last_log = now;
        }
    }
    if (thr_parked && (!thr_on || thr_tokens > 0)) {
        thr_parked = 0;
        for (int i = 0; i < MAX_DEVS; i++) {
            tdev_t *d = &devs[i];
            if (!d->used || !d->open) {
                continue;
            }
            for (int qi = 1; qi < NQ; qi++) {
                rec_t *r = d->q[qi].active;
                if (r == NULL || !r->parked) {
                    continue;
                }
                if (d->gone || d->closing || r->unlinked) {
                    thr_parked = 1; // pump or close completes it
                    continue;
                }
                r->parked = 0;
                uint8_t addr = (uint8_t)(r->urb->ep | (r->urb->dir == UB_DIR_IN ? 0x80 : 0));
                if (send_chunk(d, qi, r, addr) != 0) {
                    d->q[qi].active = NULL;
                    finish(d, r, -UB_LINUX_EPROTO, r->offset);
                    pump(d);
                }
            }
        }
    }
    unlock();
}

static void tusb_task(void *arg)
{
    (void)arg;
    for (;;) {
        thr_tick();
        // While a stream runs, wake at least every 10 ms for iso_watch.
        tuh_task_ext(iso_open ? 10 : 100, false);
        iso_watch();
        cyc_tick();
        off_tick();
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
