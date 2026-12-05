// Serial adapters driven through the device backend. See ub_serial.h.
//
// The vendor requests follow the Linux drivers (cdc-acm, cp210x, ch341,
// ftdi_sio), which are the reference for what these chips expect.
#include "ub_serial.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ub_log.h"

#define NRX 4
#define RXLEN 512 // bulk IN per URB: 8 full speed packets
#define NTX 2
#define TXLEN 1024
#define RING 4096
#define INTLEN 16
#define CTL_TIMEOUT_MS 2000
#define POLL_MS 250 // CP210x modem lines
#define MAX_RX_ERRORS 20

typedef struct {
    uint8_t *buf;
    size_t head, count, cap;
} ring_t;

static size_t ring_free(const ring_t *r) { return r->cap - r->count; }

static void ring_put(ring_t *r, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        r->buf[(r->head + r->count + i) % r->cap] = p[i];
    }
    r->count += n;
}

static size_t ring_get(ring_t *r, uint8_t *p, size_t n)
{
    if (n > r->count) {
        n = r->count;
    }
    for (size_t i = 0; i < n; i++) {
        p[i] = r->buf[(r->head + i) % r->cap];
    }
    r->head = (r->head + n) % r->cap;
    r->count -= n;
    return n;
}

struct ub_serdev {
    ub_backend_t *b;
    void *h;
    int kind;
    uint8_t ep_in, ep_out, ep_int; // endpoint numbers, 0 when none
    uint16_t comm_if;              // CDC control interface; CP210x interface
    uint16_t chan;                 // FTDI: 0 single port, 1 port A of a multi port chip
    int ftdi_hi;                   // FTDI FT2232/4232/232H/X: the baud index goes in the high byte
    uint8_t ch_ver;                // CH34x chip version
    ub_line_t line;
    int dtr, rts;
    void (*wake)(void *);
    void *arg;

    // Completion state, under ml.
    pthread_mutex_t ml;
    pthread_cond_t mc;
    int gone;
    int ctl_done;
    uint8_t rx_q[NRX]; // finished reads, in the order they finished
    int rx_nq;
    unsigned tx_done;
    int int_done;

    // Owner thread only.
    ub_urb_t rx[NRX];
    uint8_t *rxbuf[NRX];
    int rx_busy[NRX];
    ub_urb_t tx[NTX];
    uint8_t *txbuf[NTX];
    int tx_busy[NTX];
    ub_urb_t intr;
    uint8_t intbuf[INTLEN];
    int int_busy;
    ub_urb_t ctl;
    uint8_t ctlbuf[64];
    int ctl_dead; // a control transfer never came back: no more
    ring_t rxr, txr;
    int modem;
    uint32_t seq;
    long long last_poll_ms;
    int rx_errors;
    uint64_t nrx, ntx;
};

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ---- kinds ----

int ub_serial_kind(const ub_devinfo_t *d)
{
    const ub_usb_device_t *u = &d->dev;
    int acm = 0, data = 0;
    for (int i = 0; i < u->num_interfaces && i < UB_MAX_INTERFACES; i++) {
        if (u->interfaces[i].cls == 0x02 && u->interfaces[i].subcls == 0x02) {
            acm = 1;
        }
        if (u->interfaces[i].cls == 0x0a) {
            data = 1;
        }
    }
    if (acm && data) {
        return UB_SER_CDC;
    }
    uint16_t v = u->id_vendor, p = u->id_product;
    if (v == 0x10c4 && (p == 0xea60 || p == 0xea61 || p == 0xea63 || p == 0xea70 || p == 0xea71 || p == 0xea7a ||
                        p == 0xea7b || p == 0xea80)) {
        return UB_SER_CP210X;
    }
    if (v == 0x1a86 && (p == 0x7523 || p == 0x7522 || p == 0x5523 || p == 0xe523)) {
        return UB_SER_CH34X;
    }
    if (v == 0x0403 && (p == 0x6001 || p == 0x6010 || p == 0x6011 || p == 0x6014 || p == 0x6015)) {
        return UB_SER_FTDI;
    }
    return UB_SER_NONE;
}

const char *ub_serial_kind_name(int kind)
{
    switch (kind) {
    case UB_SER_CDC: return "CDC ACM";
    case UB_SER_CP210X: return "CP210x";
    case UB_SER_CH34X: return "CH34x";
    case UB_SER_FTDI: return "FTDI";
    default: return "";
    }
}

void ub_line_text(const ub_line_t *l, char *out, size_t cap)
{
    static const char par[] = "NOEMS";
    const char *stop = l->stop_bits == 1 ? "1.5" : l->stop_bits == 2 ? "2" : "1";
    snprintf(out, cap, "%u %u%c%s", (unsigned)l->baud, l->data_bits, l->parity < 5 ? par[l->parity] : '?', stop);
}

int ub_line_parse(const char *s, ub_line_t *l)
{
    unsigned long baud = 0;
    char *e;
    baud = strtoul(s, &e, 10);
    if (e == s || baud < 50 || baud > 4000000) {
        return -1;
    }
    ub_line_t r = {(uint32_t)baud, 8, 0, 0};
    while (*e == ' ') {
        e++;
    }
    if (*e) {
        if (e[0] < '5' || e[0] > '8') {
            return -1;
        }
        r.data_bits = (uint8_t)(e[0] - '0');
        const char *par = "NOEMS", *q = e[1] ? strchr(par, e[1] >= 'a' ? e[1] - 32 : e[1]) : NULL;
        if (q == NULL || e[1] == 0) {
            return -1;
        }
        r.parity = (uint8_t)(q - par);
        const char *st = e + 2;
        if (strcmp(st, "1") == 0) {
            r.stop_bits = 0;
        } else if (strcmp(st, "1.5") == 0) {
            r.stop_bits = 1;
        } else if (strcmp(st, "2") == 0) {
            r.stop_bits = 2;
        } else {
            return -1;
        }
    }
    *l = r;
    return 0;
}

// ---- transfers ----

static void done_cb(void *arg, ub_urb_t *u)
{
    ub_serdev_t *s = arg;
    pthread_mutex_lock(&s->ml);
    if (u == NULL) {
        s->gone = 1;
        pthread_cond_broadcast(&s->mc);
    } else if (u == &s->ctl) {
        s->ctl_done = 1;
        pthread_cond_broadcast(&s->mc);
    } else if (u == &s->intr) {
        s->int_done = 1;
    } else {
        for (int i = 0; i < NRX; i++) {
            if (u == &s->rx[i] && s->rx_nq < NRX) {
                s->rx_q[s->rx_nq++] = (uint8_t)i;
            }
        }
        for (int i = 0; i < NTX; i++) {
            if (u == &s->tx[i]) {
                s->tx_done |= 1u << i;
            }
        }
    }
    pthread_mutex_unlock(&s->ml);
    if (s->wake) {
        s->wake(s->arg);
    }
}

static int submit(ub_serdev_t *s, ub_urb_t *u, uint8_t ep, int dir, int type, uint8_t *buf, int len)
{
    memset(u, 0, sizeof(*u));
    u->seqnum = ++s->seq;
    u->ep = ep;
    u->dir = (uint8_t)dir;
    u->type = (uint8_t)type;
    u->transfer_flags = dir == UB_DIR_IN ? UB_URB_DIR_IN : 0;
    u->buf = buf;
    u->length = len;
    return s->b->ops->submit(s->b, s->h, u);
}

static void deadline(struct timespec *ts, int ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

// One control transfer, waited for. Returns the bytes received (IN), 0
// (OUT), or -1.
static int ctl(ub_serdev_t *s, uint8_t rt, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    if (s->ctl_dead || len > sizeof(s->ctlbuf)) {
        return -1;
    }
    int in = (rt & 0x80) != 0;
    if (!in && len) {
        memcpy(s->ctlbuf, data, len);
    }
    pthread_mutex_lock(&s->ml);
    s->ctl_done = 0;
    int gone = s->gone;
    pthread_mutex_unlock(&s->ml);
    if (gone) {
        return -1;
    }
    ub_urb_t *u = &s->ctl;
    memset(u, 0, sizeof(*u));
    u->seqnum = ++s->seq;
    u->ep = 0;
    u->dir = in ? UB_DIR_IN : UB_DIR_OUT;
    u->type = UB_EP_CONTROL;
    u->transfer_flags = in ? UB_URB_DIR_IN : 0;
    uint8_t setup[8] = {rt, req, (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)index, (uint8_t)(index >> 8),
                        (uint8_t)len, (uint8_t)(len >> 8)};
    memcpy(u->setup, setup, 8);
    u->buf = s->ctlbuf;
    u->length = len;
    if (s->b->ops->submit(s->b, s->h, u) != 0) {
        return -1;
    }
    struct timespec ts;
    deadline(&ts, CTL_TIMEOUT_MS);
    pthread_mutex_lock(&s->ml);
    while (!s->ctl_done) {
        if (pthread_cond_timedwait(&s->mc, &s->ml, &ts) == ETIMEDOUT) {
            break;
        }
    }
    int done = s->ctl_done;
    pthread_mutex_unlock(&s->ml);
    if (!done) {
        s->b->ops->unlink(s->b, s->h, u);
        deadline(&ts, 1000);
        pthread_mutex_lock(&s->ml);
        while (!s->ctl_done) {
            if (pthread_cond_timedwait(&s->mc, &s->ml, &ts) == ETIMEDOUT) {
                break;
            }
        }
        done = s->ctl_done;
        pthread_mutex_unlock(&s->ml);
        if (!done) {
            s->ctl_dead = 1; // the backend still holds it: never reuse
            UB_LOGW("serial: control request 0x%02x got no answer", req);
            return -1;
        }
    }
    if (u->status != 0) {
        UB_LOGD("serial: control request 0x%02x failed (%d)", req, (int)u->status);
        return -1;
    }
    if (in) {
        int n = u->actual_length < len ? u->actual_length : len;
        memcpy(data, s->ctlbuf, (size_t)n);
        return n;
    }
    return 0;
}

// ---- per chip ----

// CH341: divisor and prescaler for a baud rate (Linux ch341_get_divisor).
#define CH341_CLKRATE 48000000u
#define CH341_CLK_DIV(ps, fact) (1u << (12 - 3 * (ps) - (fact)))
#define CH341_MIN_RATE(ps) (CH341_CLKRATE / (CH341_CLK_DIV((ps), 1) * 512))

int ub_ch341_divisor(uint32_t speed)
{
    static const uint32_t min_rates[] = {CH341_MIN_RATE(0), CH341_MIN_RATE(1), CH341_MIN_RATE(2), CH341_MIN_RATE(3)};
    const uint32_t min_bps = (CH341_CLKRATE + CH341_CLK_DIV(0, 0) * 256 - 1) / (CH341_CLK_DIV(0, 0) * 256);
    const uint32_t max_bps = CH341_CLKRATE / (CH341_CLK_DIV(3, 0) * 2);
    if (speed < min_bps) {
        speed = min_bps;
    }
    if (speed > max_bps) {
        speed = max_bps;
    }
    unsigned fact = 1;
    int ps;
    for (ps = 3; ps >= 0; ps--) {
        if (speed > min_rates[ps]) {
            break;
        }
    }
    if (ps < 0) {
        return -1;
    }
    unsigned clk_div = CH341_CLK_DIV(ps, fact);
    unsigned div = CH341_CLKRATE / (clk_div * speed);
    if (div < 9 || div > 255) {
        div /= 2;
        clk_div *= 2;
        fact = 0;
    }
    if (div < 2) {
        return -1;
    }
    if (16 * CH341_CLKRATE / (clk_div * div) - 16 * speed >= 16 * speed - 16 * CH341_CLKRATE / (clk_div * (div + 1))) {
        div++;
    }
    if (fact == 1 && div % 2 == 0) {
        div /= 2;
        fact = 0;
    }
    return (int)((0x100 - div) << 8 | fact << 2 | (unsigned)ps);
}

// FTDI FT232BM/R baud divisor (Linux ftdi_232bm_baud_base_to_divisor).
uint32_t ub_ftdi_divisor(uint32_t baud)
{
    static const uint8_t divfrac[8] = {0, 3, 2, 4, 1, 5, 6, 7};
    uint32_t base = 48000000;
    uint32_t divisor3 = (base + baud) / (2 * baud);
    uint32_t divisor = divisor3 >> 3;
    divisor |= (uint32_t)divfrac[divisor3 & 7] << 14;
    if (divisor == 1) {
        divisor = 0;
    } else if (divisor == 0x4001) {
        divisor = 1;
    }
    return divisor;
}

static int apply_line(ub_serdev_t *s, const ub_line_t *l)
{
    uint8_t b[8];
    switch (s->kind) {
    case UB_SER_CDC:
        b[0] = (uint8_t)l->baud;
        b[1] = (uint8_t)(l->baud >> 8);
        b[2] = (uint8_t)(l->baud >> 16);
        b[3] = (uint8_t)(l->baud >> 24);
        b[4] = l->stop_bits;
        b[5] = l->parity;
        b[6] = l->data_bits;
        return ctl(s, 0x21, 0x20, 0, s->comm_if, b, 7);
    case UB_SER_CP210X:
        b[0] = (uint8_t)l->baud;
        b[1] = (uint8_t)(l->baud >> 8);
        b[2] = (uint8_t)(l->baud >> 16);
        b[3] = (uint8_t)(l->baud >> 24);
        if (ctl(s, 0x41, 0x1e, 0, s->comm_if, b, 4) != 0) {
            return -1;
        }
        return ctl(s, 0x41, 0x03, (uint16_t)(l->stop_bits | l->parity << 4 | l->data_bits << 8), s->comm_if, NULL, 0);
    case UB_SER_CH34X: {
        int div = ub_ch341_divisor(l->baud);
        if (div < 0) {
            return -1;
        }
        if (s->ch_ver > 0x27) {
            div |= 0x80;
        }
        if (ctl(s, 0x40, 0x9a, 0x1312, (uint16_t)div, NULL, 0) != 0) {
            return -1;
        }
        if (s->ch_ver < 0x30) {
            return 0; // older chips: 8N1 only
        }
        uint8_t lcr = 0x80 | 0x40 | (uint8_t)(l->data_bits - 5);
        if (l->parity) {
            static const uint8_t par[5] = {0, 0x08, 0x18, 0x28, 0x38};
            lcr |= par[l->parity < 5 ? l->parity : 0];
        }
        if (l->stop_bits == 2) {
            lcr |= 0x04;
        }
        return ctl(s, 0x40, 0x9a, 0x2518, lcr, NULL, 0);
    }
    case UB_SER_FTDI: {
        uint32_t d = ub_ftdi_divisor(l->baud);
        uint16_t index = (uint16_t)(d >> 16);
        if (s->ftdi_hi || s->chan) {
            index = (uint16_t)(index << 8 | s->chan);
        }
        if (ctl(s, 0x40, 3, (uint16_t)d, index, NULL, 0) != 0) {
            return -1;
        }
        return ctl(s, 0x40, 4, (uint16_t)(l->data_bits | l->parity << 8 | l->stop_bits << 11), s->chan, NULL, 0);
    }
    }
    return -1;
}

static int apply_lines(ub_serdev_t *s, int dtr, int rts)
{
    switch (s->kind) {
    case UB_SER_CDC: return ctl(s, 0x21, 0x22, (uint16_t)((dtr ? 1 : 0) | (rts ? 2 : 0)), s->comm_if, NULL, 0);
    case UB_SER_CP210X:
        return ctl(s, 0x41, 0x07, (uint16_t)(0x0300 | (dtr ? 1 : 0) | (rts ? 2 : 0)), s->comm_if, NULL, 0);
    case UB_SER_CH34X: {
        uint8_t c = (uint8_t)((dtr ? 0x20 : 0) | (rts ? 0x40 : 0));
        return ctl(s, 0x40, 0xa4, (uint16_t)(uint8_t)~c, 0, NULL, 0);
    }
    case UB_SER_FTDI:
        if (ctl(s, 0x40, 1, dtr ? 0x0101 : 0x0100, s->chan, NULL, 0) != 0) {
            return -1;
        }
        return ctl(s, 0x40, 1, rts ? 0x0202 : 0x0200, s->chan, NULL, 0);
    }
    return -1;
}

static int chip_init(ub_serdev_t *s)
{
    uint8_t b[8];
    switch (s->kind) {
    case UB_SER_CP210X:
        return ctl(s, 0x41, 0x00, 1, s->comm_if, NULL, 0); // IFC_ENABLE
    case UB_SER_CH34X:
        if (ctl(s, 0xc0, 0x5f, 0, 0, b, 2) < 1) {
            return -1;
        }
        s->ch_ver = b[0];
        UB_LOGI("serial: CH34x version 0x%02x", s->ch_ver);
        if (ctl(s, 0x40, 0xa1, 0, 0, NULL, 0) != 0) {
            return -1;
        }
        if (ctl(s, 0xc0, 0x95, 0x0706, 0, b, 2) >= 1) {
            uint8_t st = (uint8_t)~b[0] & 0x0f;
            s->modem = (st & 1 ? UB_MS_CTS : 0) | (st & 2 ? UB_MS_DSR : 0) | (st & 4 ? UB_MS_RI : 0) |
                       (st & 8 ? UB_MS_DCD : 0);
        }
        return 0;
    case UB_SER_FTDI:
        if (ctl(s, 0x40, 0, 0, s->chan, NULL, 0) != 0) { // reset
            return -1;
        }
        ctl(s, 0x40, 9, 8, s->chan, NULL, 0); // latency timer 8 ms (default 16)
        ctl(s, 0x40, 2, 0, s->chan, NULL, 0); // no flow control
        return 0;
    default:
        return 0;
    }
}

// ---- open, service, close ----

static void find_endpoints(ub_serdev_t *s)
{
    for (uint8_t ep = 1; ep < 16; ep++) {
        int tin = s->b->ops->ep_type(s->b, s->h, ep, UB_DIR_IN);
        int tout = s->b->ops->ep_type(s->b, s->h, ep, UB_DIR_OUT);
        if (tin == UB_EP_BULK && !s->ep_in) {
            s->ep_in = ep;
        }
        if (tin == UB_EP_INT && !s->ep_int) {
            s->ep_int = ep;
        }
        if (tout == UB_EP_BULK && !s->ep_out) {
            s->ep_out = ep;
        }
    }
}

static void free_dev(ub_serdev_t *s)
{
    for (int i = 0; i < NRX; i++) {
        free(s->rxbuf[i]);
    }
    for (int i = 0; i < NTX; i++) {
        free(s->txbuf[i]);
    }
    free(s->rxr.buf);
    free(s->txr.buf);
    pthread_mutex_destroy(&s->ml);
    pthread_cond_destroy(&s->mc);
    free(s);
}

int ub_serdev_open(ub_backend_t *b, const char *busid, const ub_line_t *line, void (*wake)(void *), void *arg,
                   ub_serdev_t **out, char *err, size_t errcap)
{
    ub_serdev_t *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    pthread_mutex_init(&s->ml, NULL);
    pthread_cond_init(&s->mc, NULL);
    s->b = b;
    s->wake = wake;
    s->arg = arg;
    s->rxr.cap = s->txr.cap = RING;
    s->rxr.buf = malloc(RING);
    s->txr.buf = malloc(RING);
    int ok = s->rxr.buf && s->txr.buf;
    for (int i = 0; i < NRX; i++) {
        ok = ok && (s->rxbuf[i] = malloc(RXLEN)) != NULL;
    }
    for (int i = 0; i < NTX; i++) {
        ok = ok && (s->txbuf[i] = malloc(TXLEN)) != NULL;
    }
    if (!ok) {
        free_dev(s);
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    ub_devinfo_t info;
    int st = b->ops->open(b, busid, &info, done_cb, s, &s->h);
    if (st != UB_ST_OK) {
        free_dev(s);
        snprintf(err, errcap, st == UB_ST_DEV_BUSY ? "the device is in use" : st == UB_ST_NODEV ? "no such device"
                                                                                                   : "the ESP cannot set it up");
        return -1;
    }
    s->kind = ub_serial_kind(&info);
    for (int i = 0; i < info.dev.num_interfaces && i < UB_MAX_INTERFACES; i++) {
        if (info.dev.interfaces[i].cls == 0x02) {
            s->comm_if = (uint16_t)i; // interface numbers follow their order
            break;
        }
    }
    if (s->kind == UB_SER_FTDI && info.dev.num_interfaces > 1) {
        s->chan = 1; // port A of a multi port chip
    }
    uint16_t pid = info.dev.id_product;
    s->ftdi_hi = s->kind == UB_SER_FTDI && (pid == 0x6010 || pid == 0x6011 || pid == 0x6014 || pid == 0x6015);
    find_endpoints(s);
    if (s->kind == UB_SER_NONE || !s->ep_in || !s->ep_out) {
        snprintf(err, errcap, s->kind == UB_SER_NONE ? "not a serial adapter the ESP can drive" : "no data endpoints");
        b->ops->close(b, s->h);
        free_dev(s);
        return -1;
    }
    s->line = *line;
    s->dtr = s->rts = 1;
    if (chip_init(s) != 0 || apply_line(s, &s->line) != 0 || apply_lines(s, 1, 1) != 0) {
        snprintf(err, errcap, "the %s adapter did not accept its settings", ub_serial_kind_name(s->kind));
        b->ops->close(b, s->h);
        free_dev(s);
        return -1;
    }
    s->last_poll_ms = 0;
    ub_serdev_service(s); // starts the reads
    *out = s;
    return 0;
}

static void take_rx(ub_serdev_t *s, const uint8_t *p, int n)
{
    if (s->kind == UB_SER_FTDI) {
        // Every 64 byte packet starts with two status bytes; the first
        // carries the modem lines in the RFC 2217 layout.
        for (int off = 0; off < n; off += 64) {
            int pkt = n - off < 64 ? n - off : 64;
            if (pkt < 2) {
                break;
            }
            s->modem = p[off] & 0xf0;
            size_t d = (size_t)(pkt - 2);
            if (d > ring_free(&s->rxr)) {
                d = ring_free(&s->rxr);
            }
            ring_put(&s->rxr, p + off + 2, d);
            s->nrx += d;
        }
        return;
    }
    size_t d = (size_t)n;
    if (d > ring_free(&s->rxr)) {
        d = ring_free(&s->rxr); // cannot happen: reads start only with room
    }
    ring_put(&s->rxr, p, d);
    s->nrx += d;
}

static void take_int(ub_serdev_t *s, const uint8_t *p, int n)
{
    if (s->kind == UB_SER_CDC && n >= 10 && p[1] == 0x20) {
        // SERIAL_STATE: bit 0 DCD, 1 DSR, 3 RI (CDC has no CTS).
        uint8_t st = p[8];
        s->modem = (s->modem & UB_MS_CTS) | (st & 1 ? UB_MS_DCD : 0) | (st & 2 ? UB_MS_DSR : 0) | (st & 8 ? UB_MS_RI : 0);
    } else if (s->kind == UB_SER_CH34X && n >= 4) {
        uint8_t st = (uint8_t)~p[2] & 0x0f;
        s->modem = (st & 1 ? UB_MS_CTS : 0) | (st & 2 ? UB_MS_DSR : 0) | (st & 4 ? UB_MS_RI : 0) | (st & 8 ? UB_MS_DCD : 0);
    }
}

void ub_serdev_service(ub_serdev_t *s)
{
    pthread_mutex_lock(&s->ml);
    uint8_t rxq[NRX];
    int nq = s->rx_nq;
    memcpy(rxq, s->rx_q, sizeof(rxq));
    s->rx_nq = 0;
    unsigned txd = s->tx_done;
    int intd = s->int_done, gone = s->gone;
    s->tx_done = 0;
    s->int_done = 0;
    pthread_mutex_unlock(&s->ml);

    // In the order they finished: the device's byte order.
    for (int q = 0; q < nq; q++) {
        int i = rxq[q];
        s->rx_busy[i] = 0;
        ub_urb_t *u = &s->rx[i];
        if (u->status == 0) {
            take_rx(s, s->rxbuf[i], u->actual_length);
            s->rx_errors = 0;
        } else if (u->status != -UB_LINUX_ESHUTDOWN && u->status != -UB_LINUX_ENODEV &&
                   u->status != -UB_LINUX_ECONNRESET) {
            if (++s->rx_errors == MAX_RX_ERRORS) {
                UB_LOGW("serial: reads keep failing (%d): ending the session", (int)u->status);
                pthread_mutex_lock(&s->ml);
                s->gone = 1; // a silent port helps nobody: the client sees it close
                pthread_mutex_unlock(&s->ml);
            }
        }
    }
    for (int i = 0; i < NTX; i++) {
        if (txd & (1u << i)) {
            s->tx_busy[i] = 0;
            if (s->tx[i].status == 0) {
                s->ntx += (uint64_t)s->tx[i].actual_length;
            } else {
                UB_LOGD("serial: write failed (%d)", (int)s->tx[i].status);
            }
        }
    }
    if (intd) {
        s->int_busy = 0;
        if (s->intr.status == 0) {
            take_int(s, s->intbuf, s->intr.actual_length);
        }
    }
    if (gone) {
        return;
    }
    // Reads: only while the ring has room for every read in flight.
    int busy = 0;
    for (int i = 0; i < NRX; i++) {
        busy += s->rx_busy[i];
    }
    for (int i = 0; i < NRX && s->rx_errors < MAX_RX_ERRORS; i++) {
        if (s->rx_busy[i] || ring_free(&s->rxr) < (size_t)(busy + 1) * RXLEN) {
            continue;
        }
        s->rx_busy[i] = 1;
        if (submit(s, &s->rx[i], s->ep_in, UB_DIR_IN, UB_EP_BULK, s->rxbuf[i], RXLEN) != 0) {
            s->rx_busy[i] = 0;
            s->rx_errors++;
            break;
        }
        busy++;
    }
    for (int i = 0; i < NTX && s->txr.count > 0; i++) {
        if (s->tx_busy[i]) {
            continue;
        }
        size_t n = ring_get(&s->txr, s->txbuf[i], TXLEN);
        s->tx_busy[i] = 1;
        if (submit(s, &s->tx[i], s->ep_out, UB_DIR_OUT, UB_EP_BULK, s->txbuf[i], (int)n) != 0) {
            s->tx_busy[i] = 0;
            UB_LOGD("serial: a write was refused");
        }
    }
    if (s->ep_int && !s->int_busy && (s->kind == UB_SER_CDC || s->kind == UB_SER_CH34X)) {
        s->int_busy = 1;
        if (submit(s, &s->intr, s->ep_int, UB_DIR_IN, UB_EP_INT, s->intbuf, INTLEN) != 0) {
            s->int_busy = 0;
            s->ep_int = 0; // no more tries
        }
    }
    if (s->kind == UB_SER_CP210X && now_ms() - s->last_poll_ms >= POLL_MS) {
        s->last_poll_ms = now_ms();
        uint8_t m;
        if (ctl(s, 0xc1, 0x08, 0, s->comm_if, &m, 1) == 1) {
            s->modem = m & 0xf0; // same bit layout: CTS 0x10, DSR 0x20, RI 0x40, DCD 0x80
        }
    }
}

size_t ub_serdev_read(ub_serdev_t *s, uint8_t *p, size_t cap) { return ring_get(&s->rxr, p, cap); }

size_t ub_serdev_write_room(ub_serdev_t *s) { return ring_free(&s->txr); }

size_t ub_serdev_write(ub_serdev_t *s, const uint8_t *p, size_t n)
{
    if (n > ring_free(&s->txr)) {
        n = ring_free(&s->txr);
    }
    ring_put(&s->txr, p, n);
    return n;
}

size_t ub_serdev_tx_pending(ub_serdev_t *s)
{
    size_t n = s->txr.count;
    for (int i = 0; i < NTX; i++) {
        n += s->tx_busy[i] ? (size_t)s->tx[i].length : 0;
    }
    return n;
}

int ub_serdev_set_line(ub_serdev_t *s, const ub_line_t *l)
{
    if (l->baud < 50 || l->baud > 4000000 || l->data_bits < 5 || l->data_bits > 8 || l->parity > 4 || l->stop_bits > 2) {
        return -1;
    }
    if (apply_line(s, l) != 0) {
        return -1;
    }
    s->line = *l;
    return 0;
}

void ub_serdev_get_line(ub_serdev_t *s, ub_line_t *l) { *l = s->line; }

int ub_serdev_set_lines(ub_serdev_t *s, int dtr, int rts)
{
    if (apply_lines(s, dtr, rts) != 0) {
        return -1;
    }
    s->dtr = dtr;
    s->rts = rts;
    return 0;
}

void ub_serdev_get_lines(ub_serdev_t *s, int *dtr, int *rts)
{
    *dtr = s->dtr;
    *rts = s->rts;
}

int ub_serdev_modem(ub_serdev_t *s) { return s->modem; }

void ub_serdev_purge(ub_serdev_t *s, int rx, int tx)
{
    if (rx) {
        s->rxr.head = s->rxr.count = 0;
    }
    if (tx) {
        s->txr.head = s->txr.count = 0;
    }
    if (s->kind == UB_SER_FTDI) {
        if (rx) {
            ctl(s, 0x40, 0, 1, s->chan, NULL, 0);
        }
        if (tx) {
            ctl(s, 0x40, 0, 2, s->chan, NULL, 0);
        }
    } else if (s->kind == UB_SER_CP210X) {
        ctl(s, 0x41, 0x12, (uint16_t)((rx ? 0x0a : 0) | (tx ? 0x05 : 0)), s->comm_if, NULL, 0);
    }
}

int ub_serdev_brk(ub_serdev_t *s, int on)
{
    switch (s->kind) {
    case UB_SER_CDC: return ctl(s, 0x21, 0x23, on ? 0xffff : 0, s->comm_if, NULL, 0);
    case UB_SER_CP210X: return ctl(s, 0x41, 0x05, on ? 1 : 0, s->comm_if, NULL, 0);
    case UB_SER_FTDI: {
        const ub_line_t *l = &s->line;
        uint16_t v = (uint16_t)(l->data_bits | l->parity << 8 | l->stop_bits << 11 | (on ? 1 << 14 : 0));
        return ctl(s, 0x40, 4, v, s->chan, NULL, 0);
    }
    default: return -1;
    }
}

int ub_serdev_gone(ub_serdev_t *s)
{
    pthread_mutex_lock(&s->ml);
    int g = s->gone;
    pthread_mutex_unlock(&s->ml);
    return g;
}

int ub_serdev_kind(ub_serdev_t *s) { return s->kind; }

void ub_serdev_counts(ub_serdev_t *s, uint64_t *rx, uint64_t *tx)
{
    *rx = s->nrx;
    *tx = s->ntx;
}

void ub_serdev_close(ub_serdev_t *s)
{
    if (s == NULL) {
        return;
    }
    if (!ub_serdev_gone(s)) {
        apply_lines(s, 0, 0); // as a computer does when it closes the port
        if (s->kind == UB_SER_CP210X) {
            ctl(s, 0x41, 0x00, 0, s->comm_if, NULL, 0); // IFC_DISABLE
        }
    }
    // Every URB is finished when close returns.
    s->b->ops->close(s->b, s->h);
    free_dev(s);
}
