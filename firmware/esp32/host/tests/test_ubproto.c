// Unit tests for components/ubproto (USB/IP codec, session, JSON, wire
// lines) and components/ubfake. Run: test_ubproto path/to/go_vectors.txt
#include "testutil.h"
#include "ub_fake_cdc.h"
#include "ub_json.h"
#include "ub_session.h"
#include "ub_throttle.h"
#include "ub_usbip.h"
#include "ub_wire.h"

static const char *vectors;

static void fake_dev(ub_usb_device_t *d)
{
    memset(d, 0, sizeof(*d));
    strcpy(d->path, "/esp32s3/usb1/1-1");
    strcpy(d->busid, "1-1");
    d->busnum = 1;
    d->devnum = 2;
    d->speed = UB_SPEED_FULL;
    d->id_vendor = 0x1209;
    d->id_product = 0x0001;
    d->bcd_device = 0x0100;
    d->dev_class = 2;
    d->config_value = 1;
    d->num_configs = 1;
    d->num_interfaces = 2;
    d->interfaces[0] = (ub_interface_t){2, 2, 1};
    d->interfaces[1] = (ub_interface_t){0x0a, 0, 0};
}

// ---- op messages ----

static void test_op_header(void)
{
    uint8_t b[8];
    CHECK_EQ(ub_op_header_encode(b, sizeof(b), UB_OP_REP_IMPORT, UB_ST_NODEV), 8);
    const uint8_t want[8] = {0x01, 0x11, 0x00, 0x03, 0, 0, 0, 4};
    CHECK(memcmp(b, want, 8) == 0);
    ub_op_header_t h;
    CHECK_EQ(ub_op_header_decode(b, 8, &h), 8);
    CHECK_EQ(h.version, 0x0111);
    CHECK_EQ(h.code, UB_OP_REP_IMPORT);
    CHECK_EQ(h.status, UB_ST_NODEV);
    CHECK_EQ(ub_op_header_decode(b, 7, &h), UB_ERR_SHORT);
    CHECK_EQ(ub_op_header_encode(b, 7, 1, 0), UB_ERR_SPACE);
}

static void test_device_record(void)
{
    ub_usb_device_t d, e;
    fake_dev(&d);
    uint8_t b[UB_DEVICE_SIZE];
    CHECK_EQ(ub_device_encode(b, sizeof(b), &d), UB_DEVICE_SIZE);
    CHECK_EQ(ub_device_decode(b, sizeof(b), &e), UB_DEVICE_SIZE);
    CHECK_STR(e.path, d.path);
    CHECK_STR(e.busid, d.busid);
    CHECK_EQ(e.busnum, 1);
    CHECK_EQ(e.devnum, 2);
    CHECK_EQ(e.speed, UB_SPEED_FULL);
    CHECK_EQ(e.id_vendor, 0x1209);
    CHECK_EQ(e.id_product, 1);
    CHECK_EQ(e.bcd_device, 0x0100);
    CHECK_EQ(e.num_interfaces, 2);
    CHECK_EQ(ub_devid(&e), 0x00010002);
    CHECK_EQ(ub_device_decode(b, UB_DEVICE_SIZE - 1, &e), UB_ERR_SHORT);
    CHECK_EQ(ub_device_encode(b, UB_DEVICE_SIZE - 1, &d), UB_ERR_SPACE);
    // A busid of 32 characters leaves no NUL: refused, as in Go.
    memset(d.busid, 'x', 31);
    d.busid[31] = 0;
    CHECK_EQ(ub_device_encode(b, sizeof(b), &d), UB_DEVICE_SIZE);
    char big[300];
    memset(big, 'p', 299);
    big[299] = 0;
    memcpy(d.path, big, UB_PATH_SIZE - 1);
    d.path[UB_PATH_SIZE - 1] = 'p'; // no terminator inside the field
    CHECK_EQ(ub_device_encode(b, sizeof(b), &d), UB_ERR_RANGE);
    // Decoding a field without NUL keeps it bounded.
    memset(b, 'q', UB_PATH_SIZE + UB_BUSID_SIZE);
    CHECK_EQ(ub_device_decode(b, sizeof(b), &e), UB_DEVICE_SIZE);
    CHECK_EQ(strlen(e.path), UB_PATH_SIZE - 1);
    CHECK_EQ(strlen(e.busid), UB_BUSID_SIZE - 1);
}

static void test_devlist_against_go(void)
{
    ub_usb_device_t d;
    fake_dev(&d);
    uint8_t b[1024];
    int n = ub_rep_devlist_encode(b, sizeof(b), &d, 1);
    CHECK_EQ(n, 8 + 4 + 312 + 2 * 4);
    CHECK_EQ((size_t)n, ub_rep_devlist_size(&d, 1));
    const char *hex = t_vector(vectors, "DEVLIST", 0);
    CHECK(hex != NULL);
    if (hex) {
        uint8_t want[1024];
        size_t wl = t_unhex(hex, want, sizeof(want));
        CHECK_EQ(wl, (size_t)n);
        CHECK(memcmp(b, want, wl) == 0);
    }
    ub_usb_device_t out[4];
    int count = -1;
    CHECK_EQ(ub_rep_devlist_decode(b, (size_t)n, out, 4, &count), n);
    CHECK_EQ(count, 1);
    CHECK_EQ(out[0].interfaces[0].cls, 2);
    CHECK_EQ(out[0].interfaces[1].cls, 0x0a);
    // Every truncation is reported as short, never read past the end.
    for (int cut = 0; cut < n; cut++) {
        CHECK_EQ(ub_rep_devlist_decode(b, (size_t)cut, out, 4, &count), UB_ERR_SHORT);
    }
    // A hostile count is refused before anything is read.
    ub_put32(b + 8, 5000);
    CHECK_EQ(ub_rep_devlist_decode(b, (size_t)n, out, 4, &count), UB_ERR_RANGE);
    ub_put32(b + 8, 5);
    CHECK_EQ(ub_rep_devlist_decode(b, (size_t)n, out, 4, &count), UB_ERR_RANGE);
    // Too many interfaces in a record.
    ub_put32(b + 8, 1);
    b[12 + 311] = 200;
    CHECK_EQ(ub_rep_devlist_decode(b, (size_t)n, out, 4, &count), UB_ERR_RANGE);
    CHECK_EQ(ub_rep_devlist_encode(b, 10, &d, 1), UB_ERR_SPACE);
    // An empty list.
    CHECK_EQ(ub_rep_devlist_encode(b, sizeof(b), NULL, 0), 12);
}

static void test_import_against_go(void)
{
    uint8_t b[400];
    CHECK_EQ(ub_req_import_encode(b, sizeof(b), "1-1"), 40);
    const char *hex = t_vector(vectors, "REQIMPORT", 0);
    uint8_t want[400];
    CHECK(hex != NULL);
    if (hex) {
        CHECK_EQ(t_unhex(hex, want, sizeof(want)), 40);
        CHECK(memcmp(b, want, 40) == 0);
    }
    char busid[UB_BUSID_SIZE];
    CHECK_EQ(ub_req_import_decode(b, 40, busid), 40);
    CHECK_STR(busid, "1-1");
    CHECK_EQ(ub_req_import_decode(b, 39, busid), UB_ERR_SHORT);
    b[3] = 0x05; // OP_REQ_DEVLIST is not an import
    CHECK_EQ(ub_req_import_decode(b, 40, busid), UB_ERR_PROTO);

    ub_usb_device_t d;
    fake_dev(&d);
    CHECK_EQ(ub_rep_import_encode(b, sizeof(b), UB_ST_OK, &d), 320);
    hex = t_vector(vectors, "IMPORT", 0);
    CHECK(hex != NULL);
    if (hex) {
        CHECK_EQ(t_unhex(hex, want, sizeof(want)), 320);
        CHECK(memcmp(b, want, 320) == 0);
    }
    CHECK_EQ(ub_rep_import_encode(b, sizeof(b), UB_ST_NODEV, NULL), 8);
    CHECK_EQ(b[7], UB_ST_NODEV);
    CHECK_EQ(ub_rep_import_encode(b, sizeof(b), UB_ST_OK, NULL), UB_ERR_RANGE);
    CHECK_EQ(ub_rep_import_encode(b, 100, UB_ST_OK, &d), UB_ERR_SPACE);
}

// ---- URB headers ----

static void test_urb_headers(void)
{
    ub_urb_header_t h = {.command = UB_CMD_SUBMIT, .seqnum = 7, .devid = 0x10002, .direction = UB_DIR_IN, .ep = 0};
    h.u.submit.transfer_flags = UB_URB_DIR_IN;
    h.u.submit.transfer_buffer_length = 18;
    h.u.submit.number_of_packets = 0;
    const uint8_t setup[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
    memcpy(h.u.submit.setup, setup, 8);
    uint8_t b[48];
    CHECK_EQ(ub_urb_header_encode(b, sizeof(b), &h), 48);
    // Layout from the kernel's usbip_header_basic + usbip_header_cmd_submit.
    const uint8_t want[48] = {
        0, 0, 0, 1, 0, 0, 0, 7, 0, 1, 0, 2, 0, 0, 0, 1, 0, 0, 0, 0,
        0, 0, 2, 0, 0, 0, 0, 18, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0x80, 6, 0, 1, 0, 0, 18, 0,
    };
    CHECK(memcmp(b, want, 48) == 0);
    ub_urb_header_t g;
    CHECK_EQ(ub_urb_header_decode(b, 48, &g), 48);
    CHECK_EQ(g.seqnum, 7);
    CHECK_EQ(g.u.submit.transfer_buffer_length, 18);
    CHECK(memcmp(g.u.submit.setup, setup, 8) == 0);
    CHECK_EQ(ub_urb_header_decode(b, 47, &g), UB_ERR_SHORT);

    ub_urb_header_t r = {.command = UB_RET_SUBMIT, .seqnum = 9};
    r.u.ret_submit.status = -UB_LINUX_EPIPE;
    r.u.ret_submit.actual_length = 3;
    CHECK_EQ(ub_urb_header_encode(b, 48, &r), 48);
    CHECK_EQ(ub_urb_header_decode(b, 48, &g), 48);
    CHECK_EQ(g.u.ret_submit.status, -32);
    CHECK_EQ(g.u.ret_submit.actual_length, 3);
    CHECK_EQ(b[20], 0xff); // -32 big endian
    CHECK_EQ(b[23], 0xe0);

    ub_urb_header_t u = {.command = UB_CMD_UNLINK, .seqnum = 10};
    u.u.unlink.seqnum = 9;
    CHECK_EQ(ub_urb_header_encode(b, 48, &u), 48);
    CHECK_EQ(ub_urb_header_decode(b, 48, &g), 48);
    CHECK_EQ(g.u.unlink.seqnum, 9);
    for (int i = 24; i < 48; i++) {
        CHECK_EQ(b[i], 0); // padding
    }
    ub_urb_header_t ru = {.command = UB_RET_UNLINK, .seqnum = 10};
    ru.u.ret_unlink.status = -UB_LINUX_ECONNRESET;
    CHECK_EQ(ub_urb_header_encode(b, 48, &ru), 48);
    CHECK_EQ(ub_urb_header_decode(b, 48, &g), 48);
    CHECK_EQ(g.u.ret_unlink.status, -104);

    ub_urb_header_t bad = {.command = 5};
    CHECK_EQ(ub_urb_header_encode(b, 48, &bad), UB_ERR_PROTO);
    ub_put32(b, 0);
    CHECK_EQ(ub_urb_header_decode(b, 48, &g), UB_ERR_PROTO);
    CHECK_EQ(ub_urb_header_encode(b, 47, &r), UB_ERR_SPACE);

    ub_iso_desc_t iso = {.offset = 1, .length = 2, .actual_length = 3, .status = -71}, iso2;
    CHECK_EQ(ub_iso_desc_encode(b, 16, &iso), 16);
    CHECK_EQ(ub_iso_desc_decode(b, 16, &iso2), 16);
    CHECK_EQ(iso2.status, -71);
    CHECK_EQ(ub_iso_desc_decode(b, 15, &iso2), UB_ERR_SHORT);
}

// ---- session with the fake CDC device ----

typedef struct {
    uint8_t *buf;
    size_t len, cap;
    int fail;
} sink_t;

static int sink_write(void *io, const uint8_t *p, size_t n)
{
    sink_t *s = io;
    if (s->fail) {
        return -1;
    }
    if (s->len + n > s->cap) {
        s->cap = (s->len + n) * 2;
        s->buf = realloc(s->buf, s->cap);
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    return 0;
}

static int notified;
static void notify(void *arg)
{
    (void)arg;
    notified++;
}

// Pops one reply from the sink: header and any IN data. Returns 0 or -1.
static int pop_reply(sink_t *s, ub_urb_header_t *h, uint8_t *data, size_t cap, size_t *dlen, int in)
{
    if (s->len < 48 || ub_urb_header_decode(s->buf, s->len, h) != 48) {
        return -1;
    }
    size_t d = 0;
    if (h->command == UB_RET_SUBMIT && in && h->u.ret_submit.actual_length > 0) {
        d = (size_t)h->u.ret_submit.actual_length;
    }
    if (s->len < 48 + d || d > cap) {
        return -1;
    }
    memcpy(data, s->buf + 48, d);
    *dlen = d;
    memmove(s->buf, s->buf + 48 + d, s->len - 48 - d);
    s->len -= 48 + d;
    return 0;
}

static void submit_cmd(uint8_t *b, uint32_t seq, uint32_t devid, uint32_t dir, uint32_t ep, int32_t len,
                       const uint8_t *setup)
{
    ub_urb_header_t h = {.command = UB_CMD_SUBMIT, .seqnum = seq, .devid = devid, .direction = dir, .ep = ep};
    h.u.submit.transfer_buffer_length = len;
    h.u.submit.transfer_flags = dir == UB_DIR_IN ? UB_URB_DIR_IN : 0;
    if (setup) {
        memcpy(h.u.submit.setup, setup, 8);
    }
    ub_urb_header_encode(b, 48, &h);
}

static void unlink_cmd(uint8_t *b, uint32_t seq, uint32_t devid, uint32_t target)
{
    ub_urb_header_t h = {.command = UB_CMD_UNLINK, .seqnum = seq, .devid = devid};
    h.u.unlink.seqnum = target;
    ub_urb_header_encode(b, 48, &h);
}

typedef struct {
    ub_backend_t *b;
    ub_session_t *s;
    sink_t sink;
    uint32_t devid;
} sess_t;

static void sess_open(sess_t *x)
{
    memset(x, 0, sizeof(*x));
    x->b = ub_fake_cdc_new();
    x->s = ub_session_new(x->b, sink_write, &x->sink, notify, NULL);
    ub_devinfo_t info;
    void *h = NULL;
    CHECK_EQ(x->b->ops->open(x->b, "1-1", &info, ub_session_complete, x->s, &h), UB_ST_OK);
    x->devid = ub_devid(&info.dev);
    ub_session_opened(x->s, x->devid, h);
}

static void sess_close(sess_t *x)
{
    ub_session_free(x->s);
    free(x->sink.buf);
    free(x->b);
}

// Feeds the bytes either whole or one at a time.
static int feed(sess_t *x, const uint8_t *p, size_t n, int bytewise)
{
    if (!bytewise) {
        return ub_session_feed(x->s, p, n);
    }
    for (size_t i = 0; i < n; i++) {
        int r = ub_session_feed(x->s, p + i, 1);
        if (r != UB_OK) {
            return r;
        }
    }
    return UB_OK;
}

static void session_flow(int bytewise)
{
    sess_t x;
    sess_open(&x);
    uint8_t cmd[256];
    ub_urb_header_t h;
    uint8_t data[256];
    size_t dl;

    // GET_DESCRIPTOR(device): 18 bytes back.
    const uint8_t gd[8] = {0x80, 6, 0, 1, 0, 0, 64, 0};
    submit_cmd(cmd, 1, x.devid, UB_DIR_IN, 0, 64, gd);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    CHECK(notified > 0);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 1), 0);
    CHECK_EQ(h.command, UB_RET_SUBMIT);
    CHECK_EQ(h.seqnum, 1);
    CHECK_EQ(h.devid, 0); // like the Linux stub
    CHECK_EQ(h.u.ret_submit.status, 0);
    CHECK_EQ(h.u.ret_submit.actual_length, 18);
    CHECK_EQ(dl, 18);
    CHECK_EQ(data[0], 18);
    CHECK_EQ(data[8], 0x09);
    CHECK_EQ(data[9], 0x12);

    // Bulk IN waits; bulk OUT "hello" completes and feeds it.
    submit_cmd(cmd, 2, x.devid, UB_DIR_IN, 2, 64, NULL);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    CHECK_EQ(x.sink.len, 0);
    CHECK_EQ(ub_session_pending(x.s), 1);
    submit_cmd(cmd, 3, x.devid, UB_DIR_OUT, 2, 5, NULL);
    memcpy(cmd + 48, "hello", 5);
    CHECK_EQ(feed(&x, cmd, 53, bytewise), UB_OK);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 0), 0);
    CHECK_EQ(h.seqnum, 3);
    CHECK_EQ(h.u.ret_submit.actual_length, 5);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 1), 0);
    CHECK_EQ(h.seqnum, 2);
    CHECK_EQ(dl, 5);
    CHECK(memcmp(data, "hello", 5) == 0);
    CHECK_EQ(ub_session_pending(x.s), 0);

    // Unlink a pending bulk IN: RET_UNLINK with the unlink's seqnum and
    // -ECONNRESET, and no RET_SUBMIT.
    submit_cmd(cmd, 4, x.devid, UB_DIR_IN, 2, 64, NULL);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    unlink_cmd(cmd, 5, x.devid, 4);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 1), 0);
    CHECK_EQ(h.command, UB_RET_UNLINK);
    CHECK_EQ(h.seqnum, 5);
    CHECK_EQ(h.u.ret_unlink.status, -UB_LINUX_ECONNRESET);
    CHECK_EQ(x.sink.len, 0);

    // Unlink of something already given back: status 0 at once.
    unlink_cmd(cmd, 6, x.devid, 2);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 1), 0);
    CHECK_EQ(h.command, UB_RET_UNLINK);
    CHECK_EQ(h.seqnum, 6);
    CHECK_EQ(h.u.ret_unlink.status, 0);

    // A request the device does not know stalls.
    const uint8_t odd[8] = {0xc0, 0x55, 0, 0, 0, 0, 4, 0};
    submit_cmd(cmd, 7, x.devid, UB_DIR_IN, 0, 4, odd);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 1), 0);
    CHECK_EQ(h.u.ret_submit.status, -UB_LINUX_EPIPE);
    CHECK_EQ(h.u.ret_submit.actual_length, 0);

    // An endpoint that does not exist fails with -EPIPE (data still read).
    submit_cmd(cmd, 8, x.devid, UB_DIR_OUT, 5, 3, NULL);
    memcpy(cmd + 48, "abc", 3);
    CHECK_EQ(feed(&x, cmd, 51, bytewise), UB_OK);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 0), 0);
    CHECK_EQ(h.seqnum, 8);
    CHECK_EQ(h.u.ret_submit.status, -UB_LINUX_EPIPE);

    // SET_LINE_CODING then GET_LINE_CODING round trip through ep0.
    const uint8_t slc[8] = {0x21, 0x20, 0, 0, 0, 0, 7, 0};
    submit_cmd(cmd, 9, x.devid, UB_DIR_OUT, 0, 7, slc);
    const uint8_t lc[7] = {0x00, 0xc2, 0x01, 0x00, 0, 0, 8}; // 115200 8N1
    memcpy(cmd + 48, lc, 7);
    CHECK_EQ(feed(&x, cmd, 55, bytewise), UB_OK);
    const uint8_t glc[8] = {0xa1, 0x21, 0, 0, 0, 0, 7, 0};
    submit_cmd(cmd, 10, x.devid, UB_DIR_IN, 0, 7, glc);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 0), 0);
    CHECK_EQ(h.seqnum, 9);
    CHECK_EQ(h.u.ret_submit.actual_length, 7);
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 1), 0);
    CHECK_EQ(h.seqnum, 10);
    CHECK(dl == 7 && memcmp(data, lc, 7) == 0);

    // Leave URBs pending (interrupt IN, bulk IN) and free: the backend
    // completes them on close and nothing leaks (ASan checks).
    submit_cmd(cmd, 11, x.devid, UB_DIR_IN, 1, 8, NULL);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    submit_cmd(cmd, 12, x.devid, UB_DIR_IN, 2, 64, NULL);
    CHECK_EQ(feed(&x, cmd, 48, bytewise), UB_OK);
    // And a partial command in the parser.
    submit_cmd(cmd, 13, x.devid, UB_DIR_OUT, 2, 10, NULL);
    CHECK_EQ(feed(&x, cmd, 52, bytewise), UB_OK);
    CHECK_EQ(ub_session_pending(x.s), 2);
    ub_session_stats_t st;
    ub_session_get_stats(x.s, &st);
    CHECK_EQ(st.submits, 10);
    CHECK_EQ(st.unlinks, 2);
    sess_close(&x);
}

static void test_session_whole(void) { session_flow(0); }
static void test_session_bytewise(void) { session_flow(1); }

// An isochronous URB for an endpoint not in the current setting (it can race
// with SET_INTERFACE): its packet descriptors are read all the same, so the
// stream stays in step, and the reply carries them back failed.
static void iso_unknown_ep(int bytewise)
{
    sess_t x;
    sess_open(&x);
    uint8_t cmd[256];
    ub_urb_header_t h;
    // OUT, endpoint 5 (the fake device has none), 2 packets of 2 bytes.
    submit_cmd(cmd, 1, x.devid, UB_DIR_OUT, 5, 4, NULL);
    ub_urb_header_decode(cmd, 48, &h);
    h.u.submit.number_of_packets = 2;
    h.u.submit.transfer_flags = UB_URB_ISO_ASAP;
    ub_urb_header_encode(cmd, 48, &h);
    memcpy(cmd + 48, "abcd", 4);
    ub_iso_desc_t d0 = {.offset = 0, .length = 2}, d1 = {.offset = 2, .length = 2};
    ub_iso_desc_encode(cmd + 52, 16, &d0);
    ub_iso_desc_encode(cmd + 68, 16, &d1);
    // Then an ordinary GET_DESCRIPTOR, which must still parse.
    const uint8_t gd[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
    submit_cmd(cmd + 84, 2, x.devid, UB_DIR_IN, 0, 18, gd);
    CHECK_EQ(feed(&x, cmd, 132, bytewise), UB_OK);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    // RET_SUBMIT for the iso URB: header and two descriptors (OUT: no data).
    CHECK(x.sink.len >= 48 + 32);
    CHECK_EQ(ub_urb_header_decode(x.sink.buf, x.sink.len, &h), 48);
    CHECK_EQ(h.seqnum, 1);
    CHECK_EQ(h.u.ret_submit.status, -UB_LINUX_EPIPE);
    CHECK_EQ(h.u.ret_submit.number_of_packets, 2);
    CHECK_EQ(h.u.ret_submit.error_count, 2);
    ub_iso_desc_t r1;
    CHECK_EQ(ub_iso_desc_decode(x.sink.buf + 64, 16, &r1), 16);
    CHECK_EQ(r1.offset, 2);
    CHECK_EQ(r1.actual_length, 0);
    CHECK_EQ(r1.status, -UB_LINUX_EPIPE);
    memmove(x.sink.buf, x.sink.buf + 80, x.sink.len - 80);
    x.sink.len -= 80;
    uint8_t data[64];
    size_t dl;
    CHECK_EQ(pop_reply(&x.sink, &h, data, sizeof(data), &dl, 1), 0);
    CHECK_EQ(h.seqnum, 2);
    CHECK_EQ(dl, 18);
    CHECK_EQ(x.sink.len, 0);
    sess_close(&x);
}

// The bulk rate control while audio streams: fast back off, slow recovery,
// bounded by min and max.
static void test_throttle(void)
{
    ub_throttle_t t;
    ub_throttle_signals_t clean = {0}, late1 = {.late = 1}, late2 = {.late = 2}, late3 = {.late = 3},
                          empty = {.empty = 5}, waits = {.net_waits = 20}, drop = {.net_drops = 1};
    ub_throttle_init(&t, 1000000, 64 * 1024, 4000000);
    CHECK_EQ(t.rate, 1000000);
    CHECK_EQ(ub_throttle_step(&t, &late3), 500000);
    CHECK_EQ(ub_throttle_step(&t, &late2), 375000);
    CHECK_EQ(ub_throttle_step(&t, &empty), 281250);
    CHECK_EQ(ub_throttle_step(&t, &waits), 210937);
    CHECK_EQ(ub_throttle_step(&t, &drop), 105468);
    // One late packet in 100 ms (1%) is tolerated: it still grows.
    CHECK_EQ(ub_throttle_step(&t, &late1), 105468 + 5273);
    // Floor: never below min.
    for (int i = 0; i < 20; i++) {
        ub_throttle_step(&t, &late3);
    }
    CHECK_EQ(t.rate, 64 * 1024);
    // Clean: plus 5%, at least 4096 a step.
    CHECK_EQ(ub_throttle_step(&t, &clean), 64 * 1024 + 4096);
    ub_throttle_init(&t, 1000000, 64 * 1024, 4000000);
    CHECK_EQ(ub_throttle_step(&t, &clean), 1050000);
    // Ceiling: never above max; clean for long reaches it.
    for (int i = 0; i < 200; i++) {
        ub_throttle_step(&t, &clean);
    }
    CHECK_EQ(t.rate, 4000000);
    // A start outside the bounds is clamped.
    ub_throttle_init(&t, 10, 64 * 1024, 4000000);
    CHECK_EQ(t.rate, 64 * 1024);
    // Four empties or 19 waits in 100 ms are not yet a reason.
    ub_throttle_signals_t empty2 = {.empty = 4, .net_waits = 19};
    ub_throttle_init(&t, 1000000, 64 * 1024, 4000000);
    CHECK_EQ(ub_throttle_step(&t, &empty2), 1050000);
}

static void test_session_iso_unknown_ep(void)
{
    iso_unknown_ep(0);
    iso_unknown_ep(1);
}

static void test_session_malformed(void)
{
    uint8_t cmd[64];
    struct {
        const char *what;
        uint32_t devid_delta, dir, ep;
        int32_t len;
        uint32_t command;
        int want;
    } cases[] = {
        {"wrong devid", 1, UB_DIR_IN, 0, 8, UB_CMD_SUBMIT, UB_ERR_PROTO},
        {"ep 16", 0, UB_DIR_IN, 16, 8, UB_CMD_SUBMIT, UB_ERR_PROTO},
        {"direction 2", 0, 2, 1, 8, UB_CMD_SUBMIT, UB_ERR_PROTO},
        {"negative length", 0, UB_DIR_IN, 2, -1, UB_CMD_SUBMIT, UB_ERR_RANGE},
        {"huge length", 0, UB_DIR_OUT, 2, UB_MAX_TRANSFER + 1, UB_CMD_SUBMIT, UB_ERR_RANGE},
        {"RET_SUBMIT from the client", 0, UB_DIR_IN, 0, 0, UB_RET_SUBMIT, UB_ERR_PROTO},
        {"unknown command", 0, UB_DIR_IN, 0, 0, 9, UB_ERR_PROTO},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sess_t x;
        sess_open(&x);
        submit_cmd(cmd, 1, x.devid + cases[i].devid_delta, cases[i].dir, cases[i].ep, cases[i].len, NULL);
        ub_put32(cmd, cases[i].command);
        int r = ub_session_feed(x.s, cmd, 48);
        if (r != cases[i].want) {
            fprintf(stderr, "  case %s: got %d want %d\n", cases[i].what, r, cases[i].want);
        }
        CHECK_EQ(r, cases[i].want);
        CHECK_EQ(x.sink.len, 0);
        sess_close(&x);
    }
    // A session that was never opened refuses everything.
    ub_backend_t *b = ub_fake_cdc_new();
    sink_t sink = {0};
    ub_session_t *s = ub_session_new(b, sink_write, &sink, notify, NULL);
    submit_cmd(cmd, 1, 0x10002, UB_DIR_IN, 0, 8, NULL);
    CHECK_EQ(ub_session_feed(s, cmd, 48), UB_ERR_PROTO);
    ub_session_free(s);
    free(b);
    // A write failure is reported by flush.
    sess_t x;
    sess_open(&x);
    const uint8_t gd[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
    submit_cmd(cmd, 1, x.devid, UB_DIR_IN, 0, 18, gd);
    CHECK_EQ(ub_session_feed(x.s, cmd, 48), UB_OK);
    x.sink.fail = 1;
    CHECK_EQ(ub_session_flush(x.s), UB_ERR_IO);
    sess_close(&x);
}

static void test_session_limits(void)
{
    sess_t x;
    sess_open(&x);
    uint8_t cmd[48];
    // More pending URBs than allowed: the extra ones fail with -ENOMEM.
    for (int i = 0; i < UB_SESSION_MAX_PENDING + 3; i++) {
        submit_cmd(cmd, (uint32_t)(100 + i), x.devid, UB_DIR_IN, 2, 64, NULL);
        CHECK_EQ(ub_session_feed(x.s, cmd, 48), UB_OK);
    }
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    int enomem = 0;
    ub_urb_header_t h;
    uint8_t data[64];
    size_t dl;
    while (pop_reply(&x.sink, &h, data, sizeof(data), &dl, 1) == 0) {
        if (h.u.ret_submit.status == -UB_LINUX_ENOMEM) {
            enomem++;
        }
    }
    CHECK_EQ(enomem, 3);
    CHECK_EQ(ub_session_pending(x.s), UB_SESSION_MAX_PENDING);
    sess_close(&x);
}

// Counts writes, to check a flush sends its replies together.
static int writes;
static int counting_write(void *io, const uint8_t *p, size_t n)
{
    writes++;
    return sink_write(io, p, n);
}

// The fake device holds bulk OUT data it has no room for (as a device NAKs)
// instead of dropping it, and a flush answers everything in one write.
static void test_session_flow_control(void)
{
    sess_t x;
    memset(&x, 0, sizeof(x));
    x.b = ub_fake_cdc_new();
    x.s = ub_session_new(x.b, counting_write, &x.sink, notify, NULL);
    ub_devinfo_t info;
    void *h = NULL;
    CHECK_EQ(x.b->ops->open(x.b, "1-1", &info, ub_session_complete, x.s, &h), UB_ST_OK);
    x.devid = ub_devid(&info.dev);
    ub_session_opened(x.s, x.devid, h);

    enum { TOTAL = 20000 };
    static uint8_t cmd[48 + TOTAL];
    submit_cmd(cmd, 1, x.devid, UB_DIR_OUT, 2, TOTAL, NULL);
    for (int i = 0; i < TOTAL; i++) {
        cmd[48 + i] = (uint8_t)(i * 7 + 3);
    }
    CHECK_EQ(ub_session_feed(x.s, cmd, sizeof(cmd)), UB_OK);
    CHECK_EQ(ub_session_flush(x.s), UB_OK);
    CHECK_EQ(x.sink.len, 0); // more than the ring holds: not complete yet
    CHECK_EQ(ub_session_pending(x.s), 1);

    // Read it all back through 64 byte IN URBs, 40 at a time.
    uint8_t back[TOTAL];
    size_t got = 0;
    int out_done = 0;
    uint32_t seq = 2;
    while (got < TOTAL) {
        for (int i = 0; i < 40; i++) {
            submit_cmd(cmd, seq++, x.devid, UB_DIR_IN, 2, 64, NULL);
            CHECK_EQ(ub_session_feed(x.s, cmd, 48), UB_OK);
        }
        writes = 0;
        CHECK_EQ(ub_session_flush(x.s), UB_OK);
        CHECK_EQ(writes, 1);
        ub_urb_header_t h;
        uint8_t data[64];
        size_t dl;
        while (x.sink.len >= 48) {
            ub_urb_header_decode(x.sink.buf, x.sink.len, &h);
            if (pop_reply(&x.sink, &h, data, sizeof(data), &dl, h.seqnum != 1) != 0) {
                CHECK(0);
                break;
            }
            if (h.seqnum == 1) {
                CHECK_EQ(h.u.ret_submit.actual_length, TOTAL);
                out_done = 1;
            } else if (dl > 0 && got + dl <= TOTAL) {
                memcpy(back + got, data, dl);
                got += dl;
            }
        }
        if (seq > 2000) {
            break;
        }
    }
    CHECK_EQ(got, TOTAL);
    CHECK(out_done);
    CHECK(memcmp(back, cmd + 48, TOTAL) == 0);
    sess_close(&x);
}

static void test_session_unplug(void)
{
    sess_t x;
    sess_open(&x);
    uint8_t cmd[48];
    submit_cmd(cmd, 1, x.devid, UB_DIR_IN, 2, 64, NULL);
    CHECK_EQ(ub_session_feed(x.s, cmd, 48), UB_OK);
    CHECK(!ub_session_device_gone(x.s));
    int before = notified;
    ub_fake_cdc_set_present(x.b, 0);
    CHECK(notified > before);
    CHECK(ub_session_device_gone(x.s));
    sess_close(&x);
}

static void test_fake_backend(void)
{
    ub_backend_t *b = ub_fake_cdc_new();
    ub_devinfo_t d[2], info;
    void *h = NULL, *h2 = NULL;
    CHECK_EQ(b->ops->list(b, d, 2), 1);
    CHECK_STR(d[0].dev.busid, "1-1");
    CHECK_STR(d[0].serial, "FAKE0001");
    CHECK_EQ(b->ops->open(b, "2-1", &info, NULL, NULL, &h), UB_ST_NODEV);
    CHECK_EQ(b->ops->open(b, "1-1", &info, ub_session_complete, NULL, &h), UB_ST_OK);
    CHECK_EQ(b->ops->open(b, "1-1", &info, ub_session_complete, NULL, &h2), UB_ST_DEV_BUSY);
    b->ops->close(b, h);
    ub_fake_cdc_set_present(b, 0);
    CHECK_EQ(b->ops->list(b, d, 2), 0);
    CHECK_EQ(b->ops->open(b, "1-1", &info, NULL, NULL, &h), UB_ST_NODEV);
    free(b);
}

// Several devices: each opened on its own, unplugging one ends only its
// session, and data never crosses between them.
static void test_fake_several(void)
{
    ub_backend_t *b = ub_fake_cdc_new_n(3);
    ub_devinfo_t d[4];
    CHECK_EQ(b->ops->list(b, d, 4), 3);
    CHECK_STR(d[2].dev.busid, "1-3");
    CHECK_STR(d[2].serial, "FAKE0003");
    CHECK(ub_devid(&d[0].dev) != ub_devid(&d[1].dev));
    sink_t sk[2] = {0};
    ub_session_t *s[2];
    uint32_t devid[2];
    for (int i = 0; i < 2; i++) {
        s[i] = ub_session_new(b, sink_write, &sk[i], notify, NULL);
        ub_devinfo_t info;
        void *h = NULL;
        CHECK_EQ(b->ops->open(b, i ? "1-2" : "1-1", &info, ub_session_complete, s[i], &h), UB_ST_OK);
        devid[i] = ub_devid(&info.dev);
        ub_session_opened(s[i], devid[i], h);
    }
    // "one" into device 1, "two" into device 2; each reads its own back.
    uint8_t cmd[64];
    for (int i = 0; i < 2; i++) {
        submit_cmd(cmd, 10, devid[i], UB_DIR_OUT, 2, 3, NULL);
        memcpy(cmd + 48, i ? "two" : "one", 3);
        CHECK_EQ(ub_session_feed(s[i], cmd, 51), UB_OK);
        submit_cmd(cmd, 11, devid[i], UB_DIR_IN, 2, 64, NULL);
        CHECK_EQ(ub_session_feed(s[i], cmd, 48), UB_OK);
        CHECK_EQ(ub_session_flush(s[i]), UB_OK);
        ub_urb_header_t hd;
        uint8_t data[64];
        size_t dl;
        CHECK_EQ(pop_reply(&sk[i], &hd, data, sizeof(data), &dl, 0), 0);
        CHECK_EQ(pop_reply(&sk[i], &hd, data, sizeof(data), &dl, 1), 0);
        CHECK(dl == 3 && memcmp(data, i ? "two" : "one", 3) == 0);
    }
    // A command with the other device's devid is a protocol error.
    submit_cmd(cmd, 12, devid[1], UB_DIR_IN, 2, 64, NULL);
    CHECK_EQ(ub_session_feed(s[0], cmd, 48), UB_ERR_PROTO);
    // Unplug device 2: only its session sees it.
    ub_fake_cdc_set_present_i(b, 1, 0);
    CHECK(ub_session_device_gone(s[1]));
    CHECK(!ub_session_device_gone(s[0]));
    CHECK_EQ(b->ops->list(b, d, 4), 2);
    for (int i = 0; i < 2; i++) {
        ub_session_free(s[i]);
        free(sk[i].buf);
    }
    free(b);
}

// ---- JSON and wire lines ----

static void test_hello_parse(void)
{
    ub_hello_t h;
    const char *l = "{\"v\":1,\"op\":\"list\"}";
    CHECK_EQ(ub_hello_parse(l, strlen(l), &h), 0);
    CHECK_EQ(h.v, 1);
    CHECK_STR(h.op, "list");
    // Go escapes <, > and &; unknown fields are ignored; white space allowed.
    l = " {\"v\" : 1, \"extra\": {\"a\":[1,2,{\"b\":null}]}, \"op\":\"pair\",\"name\":\"a\\u003cb\",\"proof\":\"ab\"} ";
    CHECK_EQ(ub_hello_parse(l, strlen(l), &h), 0);
    CHECK_STR(h.name, "a<b");
    CHECK_STR(h.proof, "ab");
    // Our own hello line is byte for byte what Go writes.
    char out[256];
    int n = ub_hello_encode(out, sizeof(out), "pair", "esp-a<b>&c", "ab");
    CHECK(n > 0);
    const char *want = t_vector(vectors, "HELLO", 0);
    CHECK(want != NULL);
    if (want) {
        char w[512];
        snprintf(w, sizeof(w), "%s\n", want);
        CHECK_STR(out, w);
    }
    n = ub_hello_encode(out, sizeof(out), "offer", NULL, NULL);
    CHECK_STR(out, "{\"v\":1,\"op\":\"offer\",\"role\":\"shares\"}\n");
    CHECK_EQ(n, (int)strlen(out));
    CHECK_EQ(ub_hello_encode(out, 10, "offer", NULL, NULL), -1);

    const char *bad[] = {
        "",
        "{",
        "{\"v\":1,\"op\":\"list\"",
        "{\"v\":1,\"op\":\"list\"}x",
        "{\"v\":1,,\"op\":\"list\"}",
        "{\"v\":01}",
        "{\"v\":1.5}",
        "{\"v\":\"1\"}",
        "{\"op\":\"li\nst\"}",
        "{\"op\":\"\\x\"}",
        "{\"op\":\"\\u12\"}",
        "[1]",
        "{\"op\":tru}",
        "{\"op\":\"averyveryverylongopname\"}",
        "{\"name\":\"0123456789012345678901234567890123456789012345678901234567890123456789\"}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        int r = ub_hello_parse(bad[i], strlen(bad[i]), &h);
        if (r == 0) {
            fprintf(stderr, "  accepted bad line %zu: %s\n", i, bad[i]);
        }
        CHECK_EQ(r, -1);
    }
    // Deep nesting is refused, not recursed into without bound.
    char deep[400];
    int o = sprintf(deep, "{\"x\":");
    for (int i = 0; i < 100; i++) {
        deep[o++] = '[';
    }
    for (int i = 0; i < 100; i++) {
        deep[o++] = ']';
    }
    deep[o++] = '}';
    CHECK_EQ(ub_hello_parse(deep, (size_t)o, &h), -1);
    // Embedded NUL in the buffer is not a terminator for the parser.
    const char nul[] = "{\"v\":1}\0garbage";
    CHECK_EQ(ub_hello_parse(nul, sizeof(nul) - 1, &h), -1);
}

static void test_reply_lines(void)
{
    ub_reply_t r;
    const char *l = "{\"ok\":true,\"name\":\"home\",\"proof\":\"d922907e22cf35310a9ae29509a80b0956213f25e683606fba8b2d049ec1bf4f\"}";
    CHECK_EQ(ub_reply_parse(l, strlen(l), &r), 0);
    CHECK(r.ok);
    CHECK_STR(r.name, "home");
    CHECK_EQ(strlen(r.proof), 64);
    l = "{\"ok\":false,\"err\":\"pairing code does not match\",\"name\":\"home\"}";
    CHECK_EQ(ub_reply_parse(l, strlen(l), &r), 0);
    CHECK(!r.ok);
    CHECK_STR(r.err, "pairing code does not match");
    // The Go list reply (with devices) parses; devices are skipped.
    const char *want = t_vector(vectors, "LIST1", 0);
    CHECK(want != NULL);
    if (want) {
        CHECK_EQ(ub_reply_parse(want, strlen(want), &r), 0);
        CHECK(r.ok);
    }
    l = "{\"ok\":1}";
    CHECK_EQ(ub_reply_parse(l, strlen(l), &r), -1);

    // Our replies match Go's encoding byte for byte.
    char out[2048], w[2048];
    ub_devinfo_t d;
    memset(&d, 0, sizeof(d));
    fake_dev(&d.dev);
    strcpy(d.manufacturer, "usb-bridge");
    strcpy(d.product, "Fake CDC serial");
    strcpy(d.serial, "FAKE0001");
    ub_wire_device_t e = {.info = &d, .in_use = 1, .in_use_by = "you"};
    CHECK(ub_reply_list_encode(out, sizeof(out), "espfake", &e, 1) > 0);
    if (want) {
        snprintf(w, sizeof(w), "%s\n", want);
        CHECK_STR(out, w);
    }
    // A device the peer may choose a mode for says so; others say nothing.
    CHECK(strstr(out, "\"modes\"") == NULL);
    ub_wire_device_t choice = {.info = &d, .mode = "serial", .can_serial = 1};
    CHECK(ub_reply_list_encode(out, sizeof(out), "espfake", &choice, 1) > 0);
    CHECK(strstr(out, "\"mode\":\"serial\",\"modes\":[\"usbip\",\"serial\"]}]}\n") != NULL);
    ub_wire_device_t gone = {.share_key = "1209:0001:FAKE0001"};
    CHECK(ub_reply_list_encode(out, sizeof(out), "espfake", &gone, 1) > 0);
    want = t_vector(vectors, "LIST2", 0);
    CHECK(want != NULL);
    if (want) {
        snprintf(w, sizeof(w), "%s\n", want);
        CHECK_STR(out, w);
    }
    CHECK(ub_reply_encode(out, sizeof(out), 0, "this node no longer offers devices to you", "espfake") > 0);
    want = t_vector(vectors, "ERR", 0);
    CHECK(want != NULL);
    if (want) {
        snprintf(w, sizeof(w), "%s\n", want);
        CHECK_STR(out, w);
    }
    // Keys: a twin without a serial number carries its bus id; one with a
    // serial number never does.
    char k[128];
    ub_device_key(&d, k, sizeof(k));
    CHECK_STR(k, "1209:0001:FAKE0001");
    d.twin = 1;
    ub_device_key(&d, k, sizeof(k));
    CHECK_STR(k, "1209:0001:FAKE0001");
    d.serial[0] = 0;
    strcpy(d.dev.busid, "1-1.3");
    ub_device_key(&d, k, sizeof(k));
    CHECK_STR(k, "1209:0001@1-1.3");
    ub_device_base_key(&d, k, sizeof(k));
    CHECK_STR(k, "1209:0001");
    d.twin = 0;
    strcpy(d.serial, "FAKE0001");
    CHECK(ub_reply_list_encode(out, 50, "espfake", &e, 1) == -1);
    CHECK(ub_reply_encode(out, sizeof(out), 1, NULL, "espfake") > 0);
    CHECK_STR(out, "{\"ok\":true,\"name\":\"espfake\"}\n");
}

static void test_names(void)
{
    CHECK(ub_valid_name("home"));
    CHECK(ub_valid_name("a"));
    CHECK(ub_valid_name("esp32-s3.lab_1"));
    CHECK(!ub_valid_name(""));
    CHECK(!ub_valid_name("-x"));
    CHECK(!ub_valid_name(".x"));
    CHECK(!ub_valid_name("a b"));
    CHECK(!ub_valid_name("a\n"));
    char n63[64], n64[65];
    memset(n63, 'a', 63);
    n63[63] = 0;
    memset(n64, 'a', 64);
    n64[64] = 0;
    CHECK(ub_valid_name(n63));
    CHECK(!ub_valid_name(n64));
    ub_usb_device_t d;
    fake_dev(&d);
    CHECK_STR(ub_class_text(&d), "comms");
    d.dev_class = 0;
    d.interfaces[0].cls = 0xff;
    CHECK_STR(ub_class_text(&d), "vendor");
    d.num_interfaces = 0;
    CHECK_STR(ub_class_text(&d), "");
}

int main(int argc, char **argv)
{
    vectors = argc > 1 ? argv[1] : "go_vectors.txt";
    RUN(test_op_header);
    RUN(test_device_record);
    RUN(test_devlist_against_go);
    RUN(test_import_against_go);
    RUN(test_urb_headers);
    RUN(test_session_whole);
    RUN(test_session_bytewise);
    RUN(test_session_iso_unknown_ep);
    RUN(test_throttle);
    RUN(test_session_malformed);
    RUN(test_session_limits);
    RUN(test_session_flow_control);
    RUN(test_session_unplug);
    RUN(test_fake_backend);
    RUN(test_fake_several);
    RUN(test_hello_parse);
    RUN(test_reply_lines);
    RUN(test_names);
    return t_summary("test_ubproto");
}
