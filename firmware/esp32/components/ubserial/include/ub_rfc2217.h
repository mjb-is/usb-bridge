// The server side of RFC 2217 (Telnet COM port control), as pyserial's
// rfc2217:// client, ser2net and zigpy expect it. No I/O: input goes in
// with ub_rfc_input, and everything for the client (answers, notifications,
// data) comes out through ops.send. Serial data is binary throughout: 0xFF
// is doubled both ways, nothing else is changed.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Telnet.
#define UB_TN_SE 240
#define UB_TN_SB 250
#define UB_TN_WILL 251
#define UB_TN_WONT 252
#define UB_TN_DO 253
#define UB_TN_DONT 254
#define UB_TN_IAC 255
#define UB_TN_BINARY 0
#define UB_TN_SGA 3
#define UB_TN_COMPORT 44

// COM port option commands (client to server; the server answers +100).
#define UB_CP_SIGNATURE 0
#define UB_CP_SET_BAUDRATE 1
#define UB_CP_SET_DATASIZE 2
#define UB_CP_SET_PARITY 3
#define UB_CP_SET_STOPSIZE 4
#define UB_CP_SET_CONTROL 5
#define UB_CP_NOTIFY_LINESTATE 6
#define UB_CP_NOTIFY_MODEMSTATE 7
#define UB_CP_FLOWCONTROL_SUSPEND 8
#define UB_CP_FLOWCONTROL_RESUME 9
#define UB_CP_SET_LINESTATE_MASK 10
#define UB_CP_SET_MODEMSTATE_MASK 11
#define UB_CP_PURGE_DATA 12

typedef struct {
    void *arg;
    // Bytes for the client (already escaped and framed).
    void (*send)(void *arg, const uint8_t *p, size_t n);
    // Serial data from the client, unescaped.
    void (*data)(void *arg, const uint8_t *p, size_t n);
    // The settings. A request value of 0 asks for the current setting
    // without changing it. Each returns the value now in force, in RFC 2217
    // numbering (parity 1 none, 2 odd, 3 even, 4 mark, 5 space; stop size 1
    // one, 2 two, 3 one and a half): the old one when a change was refused,
    // which the client sees as a refusal.
    uint32_t (*baud)(void *arg, uint32_t want);
    int (*datasize)(void *arg, int want);
    int (*parity)(void *arg, int want);
    int (*stopsize)(void *arg, int want);
    // SET-CONTROL: returns the value to answer with (the same value for a
    // change, the current state for a request).
    int (*control)(void *arg, int value);
    // PURGE-DATA: 1 receive buffer, 2 transmit buffer, 3 both.
    void (*purge)(void *arg, int what);
} ub_rfc_ops_t;

typedef struct {
    ub_rfc_ops_t ops;
    int st;          // parser state
    uint8_t cmd;     // WILL/WONT/DO/DONT being read
    uint8_t sb[32];  // subnegotiation being read
    size_t sblen;
    int sb_over;     // too long: ignored
    // Option states: we (this end) and they (the client).
    uint8_t we[3], they[3]; // BINARY, SGA, COMPORT
    uint8_t modem_mask, line_mask;
    int modem_sent;  // last modem state sent, -1 none yet
    int modem_now;   // the current state, for polls
    int suspended;   // FLOWCONTROL-SUSPEND from the client: send it no data until RESUME
} ub_rfc_t;

void ub_rfc_init(ub_rfc_t *r, const ub_rfc_ops_t *ops);
// Feeds bytes from the client.
void ub_rfc_input(ub_rfc_t *r, const uint8_t *p, size_t n);
// The COM port option is agreed (the client sent WILL COM-PORT-OPTION).
int ub_rfc_active(const ub_rfc_t *r);
// Escapes serial data for the client: doubles 0xFF. Writes into out (cap
// at least 2 * n is always enough); returns the bytes written.
size_t ub_rfc_escape(const uint8_t *in, size_t n, uint8_t *out, size_t cap);
// The modem lines now (UB_MS_* layout). Sends NOTIFY-MODEMSTATE with the
// change bits when they differ from what was last sent (and the client
// wants them).
void ub_rfc_modem(ub_rfc_t *r, int state);

#ifdef __cplusplus
}
#endif
