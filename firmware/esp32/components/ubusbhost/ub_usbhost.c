// Device backend on the ESP-IDF USB Host Library. See ub_usbhost.h.
//
// Threading: transfer callbacks and device events run in the client task
// (inside usb_host_client_handle_events). submit, unlink and close run on
// the node's session thread. One recursive mutex guards the state; it is
// never held across a call that may wait for the client task (halt, flush,
// clear, claim, release).
#include "ub_usbhost.h"

#include <stdlib.h>
#include <string.h>

#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ub_log.h"
#include "usb/usb_host.h"

#define MAX_EPS 32
#define MAX_IFACES 16
#define CLOSE_WAIT_MS 3000

typedef struct rec {
    struct rec *next;
    struct uh *uh;
    ub_urb_t *urb;
    usb_transfer_t *xfer;
    uint8_t epaddr;
    int control;
    int num_bytes;  // for resubmission after a flush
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

typedef struct uh {
    ub_backend_t base;
    SemaphoreHandle_t lock;
    usb_host_client_handle_t client;

    // Device state.
    volatile uint8_t new_addr; // set by the event callback, handled in the task
    volatile int gone_event;
    usb_device_handle_t dev;
    int present;
    int gone;                  // unplugged while open: close the handle later
    ub_devinfo_t info;
    uint16_t mps0;
    ep_t eps[MAX_EPS];
    int neps;
    uint8_t ifaces[MAX_IFACES];
    uint8_t alt[MAX_IFACES];
    int nifaces;

    // Session state.
    int open;
    int closing;
    ub_complete_fn done;
    void *done_arg;
    rec_t *inflight;
    int ninflight;
    uint32_t flushing; // bit per endpoint index being flushed
} uh_t;

static void lock(uh_t *u) { xSemaphoreTakeRecursive(u->lock, portMAX_DELAY); }
static void unlock(uh_t *u) { xSemaphoreGiveRecursive(u->lock); }

static int ep_index(uint8_t addr) { return (addr & 0x0f) | ((addr & 0x80) ? 16 : 0); }

static const ep_t *find_ep(uh_t *u, uint8_t addr)
{
    for (int i = 0; i < u->neps; i++) {
        if (u->eps[i].addr == addr) {
            return &u->eps[i];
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

static void utf16_to_str(const usb_str_desc_t *d, char *out, size_t cap)
{
    size_t o = 0;
    if (d != NULL) {
        int n = (d->bLength - 2) / 2;
        for (int i = 0; i < n && o + 1 < cap; i++) {
            uint16_t c = d->wData[i];
            out[o++] = c >= 0x20 && c < 0x7f ? (char)c : '?';
        }
    }
    out[o] = 0;
}

// ---- device discovery (client task) ----

static void parse_config(uh_t *u, const usb_config_desc_t *cfg)
{
    const uint8_t *p = (const uint8_t *)cfg;
    int total = cfg->wTotalLength;
    int cur_if = -1, cur_alt = 0;
    u->neps = 0;
    u->nifaces = 0;
    u->info.dev.num_interfaces = 0;
    for (int o = 0; o + 2 <= total;) {
        int len = p[o], type = p[o + 1];
        if (len < 2 || o + len > total) {
            break;
        }
        if (type == 4 && len >= 9) { // interface
            cur_if = p[o + 2];
            cur_alt = p[o + 3];
            if (cur_alt == 0 && u->nifaces < MAX_IFACES) {
                u->ifaces[u->nifaces] = (uint8_t)cur_if;
                u->alt[u->nifaces] = 0;
                u->nifaces++;
                int k = u->info.dev.num_interfaces;
                if (k < UB_MAX_INTERFACES) {
                    u->info.dev.interfaces[k] = (ub_interface_t){p[o + 5], p[o + 6], p[o + 7]};
                    u->info.dev.num_interfaces++;
                }
            }
        } else if (type == 5 && len >= 7 && cur_alt == 0 && u->neps < MAX_EPS) { // endpoint
            ep_t *e = &u->eps[u->neps++];
            e->addr = p[o + 2];
            e->type = p[o + 3] & 3;
            e->mps = (uint16_t)((p[o + 4] | p[o + 5] << 8) & 0x7ff);
            e->iface = (uint8_t)cur_if;
        }
        o += len;
    }
}

static void device_arrived(uh_t *u, uint8_t addr)
{
    usb_device_handle_t dev;
    if (usb_host_device_open(u->client, addr, &dev) != ESP_OK) {
        UB_LOGW("usb: cannot open device %u", addr);
        return;
    }
    lock(u);
    if (u->present) {
        unlock(u);
        UB_LOGW("usb: a second device is not supported (no hubs)");
        usb_host_device_close(u->client, dev);
        return;
    }
    const usb_device_desc_t *dd;
    const usb_config_desc_t *cd;
    usb_device_info_t di;
    if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK || usb_host_get_active_config_descriptor(dev, &cd) != ESP_OK ||
        usb_host_device_info(dev, &di) != ESP_OK) {
        unlock(u);
        usb_host_device_close(u->client, dev);
        return;
    }
    memset(&u->info, 0, sizeof(u->info));
    ub_usb_device_t *r = &u->info.dev;
    strcpy(r->path, "/esp32s3/usb1/1-1");
    strcpy(r->busid, "1-1");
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
    parse_config(u, cd);
    utf16_to_str(di.str_desc_manufacturer, u->info.manufacturer, sizeof(u->info.manufacturer));
    utf16_to_str(di.str_desc_product, u->info.product, sizeof(u->info.product));
    utf16_to_str(di.str_desc_serial_num, u->info.serial, sizeof(u->info.serial));
    u->mps0 = dd->bMaxPacketSize0;
    u->dev = dev;
    u->present = 1;
    u->gone = 0;
    unlock(u);
    UB_LOGI("usb: device %04x:%04x %s %s (%s speed, %d interfaces)", r->id_vendor, r->id_product,
            u->info.manufacturer, u->info.product, r->speed == UB_SPEED_LOW ? "low" : "full", r->num_interfaces);
}

static void device_left(uh_t *u)
{
    lock(u);
    if (!u->present) {
        unlock(u);
        return;
    }
    u->present = 0;
    UB_LOGI("usb: device unplugged");
    if (u->open) {
        // The session ends; close() releases and closes the handle.
        u->gone = 1;
        if (u->done) {
            u->done(u->done_arg, NULL);
        }
        unlock(u);
        return;
    }
    usb_device_handle_t dev = u->dev;
    u->dev = NULL;
    unlock(u);
    usb_host_device_close(u->client, dev);
}

static void client_event(const usb_host_client_event_msg_t *msg, void *arg)
{
    uh_t *u = arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        u->new_addr = msg->new_dev.address;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        u->gone_event = 1;
    }
}

static void client_task(void *arg)
{
    uh_t *u = arg;
    for (;;) {
        usb_host_client_handle_events(u->client, portMAX_DELAY);
        if (u->new_addr) {
            uint8_t a = u->new_addr;
            u->new_addr = 0;
            device_arrived(u, a);
        }
        if (u->gone_event) {
            u->gone_event = 0;
            device_left(u);
        }
    }
}

static void lib_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t flags;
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
    if (u->present && !u->gone && max > 0) {
        out[0] = u->info;
        n = 1;
    }
    unlock(u);
    return n;
}

static int uh_open(ub_backend_t *b, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg)
{
    uh_t *u = (uh_t *)b;
    lock(u);
    if (!u->present || u->gone || strcmp(busid, u->info.dev.busid) != 0) {
        unlock(u);
        return UB_ST_NODEV;
    }
    if (u->open) {
        unlock(u);
        return UB_ST_DEV_BUSY;
    }
    usb_device_handle_t dev = u->dev;
    int nif = u->nifaces;
    uint8_t ifs[MAX_IFACES];
    memcpy(ifs, u->ifaces, sizeof(ifs));
    unlock(u);
    for (int i = 0; i < nif; i++) {
        if (usb_host_interface_claim(u->client, dev, ifs[i], 0) != ESP_OK) {
            UB_LOGW("usb: cannot claim interface %u", ifs[i]);
            for (int j = 0; j < i; j++) {
                usb_host_interface_release(u->client, dev, ifs[j]);
            }
            return UB_ST_DEV_ERR;
        }
    }
    lock(u);
    for (int i = 0; i < nif; i++) {
        u->alt[i] = 0;
    }
    u->open = 1;
    u->closing = 0;
    u->done = done;
    u->done_arg = arg;
    u->flushing = 0;
    *info = u->info;
    unlock(u);
    return UB_ST_OK;
}

static int uh_ep_type(ub_backend_t *b, uint8_t ep, uint8_t dir)
{
    uh_t *u = (uh_t *)b;
    lock(u);
    const ep_t *e = find_ep(u, (uint8_t)(ep | (dir == UB_DIR_IN ? 0x80 : 0)));
    int t = e ? e->type : -1;
    unlock(u);
    return t;
}

static void remove_rec(uh_t *u, rec_t *r)
{
    for (rec_t **pp = &u->inflight; *pp; pp = &(*pp)->next) {
        if (*pp == r) {
            *pp = r->next;
            u->ninflight--;
            return;
        }
    }
}

// Copies a finished transfer into its URB and reports it. Lock held.
static void finish(uh_t *u, rec_t *r)
{
    usb_transfer_t *x = r->xfer;
    ub_urb_t *urb = r->urb;
    remove_rec(u, r);
    if (!r->orphan) {
        int32_t status = map_status(x->status);
        int actual = x->actual_num_bytes - (r->control ? 8 : 0);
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
            memcpy(urb->buf, x->data_buffer + (r->control ? 8 : 0), (size_t)actual);
            if (status == 0 && actual < urb->length && (urb->transfer_flags & UB_URB_SHORT_NOT_OK)) {
                status = -UB_LINUX_EREMOTEIO;
            }
        } else if (actual > urb->length) {
            actual = urb->length;
        }
        if (u->closing) {
            status = -UB_LINUX_ESHUTDOWN;
        }
        urb->status = status;
        urb->actual_length = actual;
        urb->error_count = 0;
        if (u->done) {
            u->done(u->done_arg, urb);
        }
    }
    usb_host_transfer_free(x);
    free(r);
}

static void xfer_cb(usb_transfer_t *x)
{
    rec_t *r = x->context;
    uh_t *u = r->uh;
    lock(u);
    if (x->status == USB_TRANSFER_STATUS_CANCELED && !r->unlinked && !r->orphan && !u->closing && !r->control) {
        // Flushed because another URB on this endpoint was unlinked (the
        // library cannot cancel one transfer): run it again.
        if (u->flushing & (1u << ep_index(r->epaddr))) {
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
    finish(u, r);
    unlock(u);
}

// Completes a URB without a transfer. Lock held.
static void complete_now(uh_t *u, ub_urb_t *urb, int32_t status, int32_t actual)
{
    urb->status = status;
    urb->actual_length = actual;
    urb->error_count = 0;
    u->done(u->done_arg, urb);
}

// Clears a halted endpoint on the host side (after a STALL, or before a
// CLEAR_FEATURE(ENDPOINT_HALT) is passed to the device). Lock not held.
static void reset_endpoint(uh_t *u, usb_device_handle_t dev, uint8_t addr)
{
    usb_host_endpoint_halt(dev, addr);
    usb_host_endpoint_flush(dev, addr);
    usb_host_endpoint_clear(dev, addr);
}

static int uh_submit(ub_backend_t *b, ub_urb_t *urb)
{
    uh_t *u = (uh_t *)b;
    lock(u);
    if (!u->open || u->gone || u->closing) {
        unlock(u);
        return -UB_LINUX_ENODEV;
    }
    usb_device_handle_t dev = u->dev;
    int control = urb->type == UB_EP_CONTROL;
    uint8_t addr = (uint8_t)(urb->ep | (urb->dir == UB_DIR_IN ? 0x80 : 0));
    const ep_t *e = control ? NULL : find_ep(u, addr);
    if (!control && e == NULL) {
        unlock(u);
        return -UB_LINUX_EPIPE;
    }
    if (urb->type == UB_EP_ISO) {
        unlock(u);
        return -UB_LINUX_EINVAL; // not supported yet
    }
    if (control) {
        const uint8_t *s = urb->setup;
        uint8_t rt = s[0], req = s[1];
        uint16_t value = (uint16_t)(s[2] | s[3] << 8), index = (uint16_t)(s[4] | s[5] << 8);
        if (rt == 0x00 && req == 9) {
            // SET_CONFIGURATION: the library chose the configuration when it
            // enumerated the device; accept that one (and 0, on detach).
            int ok = value == 0 || value == u->info.dev.config_value;
            if (!ok) {
                UB_LOGW("usb: SET_CONFIGURATION %u refused (configuration %u is active)", value,
                        u->info.dev.config_value);
            }
            complete_now(u, urb, ok ? 0 : -UB_LINUX_EPIPE, 0);
            unlock(u);
            return 0;
        }
        if (rt == 0x23 && req == 3 && value == 4) {
            // Port reset from vhci: the device keeps its address and
            // configuration, which is what the peer sets up again anyway.
            complete_now(u, urb, 0, 0);
            unlock(u);
            return 0;
        }
        if (rt == 0x02 && req == 1 && value == 0 && find_ep(u, (uint8_t)index)) {
            // CLEAR_FEATURE(ENDPOINT_HALT): reset the host side pipe too.
            unlock(u);
            reset_endpoint(u, dev, (uint8_t)index);
            lock(u);
        }
        if (rt == 0x01 && req == 11) {
            // SET_INTERFACE: only alternate setting 0 is claimed for now.
            for (int i = 0; i < u->nifaces; i++) {
                if (u->ifaces[i] == index && value != u->alt[i]) {
                    UB_LOGW("usb: alternate setting %u of interface %u not supported yet", value, index);
                    complete_now(u, urb, -UB_LINUX_EPIPE, 0);
                    unlock(u);
                    return 0;
                }
            }
        }
    }
    // Room for the setup packet, and IN lengths rounded up to the packet
    // size as the library requires.
    int mps = control ? (u->mps0 ? u->mps0 : 64) : (e->mps ? e->mps : 64);
    int data = urb->length;
    if (urb->dir == UB_DIR_IN && data % mps) {
        data += mps - data % mps;
    }
    if (urb->dir == UB_DIR_IN && !control && data == 0) {
        data = mps;
    }
    int size = data + (control ? 8 : 0);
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
    r->uh = u;
    r->urb = urb;
    r->xfer = x;
    r->epaddr = control ? 0 : addr;
    r->control = control;
    if (control) {
        memcpy(x->data_buffer, urb->setup, 8);
        if (urb->dir == UB_DIR_OUT && urb->length > 0) {
            memcpy(x->data_buffer + 8, urb->buf, (size_t)urb->length);
        }
        r->num_bytes = 8 + (urb->dir == UB_DIR_IN ? data : urb->length);
    } else {
        if (urb->dir == UB_DIR_OUT && urb->length > 0) {
            memcpy(x->data_buffer, urb->buf, (size_t)urb->length);
        }
        r->num_bytes = urb->dir == UB_DIR_IN ? data : urb->length;
    }
    x->num_bytes = r->num_bytes;
    x->device_handle = dev;
    x->bEndpointAddress = control ? 0 : addr;
    x->callback = xfer_cb;
    x->context = r;
    x->timeout_ms = 0;
    x->flags = (!control && urb->dir == UB_DIR_OUT && (urb->transfer_flags & UB_URB_ZERO_PACKET))
                   ? USB_TRANSFER_FLAG_ZERO_PACK
                   : 0;
    urb->backend_priv = r;
    r->next = u->inflight;
    u->inflight = r;
    u->ninflight++;
    esp_err_t err = control ? usb_host_transfer_submit_control(u->client, x) : usb_host_transfer_submit(x);
    if (err != ESP_OK && !control && err == ESP_ERR_INVALID_STATE) {
        // The endpoint halted after a STALL: clear it and try once more.
        unlock(u);
        reset_endpoint(u, dev, addr);
        lock(u);
        err = usb_host_transfer_submit(x);
    }
    if (err != ESP_OK) {
        remove_rec(u, r);
        unlock(u);
        usb_host_transfer_free(x);
        free(r);
        return -UB_LINUX_EPROTO;
    }
    unlock(u);
    return 0;
}

static void uh_unlink(ub_backend_t *b, ub_urb_t *urb)
{
    uh_t *u = (uh_t *)b;
    lock(u);
    rec_t *r = NULL;
    for (rec_t *it = u->inflight; it; it = it->next) {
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
    usb_device_handle_t dev = u->dev;
    u->flushing |= bit;
    unlock(u);
    // The library cancels every transfer queued on the endpoint; the others
    // come back as deferred and are submitted again below or in xfer_cb.
    reset_endpoint(u, dev, addr);
    lock(u);
    u->flushing &= ~bit;
    for (rec_t *it = u->inflight, *next; it; it = next) {
        next = it->next;
        if (it->deferred && it->epaddr == addr) {
            it->deferred = 0;
            it->xfer->num_bytes = it->num_bytes;
            if (usb_host_transfer_submit(it->xfer) != ESP_OK) {
                finish(u, it);
            }
        }
    }
    unlock(u);
}

static void uh_close(ub_backend_t *b)
{
    uh_t *u = (uh_t *)b;
    lock(u);
    if (!u->open) {
        unlock(u);
        return;
    }
    u->closing = 1;
    usb_device_handle_t dev = u->dev;
    int neps = u->neps;
    ep_t eps[MAX_EPS];
    memcpy(eps, u->eps, sizeof(eps));
    // Deferred transfers are not on the bus: finish them now.
    for (rec_t *it = u->inflight, *next; it; it = next) {
        next = it->next;
        if (it->deferred) {
            finish(u, it);
        }
    }
    unlock(u);
    if (!u->gone) {
        for (int i = 0; i < neps; i++) {
            reset_endpoint(u, dev, eps[i].addr);
        }
    }
    for (int waited = 0; waited < CLOSE_WAIT_MS; waited += 10) {
        lock(u);
        int left = u->ninflight;
        unlock(u);
        if (left == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    lock(u);
    // Anything still out (a control transfer the device never answers) must
    // not touch the session's URBs once we return.
    for (rec_t *it = u->inflight; it; it = it->next) {
        it->orphan = 1;
        it->urb->status = -UB_LINUX_ESHUTDOWN;
        u->done(u->done_arg, it->urb);
    }
    u->done = NULL;
    u->open = 0;
    int nif = u->nifaces;
    uint8_t ifs[MAX_IFACES];
    memcpy(ifs, u->ifaces, sizeof(ifs));
    int gone = u->gone;
    unlock(u);
    for (int i = 0; i < nif; i++) {
        usb_host_interface_release(u->client, dev, ifs[i]);
    }
    if (gone) {
        lock(u);
        u->dev = NULL;
        u->gone = 0;
        unlock(u);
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

ub_backend_t *ub_usbhost_start(void)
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
    usb_host_config_t hc = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    if (usb_host_install(&hc) != ESP_OK) {
        UB_LOGE("usb: host library install failed");
        return NULL;
    }
    xTaskCreatePinnedToCore(lib_task, "usb_lib", 4096, NULL, 10, NULL, 0);
    usb_host_client_config_t cc = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {.client_event_callback = client_event, .callback_arg = u},
    };
    if (usb_host_client_register(&cc, &u->client) != ESP_OK) {
        UB_LOGE("usb: client register failed");
        return NULL;
    }
    xTaskCreatePinnedToCore(client_task, "usb_client", 6144, u, 9, NULL, 0);
    UB_LOGI("usb: host ready, waiting for a device");
    return &u->base;
}
