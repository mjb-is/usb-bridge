// USB/IP server session: see ub_session.h and PROTOCOL.md section 6.2.
#include "ub_session.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "ub_log.h"

enum { ST_HDR, ST_DATA, ST_ISO };

struct ub_session {
    ub_backend_t *backend;
    void *h; // the backend's handle for the open device
    uint32_t devid;
    int opened;
    ub_write_fn write;
    void *io;
    ub_notify_fn notify;
    void *notify_arg;

    // Parser state.
    int state;
    uint8_t hdr[UB_URB_HEADER_SIZE];
    size_t hdr_fill;
    ub_urb_t *cur;      // URB being received
    size_t data_fill;   // bytes of cur->buf received
    int32_t iso_fill;   // iso descriptors of cur received
    uint8_t iso_buf[UB_ISO_DESC_SIZE];
    size_t iso_buf_fill;

    // URBs submitted and not yet answered, session thread only.
    ub_urb_t *pending;
    int npending;
    int niso; // of them isochronous

    // Completed URBs waiting for flush, newest first.
    pthread_mutex_t lock;
    ub_urb_t *done;
    int gone; // the device was unplugged

    // Replies gathered for one write: on Wi-Fi every TLS record and TCP
    // segment costs a frame and often a round trip, so a flush sends all
    // its replies in one write.
    uint8_t *out;
    size_t out_len, out_cap;

    ub_session_stats_t stats;
};

ub_session_t *ub_session_new(ub_backend_t *b, ub_write_fn write, void *io, ub_notify_fn notify, void *notify_arg)
{
    ub_session_t *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    s->backend = b;
    s->write = write;
    s->io = io;
    s->notify = notify;
    s->notify_arg = notify_arg;
    pthread_mutex_init(&s->lock, NULL);
    return s;
}

void ub_session_opened(ub_session_t *s, uint32_t devid, void *h)
{
    s->devid = devid;
    s->h = h;
    s->opened = 1;
}

static void urb_free(ub_urb_t *u)
{
    if (u == NULL) {
        return;
    }
    free(u->buf);
    free(u->iso);
    free(u);
}

void ub_session_complete(void *session, ub_urb_t *urb)
{
    ub_session_t *s = session;
    pthread_mutex_lock(&s->lock);
    if (urb == NULL) {
        s->gone = 1;
    } else {
        urb->completed = 1;
        urb->done_next = s->done;
        s->done = urb;
    }
    pthread_mutex_unlock(&s->lock);
    if (s->notify) {
        s->notify(s->notify_arg);
    }
}

static void pending_remove(ub_session_t *s, ub_urb_t *u)
{
    for (ub_urb_t **pp = &s->pending; *pp; pp = &(*pp)->next) {
        if (*pp == u) {
            *pp = u->next;
            s->npending--;
            s->niso -= u->num_iso > 0;
            return;
        }
    }
}

// Sends what is gathered in out. UB_OK or UB_ERR_IO.
static int out_send(ub_session_t *s)
{
    if (s->out_len == 0) {
        return UB_OK;
    }
    int r = s->write(s->io, s->out, s->out_len) < 0 ? UB_ERR_IO : UB_OK;
    s->out_len = 0;
    return r;
}

// Makes room for n more bytes in out and returns where they go, or NULL.
static uint8_t *out_reserve(ub_session_t *s, size_t n)
{
    // Past this, send what is there first rather than grow without bound.
    if (s->out_len > 0 && s->out_len + n > UB_SESSION_OUT_BATCH) {
        if (out_send(s) != UB_OK) {
            return NULL;
        }
    }
    if (s->out_len + n > s->out_cap) {
        size_t cap = s->out_cap ? s->out_cap : 4096;
        while (cap < s->out_len + n) {
            cap *= 2;
        }
        uint8_t *p = ub_list_realloc(s->out, cap); // PSRAM when there is some
        if (p == NULL) {
            return NULL;
        }
        s->out = p;
        s->out_cap = cap;
    }
    uint8_t *p = s->out + s->out_len;
    s->out_len += n;
    return p;
}

static int send_ret_unlink(ub_session_t *s, uint32_t seqnum, int32_t status)
{
    ub_urb_header_t h = {.command = UB_RET_UNLINK, .seqnum = seqnum};
    h.u.ret_unlink.status = status;
    uint8_t *b = out_reserve(s, UB_URB_HEADER_SIZE);
    if (b == NULL) {
        return UB_ERR_IO;
    }
    ub_urb_header_encode(b, UB_URB_HEADER_SIZE, &h);
    s->stats.ret_unlinks++;
    return UB_OK;
}

static int send_ret_submit(ub_session_t *s, ub_urb_t *u)
{
    // Packet descriptors go back whenever they came (also for an iso URB
    // failed here because its endpoint is not in the current setting).
    int iso = u->num_iso > 0;
    int32_t actual = u->actual_length;
    if (actual < 0) {
        actual = 0;
    }
    if (actual > u->length) {
        actual = u->length;
    }
    size_t data = 0;
    if (u->dir == UB_DIR_IN) {
        if (iso) {
            for (int i = 0; i < u->num_iso; i++) {
                // check_iso keeps offset + length inside the buffer.
                if (u->iso[i].actual_length > u->iso[i].length) {
                    u->iso[i].actual_length = u->iso[i].length;
                }
                data += u->iso[i].actual_length;
            }
        } else {
            data = (size_t)actual;
        }
    }
    size_t n = UB_URB_HEADER_SIZE + data + (iso ? (size_t)u->num_iso * UB_ISO_DESC_SIZE : 0);
    uint8_t *b = out_reserve(s, n);
    if (b == NULL) {
        return UB_ERR_IO;
    }
    ub_urb_header_t h = {.command = UB_RET_SUBMIT, .seqnum = u->seqnum};
    h.u.ret_submit.status = u->status;
    h.u.ret_submit.actual_length = iso ? (int32_t)data : actual;
    h.u.ret_submit.start_frame = u->start_frame;
    h.u.ret_submit.number_of_packets = iso ? u->num_iso : 0;
    h.u.ret_submit.error_count = u->error_count;
    if (iso && u->dir == UB_DIR_OUT) {
        h.u.ret_submit.actual_length = actual;
    }
    ub_urb_header_encode(b, n, &h);
    size_t o = UB_URB_HEADER_SIZE;
    if (u->dir == UB_DIR_IN) {
        if (iso) {
            // Packed: each packet's received bytes back to back.
            for (int i = 0; i < u->num_iso; i++) {
                memcpy(b + o, u->buf + u->iso[i].offset, u->iso[i].actual_length);
                o += u->iso[i].actual_length;
            }
        } else if (data > 0) {
            memcpy(b + o, u->buf, data);
            o += data;
        }
    }
    if (iso) {
        for (int i = 0; i < u->num_iso; i++) {
            ub_iso_desc_encode(b + o, n - o, &u->iso[i]);
            o += UB_ISO_DESC_SIZE;
        }
    }
    s->stats.ret_submits++;
    return UB_OK;
}

// Moves the replies of completed URBs into out.
static int drain_done(ub_session_t *s)
{
    pthread_mutex_lock(&s->lock);
    ub_urb_t *list = s->done;
    s->done = NULL;
    pthread_mutex_unlock(&s->lock);
    // Reverse to completion order.
    ub_urb_t *fifo = NULL;
    while (list) {
        ub_urb_t *n = list->done_next;
        list->done_next = fifo;
        fifo = list;
        list = n;
    }
    int rc = UB_OK;
    while (fifo) {
        ub_urb_t *u = fifo;
        fifo = u->done_next;
        pending_remove(s, u);
        UB_LOGD("urb %u: done status %d actual %d%s", (unsigned)u->seqnum, (int)u->status, (int)u->actual_length,
                u->unlinking ? " (unlinked)" : "");
        if (rc == UB_OK) {
            if (u->unlinking) {
                // The Linux stub answers an unlinked URB with RET_UNLINK only,
                // carrying the URB's final status.
                rc = send_ret_unlink(s, u->unlink_seqnum, u->status);
            } else {
                rc = send_ret_submit(s, u);
            }
        }
        urb_free(u);
    }
    return rc;
}

int ub_session_flush(ub_session_t *s)
{
    int rc = drain_done(s);
    int w = out_send(s);
    return rc != UB_OK ? rc : w;
}

int ub_session_pending(ub_session_t *s) { return s->npending; }

int ub_session_iso_pending(ub_session_t *s) { return s->niso; }

int ub_session_device_gone(ub_session_t *s)
{
    pthread_mutex_lock(&s->lock);
    int g = s->gone;
    pthread_mutex_unlock(&s->lock);
    return g;
}

// Fails a URB without the backend: it goes through the done list so replies
// keep their order.
static void fail_urb(ub_session_t *s, ub_urb_t *u, int32_t status)
{
    u->status = status;
    u->actual_length = 0;
    for (int i = 0; i < u->num_iso; i++) {
        u->iso[i].actual_length = 0;
        u->iso[i].status = status;
    }
    u->error_count = u->num_iso;
    ub_session_complete(s, u);
}

static void dispatch_submit(ub_session_t *s, ub_urb_t *u)
{
    s->stats.submits++;
    if (u->ep == 0) {
        UB_LOGD("urb %u: ep0 %s len %d setup %02x %02x %02x%02x %02x%02x %02x%02x", (unsigned)u->seqnum,
                u->dir ? "in" : "out", (int)u->length, u->setup[0], u->setup[1], u->setup[3], u->setup[2],
                u->setup[5], u->setup[4], u->setup[7], u->setup[6]);
    } else {
        UB_LOGD("urb %u: ep%u %s len %d", (unsigned)u->seqnum, u->ep, u->dir ? "in" : "out", (int)u->length);
    }
    u->next = s->pending;
    s->pending = u;
    s->npending++;
    s->niso += u->num_iso > 0;
    if (s->npending > UB_SESSION_MAX_PENDING) {
        fail_urb(s, u, -UB_LINUX_ENOMEM);
        return;
    }
    if ((int8_t)u->type < 0) {
        // No such endpoint in the current configuration.
        fail_urb(s, u, -UB_LINUX_EPIPE);
        return;
    }
    int r = s->backend->ops->submit(s->backend, s->h, u);
    if (r != 0) {
        fail_urb(s, u, r < 0 ? r : -UB_LINUX_EINVAL);
    }
}

static int handle_unlink(ub_session_t *s, const ub_urb_header_t *h)
{
    s->stats.unlinks++;
    // Replies for URBs that already completed go first, as in the Linux stub.
    int rc = ub_session_flush(s);
    if (rc != UB_OK) {
        return rc;
    }
    ub_urb_t *target = NULL;
    for (ub_urb_t *u = s->pending; u; u = u->next) {
        if (u->seqnum == h->u.unlink.seqnum) {
            target = u;
            break;
        }
    }
    int cancel = 0;
    pthread_mutex_lock(&s->lock);
    if (target && !target->completed && !target->unlinking) {
        target->unlinking = 1;
        target->unlink_seqnum = h->seqnum;
        cancel = 1;
    }
    pthread_mutex_unlock(&s->lock);
    if (cancel) {
        s->backend->ops->unlink(s->backend, s->h, target);
        return UB_OK;
    }
    // Not pending (already given back, or completed just now): flush its
    // RET_SUBMIT first, then report that there was nothing to unlink.
    rc = drain_done(s);
    if (rc == UB_OK) {
        rc = send_ret_unlink(s, h->seqnum, 0);
    }
    int w = out_send(s);
    return rc != UB_OK ? rc : w;
}

// Checks a decoded header and starts receiving its payload.
static int begin_command(ub_session_t *s)
{
    ub_urb_header_t h;
    if (ub_urb_header_decode(s->hdr, sizeof(s->hdr), &h) < 0) {
        return UB_ERR_PROTO;
    }
    if (!s->opened || h.devid != s->devid) {
        return UB_ERR_PROTO;
    }
    if (h.command == UB_CMD_UNLINK) {
        return handle_unlink(s, &h);
    }
    if (h.command != UB_CMD_SUBMIT) {
        return UB_ERR_PROTO;
    }
    if (h.ep > 15 || h.direction > 1) {
        return UB_ERR_PROTO;
    }
    int32_t len = h.u.submit.transfer_buffer_length;
    if (len < 0 || len > UB_MAX_TRANSFER) {
        return UB_ERR_RANGE;
    }
    int type = h.ep == 0 ? UB_EP_CONTROL : s->backend->ops->ep_type(s->backend, s->h, (uint8_t)h.ep, (uint8_t)h.direction);
    int32_t np = 0;
    if (type == UB_EP_ISO) {
        np = h.u.submit.number_of_packets;
        if (np <= 0 || np > UB_MAX_ISO_PACKETS) {
            return UB_ERR_RANGE;
        }
    } else if (type < 0 && h.ep != 0 && h.u.submit.number_of_packets > 0 &&
               h.u.submit.number_of_packets <= UB_MAX_ISO_PACKETS) {
        // An isochronous URB for an endpoint not in the current alternate
        // setting (it races with SET_INTERFACE): its packet descriptors
        // follow on the wire all the same, so read them, then fail it.
        np = h.u.submit.number_of_packets;
    }
    // Isochronous URBs (audio) come many times a second and stay queued: in
    // PSRAM, whatever their size (on the P4 malloc keeps up to 16 KB in
    // internal RAM, which the network needs).
    void *(*alloc)(size_t, size_t) = np > 0 ? ub_list_calloc : calloc;
    ub_urb_t *u = alloc(1, sizeof(*u));
    if (u == NULL) {
        return UB_ERR_NOMEM;
    }
    u->seqnum = h.seqnum;
    u->ep = (uint8_t)h.ep;
    u->dir = (uint8_t)h.direction;
    u->type = (uint8_t)(type < 0 ? 0xff : type);
    u->transfer_flags = h.u.submit.transfer_flags;
    u->length = len;
    u->start_frame = h.u.submit.start_frame;
    u->interval = h.u.submit.interval;
    memcpy(u->setup, h.u.submit.setup, 8);
    if (len > 0) {
        u->buf = np > 0 ? ub_list_calloc(1, (size_t)len) : malloc((size_t)len);
        if (u->buf == NULL) {
            urb_free(u);
            return UB_ERR_NOMEM;
        }
    }
    if (np > 0) {
        u->iso = ub_list_calloc((size_t)np, sizeof(ub_iso_desc_t));
        if (u->iso == NULL) {
            urb_free(u);
            return UB_ERR_NOMEM;
        }
        u->num_iso = np;
    }
    s->cur = u;
    s->data_fill = 0;
    s->iso_fill = 0;
    s->iso_buf_fill = 0;
    if (u->dir == UB_DIR_OUT && len > 0) {
        s->state = ST_DATA;
    } else if (np > 0) {
        s->state = ST_ISO;
    } else {
        s->cur = NULL;
        s->state = ST_HDR;
        dispatch_submit(s, u);
    }
    return UB_OK;
}

// Checks iso descriptors lie inside the buffer.
static int check_iso(const ub_urb_t *u)
{
    for (int i = 0; i < u->num_iso; i++) {
        uint64_t end = (uint64_t)u->iso[i].offset + u->iso[i].length;
        if (end > (uint64_t)u->length) {
            return UB_ERR_RANGE;
        }
    }
    return UB_OK;
}

int ub_session_feed(ub_session_t *s, const uint8_t *data, size_t len)
{
    while (len > 0) {
        switch (s->state) {
        case ST_HDR: {
            size_t n = UB_URB_HEADER_SIZE - s->hdr_fill;
            if (n > len) {
                n = len;
            }
            memcpy(s->hdr + s->hdr_fill, data, n);
            s->hdr_fill += n;
            data += n;
            len -= n;
            if (s->hdr_fill == UB_URB_HEADER_SIZE) {
                s->hdr_fill = 0;
                int r = begin_command(s);
                if (r != UB_OK) {
                    s->stats.errors++;
                    return r;
                }
            }
            break;
        }
        case ST_DATA: {
            ub_urb_t *u = s->cur;
            size_t n = (size_t)u->length - s->data_fill;
            if (n > len) {
                n = len;
            }
            memcpy(u->buf + s->data_fill, data, n);
            s->data_fill += n;
            data += n;
            len -= n;
            if (s->data_fill == (size_t)u->length) {
                if (u->num_iso > 0) {
                    s->state = ST_ISO;
                } else {
                    s->cur = NULL;
                    s->state = ST_HDR;
                    dispatch_submit(s, u);
                }
            }
            break;
        }
        case ST_ISO: {
            ub_urb_t *u = s->cur;
            size_t n = UB_ISO_DESC_SIZE - s->iso_buf_fill;
            if (n > len) {
                n = len;
            }
            memcpy(s->iso_buf + s->iso_buf_fill, data, n);
            s->iso_buf_fill += n;
            data += n;
            len -= n;
            if (s->iso_buf_fill == UB_ISO_DESC_SIZE) {
                ub_iso_desc_decode(s->iso_buf, UB_ISO_DESC_SIZE, &u->iso[s->iso_fill]);
                s->iso_buf_fill = 0;
                if (++s->iso_fill == u->num_iso) {
                    s->cur = NULL;
                    s->state = ST_HDR;
                    if (check_iso(u) != UB_OK) {
                        urb_free(u);
                        s->stats.errors++;
                        return UB_ERR_RANGE;
                    }
                    dispatch_submit(s, u);
                }
            }
            break;
        }
        }
    }
    return UB_OK;
}

void ub_session_free(ub_session_t *s)
{
    if (s == NULL) {
        return;
    }
    if (s->opened) {
        // Returns once every accepted URB has been completed.
        s->backend->ops->close(s->backend, s->h);
    }
    urb_free(s->cur);
    // Every URB not yet answered is on the pending list (completed ones are
    // also on the done list, which only links the same URBs).
    ub_urb_t *u = s->pending;
    while (u) {
        ub_urb_t *n = u->next;
        urb_free(u);
        u = n;
    }
    free(s->out);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

void ub_session_get_stats(ub_session_t *s, ub_session_stats_t *out) { *out = s->stats; }
