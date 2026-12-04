// Fake CDC ACM device, see ub_fake_cdc.h.
#include "ub_fake_cdc.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "ub_log.h"

// Device descriptor: USB 2.0, class CDC, ep0 64 bytes, 1209:0001, strings
// 1 to 3, one configuration.
static const uint8_t dev_desc[18] = {
    18, 1, 0x00, 0x02, 0x02, 0x00, 0x00, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};

// Configuration: CDC ACM control interface with an interrupt IN endpoint,
// and a data interface with bulk OUT 0x02 and bulk IN 0x82 (64 bytes).
static const uint8_t cfg_desc[67] = {
    9, 2, 67, 0, 2, 1, 0, 0x80, 50,
    9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,  // interface 0: CDC, ACM, AT commands
    5, 0x24, 0x00, 0x10, 0x01,           // CDC header 1.10
    5, 0x24, 0x01, 0x00, 0x01,           // call management
    4, 0x24, 0x02, 0x02,                 // ACM: line coding and serial state
    5, 0x24, 0x06, 0x00, 0x01,           // union: master 0, slave 1
    7, 5, 0x81, 0x03, 8, 0, 16,          // interrupt IN 0x81
    9, 4, 1, 0, 2, 0x0a, 0x00, 0x00, 0,  // interface 1: CDC data
    7, 5, 0x02, 0x02, 64, 0, 0,          // bulk OUT 0x02
    7, 5, 0x82, 0x02, 64, 0, 0,          // bulk IN 0x82
};

static const char *strings[] = {NULL, "usb-bridge", "Fake CDC serial", UB_FAKE_SERIAL};

#define RING 8192

typedef struct {
    ub_backend_t base;
    pthread_mutex_t lock;
    int present;
    int open;
    ub_complete_fn done;
    void *done_arg;
    uint8_t config;
    uint8_t line_coding[7];
    uint8_t ring[RING];
    size_t head, count;
    ub_urb_t *in_q;   // bulk IN URBs waiting for data (FIFO)
    ub_urb_t *out_q;  // bulk OUT URBs waiting for ring space (a real device NAKs)
    ub_urb_t *int_q;  // interrupt IN URBs (never complete on their own)
} fake_t;

static void fill_info(ub_devinfo_t *d)
{
    memset(d, 0, sizeof(*d));
    strcpy(d->dev.path, "/esp32s3/usb1/1-1");
    strcpy(d->dev.busid, "1-1");
    d->dev.busnum = 1;
    d->dev.devnum = 2;
    d->dev.speed = UB_SPEED_FULL;
    d->dev.id_vendor = UB_FAKE_VID;
    d->dev.id_product = UB_FAKE_PID;
    d->dev.bcd_device = 0x0100;
    d->dev.dev_class = 0x02;
    d->dev.config_value = 1;
    d->dev.num_configs = 1;
    d->dev.num_interfaces = 2;
    d->dev.interfaces[0] = (ub_interface_t){0x02, 0x02, 0x01};
    d->dev.interfaces[1] = (ub_interface_t){0x0a, 0x00, 0x00};
    strcpy(d->manufacturer, strings[1]);
    strcpy(d->product, strings[2]);
    strcpy(d->serial, strings[3]);
}

static int fake_list(ub_backend_t *b, ub_devinfo_t *out, int max)
{
    fake_t *f = (fake_t *)b;
    pthread_mutex_lock(&f->lock);
    int present = f->present;
    pthread_mutex_unlock(&f->lock);
    if (!present || max < 1) {
        return 0;
    }
    fill_info(&out[0]);
    return 1;
}

static int fake_open(ub_backend_t *b, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg)
{
    fake_t *f = (fake_t *)b;
    pthread_mutex_lock(&f->lock);
    int st = UB_ST_OK;
    if (!f->present || strcmp(busid, "1-1") != 0) {
        st = UB_ST_NODEV;
    } else if (f->open) {
        st = UB_ST_DEV_BUSY;
    } else {
        f->open = 1;
        f->done = done;
        f->done_arg = arg;
        f->config = 1;
        f->head = f->count = 0;
        fill_info(info);
    }
    pthread_mutex_unlock(&f->lock);
    return st;
}

static int fake_ep_type(ub_backend_t *b, uint8_t ep, uint8_t dir)
{
    (void)b;
    if (ep == 0) {
        return UB_EP_CONTROL;
    }
    if (ep == 1 && dir == UB_DIR_IN) {
        return UB_EP_INT;
    }
    if (ep == 2) {
        return UB_EP_BULK;
    }
    return -1;
}

static void complete(fake_t *f, ub_urb_t *u, int32_t status, int32_t actual)
{
    u->status = status;
    u->actual_length = actual;
    u->error_count = 0;
    f->done(f->done_arg, u);
}

// Moves bulk OUT data into the ring while there is room; an OUT URB
// completes once all its bytes are in (actual_length counts them).
static void take_out(fake_t *f)
{
    while (f->out_q && f->count < RING) {
        ub_urb_t *u = f->out_q;
        size_t left = (size_t)(u->length - u->actual_length);
        size_t space = RING - f->count;
        size_t n = left < space ? left : space;
        for (size_t i = 0; i < n; i++) {
            f->ring[(f->head + f->count + i) % RING] = u->buf[u->actual_length + i];
        }
        f->count += n;
        u->actual_length += (int32_t)n;
        if (u->actual_length < u->length) {
            break;
        }
        f->out_q = u->backend_priv;
        complete(f, u, 0, u->length);
    }
}

// Copies ring data into waiting bulk IN URBs, refilling the ring from
// waiting OUT URBs. Called with the lock held.
static void feed_in(fake_t *f)
{
    take_out(f);
    while (f->in_q && f->count > 0) {
        ub_urb_t *u = f->in_q;
        f->in_q = u->backend_priv;
        size_t n = f->count < (size_t)u->length ? f->count : (size_t)u->length;
        for (size_t i = 0; i < n; i++) {
            u->buf[i] = f->ring[(f->head + i) % RING];
        }
        f->head = (f->head + n) % RING;
        f->count -= n;
        complete(f, u, 0, (int32_t)n);
        take_out(f);
    }
}

static void enqueue(ub_urb_t **q, ub_urb_t *u)
{
    u->backend_priv = NULL;
    while (*q) {
        q = (ub_urb_t **)&(*q)->backend_priv;
    }
    *q = u;
}

static int dequeue(ub_urb_t **q, ub_urb_t *u)
{
    for (; *q; q = (ub_urb_t **)&(*q)->backend_priv) {
        if (*q == u) {
            *q = u->backend_priv;
            return 1;
        }
    }
    return 0;
}

// Control requests. Returns the status; *actual gets the IN length.
static int control(fake_t *f, ub_urb_t *u, int32_t *actual)
{
    uint8_t rt = u->setup[0], req = u->setup[1];
    uint16_t value = (uint16_t)(u->setup[2] | u->setup[3] << 8);
    uint16_t index = (uint16_t)(u->setup[4] | u->setup[5] << 8);
    uint16_t wlen = (uint16_t)(u->setup[6] | u->setup[7] << 8);
    (void)index;
    size_t room = (size_t)u->length < wlen ? (size_t)u->length : wlen;
    const uint8_t *src = NULL;
    size_t srclen = 0;
    uint8_t tmp[64];
    *actual = 0;
    if (rt == 0x80 && req == 6) { // GET_DESCRIPTOR
        uint8_t type = value >> 8, idx = value & 0xff;
        if (type == 1) {
            src = dev_desc;
            srclen = sizeof(dev_desc);
        } else if (type == 2 && idx == 0) {
            src = cfg_desc;
            srclen = sizeof(cfg_desc);
        } else if (type == 3 && idx == 0) {
            static const uint8_t langs[4] = {4, 3, 0x09, 0x04};
            src = langs;
            srclen = 4;
        } else if (type == 3 && idx < 4) {
            const char *s = strings[idx];
            size_t l = strlen(s);
            tmp[0] = (uint8_t)(2 + 2 * l);
            tmp[1] = 3;
            for (size_t i = 0; i < l; i++) {
                tmp[2 + 2 * i] = (uint8_t)s[i];
                tmp[3 + 2 * i] = 0;
            }
            src = tmp;
            srclen = 2 + 2 * l;
        } else {
            return -UB_LINUX_EPIPE; // e.g. device qualifier: full speed only
        }
    } else if ((rt & 0x80) && req == 0 && (rt & 0x60) == 0) { // GET_STATUS
        tmp[0] = tmp[1] = 0;
        src = tmp;
        srclen = 2;
    } else if (rt == 0x80 && req == 8) { // GET_CONFIGURATION
        tmp[0] = f->config;
        src = tmp;
        srclen = 1;
    } else if (rt == 0x81 && req == 10) { // GET_INTERFACE
        tmp[0] = 0;
        src = tmp;
        srclen = 1;
    } else if (rt == 0x00 && req == 9) { // SET_CONFIGURATION
        if (value > 1) {
            return -UB_LINUX_EPIPE;
        }
        f->config = (uint8_t)value;
        return 0;
    } else if (rt == 0x01 && req == 11) { // SET_INTERFACE
        return value == 0 ? 0 : -UB_LINUX_EPIPE;
    } else if ((rt == 0x00 || rt == 0x01 || rt == 0x02) && (req == 1 || req == 3)) { // CLEAR/SET_FEATURE
        return 0;
    } else if (rt == 0x23 && req == 3 && value == 4) { // port reset (vhci)
        f->config = 1;
        return 0;
    } else if (rt == 0x21 && req == 0x20) { // SET_LINE_CODING
        if (u->length >= 7) {
            memcpy(f->line_coding, u->buf, 7);
        }
        return 0;
    } else if (rt == 0x21 && (req == 0x22 || req == 0x23)) { // SET_CONTROL_LINE_STATE, SEND_BREAK
        return 0;
    } else if (rt == 0xa1 && req == 0x21) { // GET_LINE_CODING
        src = f->line_coding;
        srclen = 7;
    } else {
        return -UB_LINUX_EPIPE;
    }
    size_t n = srclen < room ? srclen : room;
    if (n > 0) {
        memcpy(u->buf, src, n);
    }
    *actual = (int32_t)n;
    return 0;
}

static int fake_submit(ub_backend_t *b, ub_urb_t *u)
{
    fake_t *f = (fake_t *)b;
    pthread_mutex_lock(&f->lock);
    int rc = 0;
    if (!f->open || !f->present) {
        rc = -UB_LINUX_ENODEV;
    } else if (u->type == UB_EP_CONTROL) {
        int32_t actual;
        int st = control(f, u, &actual);
        complete(f, u, st, st == 0 ? (u->dir == UB_DIR_IN ? actual : u->length) : 0);
    } else if (u->ep == 2 && u->dir == UB_DIR_OUT) {
        u->actual_length = 0;
        enqueue(&f->out_q, u);
        feed_in(f);
    } else if (u->ep == 2 && u->dir == UB_DIR_IN) {
        enqueue(&f->in_q, u);
        feed_in(f);
    } else if (u->ep == 1 && u->dir == UB_DIR_IN) {
        enqueue(&f->int_q, u);
    } else {
        rc = -UB_LINUX_EPIPE;
    }
    pthread_mutex_unlock(&f->lock);
    return rc;
}

static void fake_unlink(ub_backend_t *b, ub_urb_t *u)
{
    fake_t *f = (fake_t *)b;
    pthread_mutex_lock(&f->lock);
    // Only URBs still queued here can be cancelled; others already completed.
    if (dequeue(&f->in_q, u) || dequeue(&f->int_q, u)) {
        complete(f, u, -UB_LINUX_ECONNRESET, 0);
    } else if (dequeue(&f->out_q, u)) {
        complete(f, u, -UB_LINUX_ECONNRESET, u->actual_length); // what went in stays in
    }
    pthread_mutex_unlock(&f->lock);
}

static void fake_close(ub_backend_t *b)
{
    fake_t *f = (fake_t *)b;
    pthread_mutex_lock(&f->lock);
    ub_urb_t *queues[3] = {f->in_q, f->int_q, f->out_q};
    f->in_q = f->int_q = f->out_q = NULL;
    for (int q = 0; q < 3; q++) {
        ub_urb_t *u = queues[q];
        while (u) {
            ub_urb_t *next = u->backend_priv;
            complete(f, u, -UB_LINUX_ESHUTDOWN, 0);
            u = next;
        }
    }
    f->open = 0;
    f->done = NULL;
    pthread_mutex_unlock(&f->lock);
}

static const ub_backend_ops_t fake_ops = {
    .list = fake_list,
    .open = fake_open,
    .ep_type = fake_ep_type,
    .submit = fake_submit,
    .unlink = fake_unlink,
    .close = fake_close,
};

ub_backend_t *ub_fake_cdc_new(void)
{
    fake_t *f = calloc(1, sizeof(*f));
    if (f == NULL) {
        return NULL;
    }
    f->base.ops = &fake_ops;
    f->base.ctx = f;
    pthread_mutex_init(&f->lock, NULL);
    f->present = 1;
    static const uint8_t lc[7] = {0x80, 0x25, 0, 0, 0, 0, 8}; // 9600 8N1
    memcpy(f->line_coding, lc, 7);
    return &f->base;
}

void ub_fake_cdc_set_present(ub_backend_t *b, int present)
{
    fake_t *f = (fake_t *)b;
    pthread_mutex_lock(&f->lock);
    int was = f->present;
    f->present = present;
    if (was && !present && f->open && f->done) {
        f->done(f->done_arg, NULL); // unplugged during a session
    }
    pthread_mutex_unlock(&f->lock);
}
