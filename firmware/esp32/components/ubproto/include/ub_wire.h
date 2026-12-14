// Hello and reply lines of the usb-bridge tunnel (Go package internal/wire).
// See PROTOCOL.md section 3.
#pragma once

#include <stddef.h>

#include "ub_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UB_WIRE_VERSION 1
#define UB_ALPN "usb-bridge/1"
#define UB_DEFAULT_PORT 3241
// Longest line the firmware reads (Go allows 256 KiB; ours are tiny).
#define UB_MAX_LINE 4096
// The list reply only (written from the heap): up to 24 devices and the
// unplugged ones. The Go reader takes lines up to 256 KB.
#define UB_MAX_LIST_LINE 20480

#define UB_OP_LIST "list"
#define UB_OP_USBIP "usbip"
#define UB_OP_PAIR "pair"
#define UB_OP_OFFER "offer"
// Serial bridge mode: {"v":1,"op":"serial","device":BUSID,"mode":"raw"|"rfc2217"},
// then the serial byte stream (PROTOCOL.md section 7).
#define UB_OP_SERIAL "serial"
// The peer chooses how it gets a device: {"v":1,"op":"mode","device":BUSID,
// "mode":"usbip"|"serial"}, then a plain reply (PROTOCOL.md section 7.1).
#define UB_OP_MODE "mode"

#define UB_NAME_MAX 63
#define UB_PROOF_HEX 64

typedef struct {
    int v;               // 0 when absent
    char op[16];
    char name[UB_NAME_MAX + 1];
    char proof[UB_PROOF_HEX + 1];
    char device[32];     // serial: the busid
    char mode[16];       // serial: "raw" or "rfc2217"; mode: "usbip" or "serial"
} ub_hello_t;

typedef struct {
    int ok;
    char err[256];
    char name[UB_NAME_MAX + 1];
    char proof[UB_PROOF_HEX + 1];
} ub_reply_t;

// Parse one line (without the newline). Unknown fields are ignored, as in
// Go. Over long string fields make the parse fail. Returns 0 or -1.
int ub_hello_parse(const char *line, size_t n, ub_hello_t *h);
int ub_reply_parse(const char *line, size_t n, ub_reply_t *r);

// Encode a line including the trailing newline. Empty strings are omitted
// (omitempty). Return the length, or -1 if it does not fit.
int ub_hello_encode(char *out, size_t cap, const char *op, const char *name, const char *proof);
int ub_reply_encode(char *out, size_t cap, int ok, const char *err, const char *name);
// {"ok":true,"name":...,"proof":...}: the pairing server's answer.
int ub_reply_pair_encode(char *out, size_t cap, const char *name, const char *proof);

// One entry of a list reply.
typedef struct {
    const ub_devinfo_t *info; // NULL for a share whose device is unplugged
    const char *share_key;    // key of an unplugged share
    int in_use;
    const char *in_use_by;    // "you", "another node" or NULL
    const char *mode;         // "serial" for a device in serial bridge mode, else NULL
    int can_serial;           // the peer may choose between USB/IP and serial
} ub_wire_device_t;

int ub_reply_list_encode(char *out, size_t cap, const char *name, const ub_wire_device_t *devs, int n);

// Node name rule: ^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$
int ub_valid_name(const char *s);

// "vid:pid" or "vid:pid:serial", lowercase hex. A device without a serial
// number while another of the same model is plugged in (d->twin) gets
// "vid:pid@busid", so each of the two has its own key.
void ub_device_key(const ub_devinfo_t *d, char *out, size_t cap);
// The key without the bus id ("vid:pid" for both twins).
void ub_device_base_key(const ub_devinfo_t *d, char *out, size_t cap);

// Short class name for listings, or "" (Go classText).
const char *ub_class_text(const ub_usb_device_t *d);

#ifdef __cplusplus
}
#endif
