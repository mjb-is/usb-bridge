// RFC 2217 server side. See ub_rfc2217.h.
#include "ub_rfc2217.h"

#include <string.h>

enum { S_DATA, S_IAC, S_OPT, S_SB, S_SB_IAC };

static const char SIGNATURE[] = "usb-bridge ESP32";

static int opt_index(uint8_t o)
{
    switch (o) {
    case UB_TN_BINARY: return 0;
    case UB_TN_SGA: return 1;
    case UB_TN_COMPORT: return 2;
    default: return -1;
    }
}

static void send3(ub_rfc_t *r, uint8_t a, uint8_t b)
{
    uint8_t m[3] = {UB_TN_IAC, a, b};
    r->ops.send(r->ops.arg, m, 3);
}

// IAC SB COM-PORT-OPTION code value... IAC SE, with 0xFF in the value doubled.
static void reply(ub_rfc_t *r, uint8_t code, const uint8_t *v, size_t n)
{
    uint8_t m[80];
    size_t o = 0;
    m[o++] = UB_TN_IAC;
    m[o++] = UB_TN_SB;
    m[o++] = UB_TN_COMPORT;
    m[o++] = code;
    for (size_t i = 0; i < n && o + 4 < sizeof(m); i++) {
        m[o++] = v[i];
        if (v[i] == UB_TN_IAC) {
            m[o++] = UB_TN_IAC;
        }
    }
    m[o++] = UB_TN_IAC;
    m[o++] = UB_TN_SE;
    r->ops.send(r->ops.arg, m, o);
}

static void reply1(ub_rfc_t *r, uint8_t code, int v)
{
    uint8_t b = (uint8_t)v;
    reply(r, code, &b, 1);
}

static void send_modem(ub_rfc_t *r, int force)
{
    int now = r->modem_now & 0xf0;
    int was = r->modem_sent < 0 ? now : r->modem_sent;
    int delta = 0;
    if ((now ^ was) & 0x10) {
        delta |= 0x01; // CTS
    }
    if ((now ^ was) & 0x20) {
        delta |= 0x02; // DSR
    }
    if ((was & 0x40) && !(now & 0x40)) {
        delta |= 0x04; // RI trailing edge
    }
    if ((now ^ was) & 0x80) {
        delta |= 0x08; // DCD
    }
    int changed = (now ^ was) & r->modem_mask;
    if (!force && (r->modem_sent >= 0 && !changed)) {
        return;
    }
    r->modem_sent = now;
    reply1(r, 100 + UB_CP_NOTIFY_MODEMSTATE, (now | delta) & r->modem_mask);
}

void ub_rfc_init(ub_rfc_t *r, const ub_rfc_ops_t *ops)
{
    memset(r, 0, sizeof(*r));
    r->ops = *ops;
    r->modem_mask = 0xff;
    r->line_mask = 0;
    r->modem_sent = -1;
}

int ub_rfc_active(const ub_rfc_t *r) { return r->they[2]; }

static void negotiate(ub_rfc_t *r, uint8_t cmd, uint8_t opt)
{
    int i = opt_index(opt);
    switch (cmd) {
    case UB_TN_WILL:
        if (i < 0) {
            send3(r, UB_TN_DONT, opt);
        } else if (!r->they[i]) {
            r->they[i] = 1;
            send3(r, UB_TN_DO, opt);
            if (i == 2) {
                send_modem(r, 1); // the starting state of the lines
            }
        }
        break;
    case UB_TN_WONT:
        if (i >= 0 && r->they[i]) {
            r->they[i] = 0;
            send3(r, UB_TN_DONT, opt);
        }
        break;
    case UB_TN_DO:
        if (i < 0) {
            send3(r, UB_TN_WONT, opt);
        } else if (!r->we[i]) {
            r->we[i] = 1;
            send3(r, UB_TN_WILL, opt);
        }
        break;
    case UB_TN_DONT:
        if (i >= 0 && r->we[i]) {
            r->we[i] = 0;
            send3(r, UB_TN_WONT, opt);
        }
        break;
    }
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void subneg(ub_rfc_t *r)
{
    if (r->sb_over || r->sblen < 2 || r->sb[0] != UB_TN_COMPORT) {
        return;
    }
    uint8_t cmd = r->sb[1];
    const uint8_t *v = r->sb + 2;
    size_t n = r->sblen - 2;
    int one = n >= 1 ? v[0] : 0;
    switch (cmd) {
    case UB_CP_SIGNATURE:
        if (n == 0) { // a request; with text it is the client's own signature
            reply(r, 100 + UB_CP_SIGNATURE, (const uint8_t *)SIGNATURE, sizeof(SIGNATURE) - 1);
        }
        break;
    case UB_CP_SET_BAUDRATE: {
        uint32_t b = r->ops.baud(r->ops.arg, n >= 4 ? be32(v) : 0);
        uint8_t o[4] = {(uint8_t)(b >> 24), (uint8_t)(b >> 16), (uint8_t)(b >> 8), (uint8_t)b};
        reply(r, 100 + UB_CP_SET_BAUDRATE, o, 4);
        break;
    }
    case UB_CP_SET_DATASIZE: reply1(r, 100 + cmd, r->ops.datasize(r->ops.arg, one)); break;
    case UB_CP_SET_PARITY: reply1(r, 100 + cmd, r->ops.parity(r->ops.arg, one)); break;
    case UB_CP_SET_STOPSIZE: reply1(r, 100 + cmd, r->ops.stopsize(r->ops.arg, one)); break;
    case UB_CP_SET_CONTROL: reply1(r, 100 + cmd, r->ops.control(r->ops.arg, one)); break;
    case UB_CP_NOTIFY_MODEMSTATE: send_modem(r, 1); break; // a poll
    case UB_CP_NOTIFY_LINESTATE: reply1(r, 100 + cmd, 0); break;
    case UB_CP_FLOWCONTROL_SUSPEND: // one way, no answer: hold data for the client
        r->suspended = 1;
        break;
    case UB_CP_FLOWCONTROL_RESUME:
        r->suspended = 0;
        break;
    case UB_CP_SET_LINESTATE_MASK:
        r->line_mask = (uint8_t)one;
        reply1(r, 100 + cmd, one);
        break;
    case UB_CP_SET_MODEMSTATE_MASK:
        r->modem_mask = (uint8_t)one;
        reply1(r, 100 + cmd, one);
        break;
    case UB_CP_PURGE_DATA:
        if (one >= 1 && one <= 3) {
            r->ops.purge(r->ops.arg, one);
        }
        reply1(r, 100 + cmd, one);
        break;
    default:
        break; // unknown: no answer, as the RFC allows
    }
}

void ub_rfc_input(ub_rfc_t *r, const uint8_t *p, size_t n)
{
    size_t run = 0; // start of a run of plain data in p
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        switch (r->st) {
        case S_DATA:
            if (c == UB_TN_IAC) {
                if (i > run) {
                    r->ops.data(r->ops.arg, p + run, i - run);
                }
                r->st = S_IAC;
            }
            continue; // plain data stays in the run
        case S_IAC:
            if (c == UB_TN_IAC) {
                uint8_t ff = UB_TN_IAC;
                r->ops.data(r->ops.arg, &ff, 1);
                r->st = S_DATA;
            } else if (c >= UB_TN_WILL) {
                r->cmd = c;
                r->st = S_OPT;
            } else if (c == UB_TN_SB) {
                r->sblen = 0;
                r->sb_over = 0;
                r->st = S_SB;
            } else {
                r->st = S_DATA; // NOP, AYT, BRK and the rest: ignored
            }
            break;
        case S_OPT:
            negotiate(r, r->cmd, c);
            r->st = S_DATA;
            break;
        case S_SB:
            if (c == UB_TN_IAC) {
                r->st = S_SB_IAC;
            } else if (r->sblen < sizeof(r->sb)) {
                r->sb[r->sblen++] = c;
            } else {
                r->sb_over = 1;
            }
            break;
        case S_SB_IAC:
            if (c == UB_TN_SE) {
                subneg(r);
                r->st = S_DATA;
            } else if (c == UB_TN_IAC) {
                if (r->sblen < sizeof(r->sb)) {
                    r->sb[r->sblen++] = c;
                } else {
                    r->sb_over = 1;
                }
                r->st = S_SB;
            } else {
                r->st = S_DATA; // malformed: drop the subnegotiation
            }
            break;
        }
        run = i + 1;
    }
    if (r->st == S_DATA && n > run) {
        r->ops.data(r->ops.arg, p + run, n - run);
    }
}

size_t ub_rfc_escape(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o < cap; i++) {
        if (in[i] == UB_TN_IAC) {
            if (o + 2 > cap) {
                break;
            }
            out[o++] = UB_TN_IAC;
        }
        out[o++] = in[i];
    }
    return o;
}

void ub_rfc_modem(ub_rfc_t *r, int state)
{
    r->modem_now = state;
    if (ub_rfc_active(r)) {
        send_modem(r, 0);
    }
}
