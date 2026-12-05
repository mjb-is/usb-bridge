// Fake CDC ACM devices, see ub_fake_cdc.h.
#include "ub_fake_cdc.h"

#include <pthread.h>
#include <stdio.h>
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

#define RING 8192

typedef struct fake fake_t;

typedef struct {
    fake_t *f;
    int idx; // 0 based; busid "1-<idx+1>"
    int present;
    int open;
    ub_complete_fn done;
    void *done_arg;
    uint8_t config;
    uint8_t line_coding[7];
    uint8_t serial_state;  // SERIAL_STATE bits as wired by a loopback plug
    int notify_pending;    // a change not yet sent on the interrupt endpoint
    uint8_t ring[RING];
    size_t head, count;
    ub_urb_t *in_q;   // bulk IN URBs waiting for data (FIFO)
    ub_urb_t *out_q;  // bulk OUT URBs waiting for ring space (a real device NAKs)
    ub_urb_t *int_q;  // interrupt IN URBs (never complete on their own)
} fdev_t;

struct fake {
    ub_backend_t base;
    pthread_mutex_t lock;
    int n;
    int bus; // busids "<bus>-<n>"
    fdev_t d[UB_FAKE_MAX];
};

static void serial_of(int idx, char *out, size_t cap) { snprintf(out, cap, "FAKE%04d", idx + 1); }

static void fill_info(const fdev_t *d, ub_devinfo_t *o)
{
    memset(o, 0, sizeof(*o));
    int bus = d->f->bus;
    snprintf(o->dev.busid, sizeof(o->dev.busid), "%d-%d", bus, d->idx + 1);
    snprintf(o->dev.path, sizeof(o->dev.path), "/esp32s3/usb%d/%d-%d", bus, bus, d->idx + 1);
    o->dev.busnum = (uint32_t)bus;
    o->dev.devnum = (uint32_t)(2 + d->idx);
    o->dev.speed = UB_SPEED_FULL;
    o->dev.id_vendor = UB_FAKE_VID;
    o->dev.id_product = UB_FAKE_PID;
    o->dev.bcd_device = 0x0100;
    o->dev.dev_class = 0x02;
    o->dev.config_value = 1;
    o->dev.num_configs = 1;
    o->dev.num_interfaces = 2;
    o->dev.interfaces[0] = (ub_interface_t){0x02, 0x02, 0x01};
    o->dev.interfaces[1] = (ub_interface_t){0x0a, 0x00, 0x00};
    strcpy(o->manufacturer, "usb-bridge");
    strcpy(o->product, "Fake CDC serial");
    serial_of(d->idx, o->serial, sizeof(o->serial));
}

static int fake_list(ub_backend_t *b, ub_devinfo_t *out, int max)
{
    fake_t *f = (fake_t *)b;
    pthread_mutex_lock(&f->lock);
    int c = 0;
    for (int i = 0; i < f->n && c < max; i++) {
        if (f->d[i].present) {
            fill_info(&f->d[i], &out[c++]);
        }
    }
    pthread_mutex_unlock(&f->lock);
    return c;
}

static int fake_open(ub_backend_t *b, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg, void **h)
{
    fake_t *f = (fake_t *)b;
    pthread_mutex_lock(&f->lock);
    fdev_t *d = NULL;
    for (int i = 0; i < f->n; i++) {
        char id[16];
        snprintf(id, sizeof(id), "%d-%d", f->bus, i + 1);
        if (strcmp(busid, id) == 0) {
            d = &f->d[i];
        }
    }
    int st = UB_ST_OK;
    if (d == NULL || !d->present) {
        st = UB_ST_NODEV;
    } else if (d->open) {
        st = UB_ST_DEV_BUSY;
    } else {
        d->open = 1;
        d->done = done;
        d->done_arg = arg;
        d->config = 1;
        d->head = d->count = 0;
        d->serial_state = 0;
        d->notify_pending = 0;
        fill_info(d, info);
        *h = d;
    }
    pthread_mutex_unlock(&f->lock);
    return st;
}

static int fake_ep_type(ub_backend_t *b, void *h, uint8_t ep, uint8_t dir)
{
    (void)b;
    (void)h;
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

static void complete(fdev_t *d, ub_urb_t *u, int32_t status, int32_t actual)
{
    u->status = status;
    u->actual_length = actual;
    u->error_count = 0;
    d->done(d->done_arg, u);
}

// Moves bulk OUT data into the ring while there is room; an OUT URB
// completes once all its bytes are in (actual_length counts them).
static void take_out(fdev_t *d)
{
    while (d->out_q && d->count < RING) {
        ub_urb_t *u = d->out_q;
        size_t left = (size_t)(u->length - u->actual_length);
        size_t space = RING - d->count;
        size_t n = left < space ? left : space;
        for (size_t i = 0; i < n; i++) {
            d->ring[(d->head + d->count + i) % RING] = u->buf[u->actual_length + i];
        }
        d->count += n;
        u->actual_length += (int32_t)n;
        if (u->actual_length < u->length) {
            break;
        }
        d->out_q = u->backend_priv;
        complete(d, u, 0, u->length);
    }
}

// Copies ring data into waiting bulk IN URBs, refilling the ring from
// waiting OUT URBs. Called with the lock held.
static void feed_in(fdev_t *d)
{
    take_out(d);
    while (d->in_q && d->count > 0) {
        ub_urb_t *u = d->in_q;
        d->in_q = u->backend_priv;
        size_t n = d->count < (size_t)u->length ? d->count : (size_t)u->length;
        for (size_t i = 0; i < n; i++) {
            u->buf[i] = d->ring[(d->head + i) % RING];
        }
        d->head = (d->head + n) % RING;
        d->count -= n;
        complete(d, u, 0, (int32_t)n);
        take_out(d);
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

// Sends a waiting SERIAL_STATE notification on the interrupt endpoint.
// Lock held.
static void feed_int(fdev_t *d)
{
    if (!d->notify_pending || d->int_q == NULL) {
        return;
    }
    ub_urb_t *u = d->int_q;
    d->int_q = u->backend_priv;
    d->notify_pending = 0;
    const uint8_t n[10] = {0xa1, 0x20, 0, 0, 0, 0, 2, 0, d->serial_state, 0};
    int32_t len = u->length < 10 ? u->length : 10;
    memcpy(u->buf, n, (size_t)len);
    complete(d, u, 0, len);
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
static int control(fdev_t *d, ub_urb_t *u, int32_t *actual)
{
    uint8_t rt = u->setup[0], req = u->setup[1];
    uint16_t value = (uint16_t)(u->setup[2] | u->setup[3] << 8);
    uint16_t wlen = (uint16_t)(u->setup[6] | u->setup[7] << 8);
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
            char ser[16];
            serial_of(d->idx, ser, sizeof(ser));
            const char *s = idx == 1 ? "usb-bridge" : idx == 2 ? "Fake CDC serial" : ser;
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
        tmp[0] = d->config;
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
        d->config = (uint8_t)value;
        return 0;
    } else if (rt == 0x01 && req == 11) { // SET_INTERFACE
        return value == 0 ? 0 : -UB_LINUX_EPIPE;
    } else if ((rt == 0x00 || rt == 0x01 || rt == 0x02) && (req == 1 || req == 3)) { // CLEAR/SET_FEATURE
        return 0;
    } else if (rt == 0x23 && req == 3 && value == 4) { // port reset (vhci)
        d->config = 1;
        return 0;
    } else if (rt == 0x21 && req == 0x20) { // SET_LINE_CODING
        if (u->length >= 7) {
            memcpy(d->line_coding, u->buf, 7);
        }
        return 0;
    } else if (rt == 0x21 && req == 0x22) { // SET_CONTROL_LINE_STATE
        // Wired like a loopback plug: DTR to DSR and DCD, RTS to RI (CDC
        // reports no CTS). The change goes out on the interrupt endpoint.
        uint8_t st = (uint8_t)((value & 1 ? 0x03 : 0) | (value & 2 ? 0x08 : 0));
        if (st != d->serial_state) {
            d->serial_state = st;
            d->notify_pending = 1;
        }
        return 0;
    } else if (rt == 0x21 && req == 0x23) { // SEND_BREAK
        return 0;
    } else if (rt == 0xa1 && req == 0x21) { // GET_LINE_CODING
        src = d->line_coding;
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

static int fake_submit(ub_backend_t *b, void *h, ub_urb_t *u)
{
    fake_t *f = (fake_t *)b;
    fdev_t *d = h;
    pthread_mutex_lock(&f->lock);
    int rc = 0;
    if (!d->open || !d->present) {
        rc = -UB_LINUX_ENODEV;
    } else if (u->type == UB_EP_CONTROL) {
        int32_t actual;
        int st = control(d, u, &actual);
        complete(d, u, st, st == 0 ? (u->dir == UB_DIR_IN ? actual : u->length) : 0);
        feed_int(d);
    } else if (u->ep == 2 && u->dir == UB_DIR_OUT) {
        u->actual_length = 0;
        enqueue(&d->out_q, u);
        feed_in(d);
    } else if (u->ep == 2 && u->dir == UB_DIR_IN) {
        enqueue(&d->in_q, u);
        feed_in(d);
    } else if (u->ep == 1 && u->dir == UB_DIR_IN) {
        enqueue(&d->int_q, u);
        feed_int(d);
    } else {
        rc = -UB_LINUX_EPIPE;
    }
    pthread_mutex_unlock(&f->lock);
    return rc;
}

static void fake_unlink(ub_backend_t *b, void *h, ub_urb_t *u)
{
    fake_t *f = (fake_t *)b;
    fdev_t *d = h;
    pthread_mutex_lock(&f->lock);
    // Only URBs still queued here can be cancelled; others already completed.
    if (dequeue(&d->in_q, u) || dequeue(&d->int_q, u)) {
        complete(d, u, -UB_LINUX_ECONNRESET, 0);
    } else if (dequeue(&d->out_q, u)) {
        complete(d, u, -UB_LINUX_ECONNRESET, u->actual_length); // what went in stays in
    }
    pthread_mutex_unlock(&f->lock);
}

static void fake_close(ub_backend_t *b, void *h)
{
    fake_t *f = (fake_t *)b;
    fdev_t *d = h;
    pthread_mutex_lock(&f->lock);
    ub_urb_t *queues[3] = {d->in_q, d->int_q, d->out_q};
    d->in_q = d->int_q = d->out_q = NULL;
    for (int q = 0; q < 3; q++) {
        ub_urb_t *u = queues[q];
        while (u) {
            ub_urb_t *next = u->backend_priv;
            complete(d, u, -UB_LINUX_ESHUTDOWN, 0);
            u = next;
        }
    }
    d->open = 0;
    d->done = NULL;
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

ub_backend_t *ub_fake_cdc_new_bus(int n, int bus)
{
    if (n < 1 || n > UB_FAKE_MAX || bus < 1 || bus > 99) {
        return NULL;
    }
    fake_t *f = calloc(1, sizeof(*f));
    if (f == NULL) {
        return NULL;
    }
    f->base.ops = &fake_ops;
    f->base.ctx = f;
    f->n = n;
    f->bus = bus;
    pthread_mutex_init(&f->lock, NULL);
    static const uint8_t lc[7] = {0x80, 0x25, 0, 0, 0, 0, 8}; // 9600 8N1
    for (int i = 0; i < n; i++) {
        f->d[i].f = f;
        f->d[i].idx = i;
        f->d[i].present = 1;
        memcpy(f->d[i].line_coding, lc, 7);
    }
    return &f->base;
}

ub_backend_t *ub_fake_cdc_new_n(int n) { return ub_fake_cdc_new_bus(n, 1); }

ub_backend_t *ub_fake_cdc_new(void) { return ub_fake_cdc_new_n(1); }

// ---- the mux: real devices plus the test devices ----

typedef struct {
    ub_backend_t base;
    ub_backend_t *real, *test;
    volatile int test_on;   // test devices on (count)
    volatile int unplugged; // bit i: test device i unplugged by request
} mux_t;

typedef struct {
    ub_backend_t *b;
    void *h;
} mux_h_t;

static int mux_list(ub_backend_t *b, ub_devinfo_t *out, int max)
{
    mux_t *m = (mux_t *)b;
    int c = 0;
    if (m->real) {
        c = m->real->ops->list(m->real, out, max);
        if (c < 0) {
            c = 0;
        }
    }
    if (m->test_on > 0 && c < max) {
        int t = m->test->ops->list(m->test, out + c, max - c);
        c += t > 0 ? t : 0;
    }
    return c;
}

static int mux_open(ub_backend_t *b, const char *busid, ub_devinfo_t *info, ub_complete_fn done, void *arg, void **h)
{
    mux_t *m = (mux_t *)b;
    fake_t *tf = (fake_t *)m->test;
    char pre[8];
    snprintf(pre, sizeof(pre), "%d-", tf->bus);
    int is_test = strncmp(busid, pre, strlen(pre)) == 0;
    ub_backend_t *t = is_test ? m->test : m->real;
    if (t == NULL || (is_test && !m->test_on)) {
        return UB_ST_NODEV;
    }
    mux_h_t *mh = calloc(1, sizeof(*mh));
    if (mh == NULL) {
        return UB_ST_ERROR;
    }
    mh->b = t;
    int st = t->ops->open(t, busid, info, done, arg, &mh->h);
    if (st != UB_ST_OK) {
        free(mh);
        return st;
    }
    *h = mh;
    return st;
}

static int mux_ep_type(ub_backend_t *b, void *h, uint8_t ep, uint8_t dir)
{
    mux_h_t *mh = h;
    return mh->b->ops->ep_type(mh->b, mh->h, ep, dir);
}

static int mux_submit(ub_backend_t *b, void *h, ub_urb_t *u)
{
    mux_h_t *mh = h;
    return mh->b->ops->submit(mh->b, mh->h, u);
}

static void mux_unlink(ub_backend_t *b, void *h, ub_urb_t *u)
{
    mux_h_t *mh = h;
    mh->b->ops->unlink(mh->b, mh->h, u);
}

static void mux_close(ub_backend_t *b, void *h)
{
    mux_h_t *mh = h;
    mh->b->ops->close(mh->b, mh->h);
    free(mh);
}

static const ub_backend_ops_t mux_ops = {
    .list = mux_list,
    .open = mux_open,
    .ep_type = mux_ep_type,
    .submit = mux_submit,
    .unlink = mux_unlink,
    .close = mux_close,
};

ub_backend_t *ub_mux_new(ub_backend_t *real, int test_bus)
{
    mux_t *m = calloc(1, sizeof(*m));
    if (m == NULL) {
        return NULL;
    }
    m->test = ub_fake_cdc_new_bus(UB_FAKE_MAX, test_bus);
    if (m->test == NULL) {
        free(m);
        return NULL;
    }
    for (int i = 0; i < UB_FAKE_MAX; i++) {
        ub_fake_cdc_set_present_i(m->test, i, 0);
    }
    m->base.ops = &mux_ops;
    m->base.ctx = m;
    m->real = real;
    return &m->base;
}

static void mux_apply(mux_t *m)
{
    // Removing a device ends a session on it, as unplugging would.
    for (int i = 0; i < UB_FAKE_MAX; i++) {
        ub_fake_cdc_set_present_i(m->test, i, i < m->test_on && !(m->unplugged & (1 << i)));
    }
}

void ub_mux_set_test(ub_backend_t *b, int count)
{
    mux_t *m = (mux_t *)b;
    m->test_on = count < 0 ? 0 : count > UB_FAKE_MAX ? UB_FAKE_MAX : count;
    m->unplugged = 0;
    mux_apply(m);
}

int ub_mux_test_on(ub_backend_t *b) { return ((mux_t *)b)->test_on; }

int ub_mux_test_plug(ub_backend_t *b, int i, int present)
{
    mux_t *m = (mux_t *)b;
    if (i < 0 || i >= m->test_on) {
        return -1;
    }
    if (present) {
        m->unplugged &= ~(1 << i);
    } else {
        m->unplugged |= 1 << i;
    }
    mux_apply(m);
    return 0;
}

int ub_mux_test_unplugged(ub_backend_t *b) { return ((mux_t *)b)->unplugged; }

void ub_fake_cdc_set_present_i(ub_backend_t *b, int i, int present)
{
    fake_t *f = (fake_t *)b;
    if (i < 0 || i >= f->n) {
        return;
    }
    fdev_t *d = &f->d[i];
    pthread_mutex_lock(&f->lock);
    int was = d->present;
    d->present = present;
    if (was && !present && d->open && d->done) {
        d->done(d->done_arg, NULL); // unplugged during a session
    }
    pthread_mutex_unlock(&f->lock);
}

void ub_fake_cdc_set_present(ub_backend_t *b, int present) { ub_fake_cdc_set_present_i(b, 0, present); }
