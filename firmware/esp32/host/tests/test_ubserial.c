// Tests of the serial bridge parts: line settings text, the chips' baud
// rate registers, the RFC 2217 codec, and the serial driver on the fake
// CDC ACM device (loopback, line settings, modem lines, unplug).
#include <unistd.h>

#include "testutil.h"
#include "ub_fake_cdc.h"
#include "ub_rfc2217.h"
#include "ub_serial.h"

static void test_line_text(void)
{
    ub_line_t l;
    char s[32];
    CHECK_EQ(ub_line_parse("115200", &l), 0);
    CHECK_EQ(l.baud, 115200);
    CHECK_EQ(l.data_bits, 8);
    ub_line_text(&l, s, sizeof(s));
    CHECK_STR(s, "115200 8N1");
    CHECK_EQ(ub_line_parse("9600 7E2", &l), 0);
    CHECK_EQ(l.data_bits, 7);
    CHECK_EQ(l.parity, 2);
    CHECK_EQ(l.stop_bits, 2);
    ub_line_text(&l, s, sizeof(s));
    CHECK_STR(s, "9600 7E2");
    CHECK_EQ(ub_line_parse("38400 8o1.5", &l), 0);
    ub_line_text(&l, s, sizeof(s));
    CHECK_STR(s, "38400 8O1.5");
    CHECK_EQ(ub_line_parse("abc", &l), -1);
    CHECK_EQ(ub_line_parse("10", &l), -1);
    CHECK_EQ(ub_line_parse("9600 9N1", &l), -1);
    CHECK_EQ(ub_line_parse("9600 8X1", &l), -1);
    CHECK_EQ(ub_line_parse("9600 8N3", &l), -1);
    CHECK_EQ(ub_line_parse("9600 8", &l), -1);
}

static double ch341_rate(int v)
{
    int ps = v & 3, fact = (v >> 2) & 1, div = 0x100 - ((v >> 8) & 0xff);
    return 48000000.0 / ((double)(1 << (12 - 3 * ps - fact)) * div);
}

static double ftdi_rate(uint32_t d)
{
    static const double frac[8] = {0, 0.5, 0.25, 0.125, 0.375, 0.625, 0.75, 0.875};
    double div = (double)(d & 0x3fff) + frac[(d >> 14) & 7];
    if (d == 0) {
        return 3000000;
    }
    if (d == 1) {
        return 2000000;
    }
    return 3000000.0 / div;
}

static void test_divisors(void)
{
    // Values the Linux drivers are known to produce.
    CHECK_EQ(ub_ch341_divisor(9600), 0xb202);
    CHECK_EQ(ub_ftdi_divisor(9600), 0x4138);
    CHECK_EQ(ub_ftdi_divisor(115200), 0x001a);
    static const uint32_t rates[] = {300, 1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600};
    for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        double r = rates[i];
        int c = ub_ch341_divisor(rates[i]);
        CHECK(c >= 0);
        double got = ch341_rate(c);
        if (got < r * 0.97 || got > r * 1.03) {
            fprintf(stderr, "CH341 %u: %f\n", (unsigned)rates[i], got);
        }
        CHECK(got >= r * 0.97 && got <= r * 1.03);
        double fg = ftdi_rate(ub_ftdi_divisor(rates[i]));
        if (fg < r * 0.97 || fg > r * 1.03) {
            fprintf(stderr, "FTDI %u: %f\n", (unsigned)rates[i], fg);
        }
        CHECK(fg >= r * 0.97 && fg <= r * 1.03);
    }
}

// ---- RFC 2217 codec ----

typedef struct {
    uint8_t out[512];
    size_t nout;
    uint8_t data[512];
    size_t ndata;
    uint32_t baud;
    int bits, parity, stop, dtr, rts, purged;
} rfc_t;

static void r_send(void *a, const uint8_t *p, size_t n)
{
    rfc_t *t = a;
    memcpy(t->out + t->nout, p, n);
    t->nout += n;
}
static void r_data(void *a, const uint8_t *p, size_t n)
{
    rfc_t *t = a;
    memcpy(t->data + t->ndata, p, n);
    t->ndata += n;
}
static uint32_t r_baud(void *a, uint32_t w)
{
    rfc_t *t = a;
    if (w && w != 12345) {
        t->baud = w;
    }
    return t->baud;
}
static int r_bits(void *a, int w)
{
    rfc_t *t = a;
    if (w) {
        t->bits = w;
    }
    return t->bits;
}
static int r_parity(void *a, int w)
{
    rfc_t *t = a;
    if (w) {
        t->parity = w;
    }
    return t->parity;
}
static int r_stop(void *a, int w)
{
    rfc_t *t = a;
    if (w) {
        t->stop = w;
    }
    return t->stop;
}
static int r_control(void *a, int v)
{
    rfc_t *t = a;
    if (v == 8 || v == 9) {
        t->dtr = v == 8;
    }
    if (v == 11 || v == 12) {
        t->rts = v == 11;
    }
    return v == 7 ? (t->dtr ? 8 : 9) : v;
}
static void r_purge(void *a, int w)
{
    rfc_t *t = a;
    t->purged = w;
}

static int has(const rfc_t *t, const uint8_t *seq, size_t n)
{
    for (size_t i = 0; i + n <= t->nout; i++) {
        if (memcmp(t->out + i, seq, n) == 0) {
            return 1;
        }
    }
    return 0;
}

static void test_rfc2217(void)
{
    rfc_t t = {.baud = 115200, .bits = 8, .parity = 1, .stop = 1};
    ub_rfc_ops_t ops = {&t, r_send, r_data, r_baud, r_bits, r_parity, r_stop, r_control, r_purge};
    ub_rfc_t r;
    ub_rfc_init(&r, &ops);
    ub_rfc_modem(&r, UB_MS_DSR); // not active yet: nothing sent
    CHECK_EQ(t.nout, 0);
    // pyserial's opening: DO ECHO, WILL SGA, DO SGA, WILL COM-PORT, DO COM-PORT.
    const uint8_t open[] = {255, 253, 1, 255, 251, 3, 255, 253, 3, 255, 251, 44, 255, 253, 44};
    ub_rfc_input(&r, open, sizeof(open));
    const uint8_t wont_echo[] = {255, 252, 1}, do_sga[] = {255, 253, 3}, will_sga[] = {255, 251, 3};
    const uint8_t do_cp[] = {255, 253, 44}, will_cp[] = {255, 251, 44};
    CHECK(has(&t, wont_echo, 3));
    CHECK(has(&t, do_sga, 3));
    CHECK(has(&t, will_sga, 3));
    CHECK(has(&t, do_cp, 3));
    CHECK(has(&t, will_cp, 3));
    CHECK(ub_rfc_active(&r));
    // The starting modem state went out when the option was agreed.
    const uint8_t ms0[] = {255, 250, 44, 107, 0x20, 255, 240};
    CHECK(has(&t, ms0, sizeof(ms0)));
    // The same request again gets no answer (no negotiation loops).
    t.nout = 0;
    ub_rfc_input(&r, open + 9, 6);
    CHECK_EQ(t.nout, 0);

    // SET-BAUDRATE 57600 (0x0000e100), split over two calls.
    const uint8_t sb[] = {255, 250, 44, 1, 0, 0, 0xe1, 0x00, 255, 240};
    ub_rfc_input(&r, sb, 4);
    ub_rfc_input(&r, sb + 4, sizeof(sb) - 4);
    CHECK_EQ(t.baud, 57600);
    const uint8_t sb_rep[] = {255, 250, 44, 101, 0, 0, 0xe1, 0x00, 255, 240};
    CHECK(has(&t, sb_rep, sizeof(sb_rep)));
    // A refused rate is answered with the one in force.
    const uint8_t bad[] = {255, 250, 44, 1, 0, 0, 0x30, 0x39, 255, 240};
    t.nout = 0;
    ub_rfc_input(&r, bad, sizeof(bad));
    CHECK(has(&t, sb_rep, sizeof(sb_rep)));
    // Data size, parity, stop size, DTR, purge.
    const uint8_t cmds[] = {255, 250, 44, 2, 7, 255, 240, 255, 250, 44, 3, 3, 255, 240, 255, 250, 44, 4, 2, 255, 240,
                            255, 250, 44, 5, 9, 255, 240, 255, 250, 44, 12, 3, 255, 240};
    t.nout = 0;
    ub_rfc_input(&r, cmds, sizeof(cmds));
    CHECK_EQ(t.bits, 7);
    CHECK_EQ(t.parity, 3);
    CHECK_EQ(t.stop, 2);
    CHECK_EQ(t.dtr, 0);
    CHECK_EQ(t.purged, 3);
    const uint8_t c_rep[] = {255, 250, 44, 105, 9, 255, 240};
    CHECK(has(&t, c_rep, sizeof(c_rep)));
    // A mask of 255 is sent back escaped.
    const uint8_t mask[] = {255, 250, 44, 11, 255, 255, 255, 240};
    t.nout = 0;
    ub_rfc_input(&r, mask, sizeof(mask));
    const uint8_t mask_rep[] = {255, 250, 44, 111, 255, 255, 255, 240};
    CHECK(has(&t, mask_rep, sizeof(mask_rep)));
    // Data: 0xFF doubled is one 0xFF; commands in the middle are taken out.
    const uint8_t d[] = {'a', 255, 255, 'b', 255, 241, 'c'};
    t.ndata = 0;
    ub_rfc_input(&r, d, sizeof(d));
    CHECK_EQ(t.ndata, 4);
    CHECK(memcmp(t.data, "a\xff" "bc", 4) == 0);
    // IAC split across calls.
    t.ndata = 0;
    const uint8_t d1[] = {'x', 255}, d2[] = {255, 'y'};
    ub_rfc_input(&r, d1, 2);
    ub_rfc_input(&r, d2, 2);
    CHECK_EQ(t.ndata, 3);
    CHECK(memcmp(t.data, "x\xffy", 3) == 0);
    // Escaping the other way.
    uint8_t e[16];
    const uint8_t raw[] = {1, 255, 2};
    CHECK_EQ(ub_rfc_escape(raw, 3, e, sizeof(e)), 4);
    CHECK(e[1] == 255 && e[2] == 255 && e[3] == 2);
    // Modem changes: sent once, with the change bits.
    t.nout = 0;
    ub_rfc_modem(&r, UB_MS_DSR | UB_MS_DCD);
    const uint8_t ms1[] = {255, 250, 44, 107, 0xa8, 255, 240};
    CHECK(has(&t, ms1, sizeof(ms1)));
    size_t was = t.nout;
    ub_rfc_modem(&r, UB_MS_DSR | UB_MS_DCD);
    CHECK_EQ(t.nout, was);
    // A poll answers with the state as it is.
    const uint8_t poll[] = {255, 250, 44, 7, 255, 240};
    t.nout = 0;
    ub_rfc_input(&r, poll, sizeof(poll));
    const uint8_t ms2[] = {255, 250, 44, 107, 0xa0, 255, 240};
    CHECK(has(&t, ms2, sizeof(ms2)));
    // Unknown options are refused.
    const uint8_t unk[] = {255, 251, 24, 255, 253, 31};
    t.nout = 0;
    ub_rfc_input(&r, unk, sizeof(unk));
    const uint8_t dont24[] = {255, 254, 24}, wont31[] = {255, 252, 31};
    CHECK(has(&t, dont24, 3));
    CHECK(has(&t, wont31, 3));
}

// ---- the driver on the fake device ----

static int wakes;
static void on_wake(void *a)
{
    (void)a;
    __atomic_add_fetch(&wakes, 1, __ATOMIC_SEQ_CST);
}

static void test_serdev(void)
{
    ub_backend_t *b = ub_fake_cdc_new_n(1);
    ub_devinfo_t info[2];
    CHECK_EQ(b->ops->list(b, info, 2), 1);
    CHECK_EQ(ub_serial_kind(&info[0]), UB_SER_CDC);
    ub_serdev_t *s = NULL;
    char err[96];
    ub_line_t l = UB_LINE_DEFAULT;
    CHECK_EQ(ub_serdev_open(b, "9-1", &l, on_wake, NULL, &s, err, sizeof(err)), -1); // no such device
    CHECK_EQ(ub_serdev_open(b, "1-1", &l, on_wake, NULL, &s, err, sizeof(err)), 0);
    if (s == NULL) {
        return;
    }
    CHECK_EQ(ub_serdev_kind(s), UB_SER_CDC);
    // Opening raised DTR and RTS: the loopback wiring shows DSR, DCD and RI.
    ub_serdev_service(s);
    CHECK_EQ(ub_serdev_modem(s), UB_MS_DSR | UB_MS_DCD | UB_MS_RI);
    // Loopback of every byte value.
    uint8_t out[600], in[600];
    for (int i = 0; i < 600; i++) {
        out[i] = (uint8_t)(i * 7);
    }
    CHECK_EQ(ub_serdev_write(s, out, sizeof(out)), sizeof(out));
    size_t got = 0;
    for (int i = 0; i < 50 && got < sizeof(in); i++) {
        ub_serdev_service(s);
        got += ub_serdev_read(s, in + got, sizeof(in) - got);
    }
    CHECK_EQ(got, sizeof(in));
    CHECK(memcmp(in, out, sizeof(in)) == 0);
    // A big write is taken in steps as the ring empties.
    static uint8_t big[20000], back[20000];
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (uint8_t)(i ^ (i >> 8));
    }
    size_t put = 0;
    got = 0;
    for (int i = 0; i < 2000 && got < sizeof(back); i++) {
        put += ub_serdev_write(s, big + put, sizeof(big) - put);
        ub_serdev_service(s);
        got += ub_serdev_read(s, back + got, sizeof(back) - got);
    }
    CHECK_EQ(got, sizeof(back));
    CHECK(memcmp(back, big, sizeof(back)) == 0);
    // Line settings and lines.
    ub_line_t l2 = {57600, 7, 2, 2};
    CHECK_EQ(ub_serdev_set_line(s, &l2), 0);
    ub_line_t now;
    ub_serdev_get_line(s, &now);
    CHECK_EQ(now.baud, 57600);
    ub_line_t badl = {57600, 9, 0, 0};
    CHECK_EQ(ub_serdev_set_line(s, &badl), -1);
    CHECK_EQ(ub_serdev_set_lines(s, 1, 0), 0);
    ub_serdev_service(s);
    CHECK_EQ(ub_serdev_modem(s), UB_MS_DSR | UB_MS_DCD);
    CHECK_EQ(ub_serdev_set_lines(s, 0, 1), 0);
    ub_serdev_service(s);
    CHECK_EQ(ub_serdev_modem(s), UB_MS_RI);
    CHECK_EQ(ub_serdev_brk(s, 1), 0);
    CHECK(wakes > 0);
    uint64_t rx, tx;
    ub_serdev_counts(s, &rx, &tx);
    CHECK_EQ(rx, 600 + sizeof(big));
    CHECK_EQ(tx, 600 + sizeof(big));
    // Unplugging ends it.
    CHECK_EQ(ub_serdev_gone(s), 0);
    ub_fake_cdc_set_present_i(b, 0, 0);
    CHECK_EQ(ub_serdev_gone(s), 1);
    ub_serdev_close(s);
    // Plugged in again: opens again.
    ub_fake_cdc_set_present_i(b, 0, 1);
    s = NULL;
    CHECK_EQ(ub_serdev_open(b, "1-1", &l, on_wake, NULL, &s, err, sizeof(err)), 0);
    // Busy while open.
    ub_serdev_t *s2 = NULL;
    CHECK_EQ(ub_serdev_open(b, "1-1", &l, on_wake, NULL, &s2, err, sizeof(err)), -1);
    CHECK_STR(err, "the device is in use");
    ub_serdev_close(s);
    free(b);
}

int main(void)
{
    RUN(test_line_text);
    RUN(test_divisors);
    RUN(test_rfc2217);
    RUN(test_serdev);
    return t_summary("ubserial");
}
