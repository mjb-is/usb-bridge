// Serial bridge mode: the ESP drives a USB serial adapter itself (CDC ACM,
// Silicon Labs CP210x, WCH CH34x, FTDI) through the device backend
// (ub_backend.h) and moves only its byte stream, line settings and modem
// lines. The node carries that stream to a paired peer (op "serial", see
// PROTOCOL.md section 7), plain or as RFC 2217 (ub_rfc2217.h).
//
// Portable C (pthreads), so it runs against the fake devices on Linux too.
// Threading: the backend completes URBs on its own threads; the completion
// only records the URB and calls wake(). Everything else (resubmitting,
// moving data, control requests) runs on the one thread that owns the
// ub_serdev_t, in ub_serdev_service and the setters.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ub_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

// Adapter kinds.
#define UB_SER_NONE 0
#define UB_SER_CDC 1    // CDC ACM (class 2/2): CH343, CH9102, most Zigbee and Thread sticks with native USB
#define UB_SER_CP210X 2 // Silicon Labs CP2102 and friends (10c4:ea60 and others)
#define UB_SER_CH34X 3  // WCH CH340/CH341 (1a86:7523, 5523)
#define UB_SER_FTDI 4   // FTDI FT232R/FT232BM style (0403:6001, 6015, ...)

// Line settings, CDC numbering: parity 0 none, 1 odd, 2 even, 3 mark,
// 4 space; stop_bits 0 one, 1 one and a half, 2 two.
typedef struct {
    uint32_t baud;
    uint8_t data_bits;
    uint8_t parity;
    uint8_t stop_bits;
} ub_line_t;

#define UB_LINE_DEFAULT {115200, 8, 0, 0}

// Modem status lines, in the RFC 2217 NOTIFY-MODEMSTATE layout.
#define UB_MS_CTS 0x10
#define UB_MS_DSR 0x20
#define UB_MS_RI 0x40
#define UB_MS_DCD 0x80

// The kind of adapter, from the device record (vendor and product, then
// interface classes), or UB_SER_NONE when this is not a serial adapter the
// firmware can drive.
int ub_serial_kind(const ub_devinfo_t *d);
const char *ub_serial_kind_name(int kind);

// "115200 8N1" style text, and back. Parse returns 0, or -1 when invalid
// (baud 50 to 4000000, data bits 5 to 8, parity N O E M S, stop 1, 1.5, 2).
void ub_line_text(const ub_line_t *l, char *out, size_t cap);
int ub_line_parse(const char *s, ub_line_t *l);

typedef struct ub_serdev ub_serdev_t;

// Opens busid for serial use: claims the device through the backend, sets
// line (and DTR and RTS on, as a computer does when it opens a port) and
// starts reading. wake(arg) is called from backend threads whenever there
// is something for ub_serdev_service. 0, or -1 with a reason in err.
int ub_serdev_open(ub_backend_t *b, const char *busid, const ub_line_t *line, void (*wake)(void *), void *arg,
                   ub_serdev_t **out, char *err, size_t errcap);
// Changes the line settings / the DTR and RTS outputs. 0 or -1.
int ub_serdev_set_line(ub_serdev_t *s, const ub_line_t *l);
void ub_serdev_get_line(ub_serdev_t *s, ub_line_t *l);
int ub_serdev_set_lines(ub_serdev_t *s, int dtr, int rts);
void ub_serdev_get_lines(ub_serdev_t *s, int *dtr, int *rts);
// Takes in finished transfers and starts new ones. Call after every wake
// and at least every 250 ms (CP210x modem lines are polled).
void ub_serdev_service(ub_serdev_t *s);
// Bytes received from the adapter: copies up to cap, returns how many.
size_t ub_serdev_read(ub_serdev_t *s, uint8_t *p, size_t cap);
// Room for bytes to send, and queueing them (returns how many were taken).
size_t ub_serdev_write_room(ub_serdev_t *s);
size_t ub_serdev_write(ub_serdev_t *s, const uint8_t *p, size_t n);
// Bytes queued for the adapter and not yet sent.
size_t ub_serdev_tx_pending(ub_serdev_t *s);
// Modem status lines (UB_MS_*), as last seen.
int ub_serdev_modem(ub_serdev_t *s);
// Drops buffered data (rx, tx or both).
void ub_serdev_purge(ub_serdev_t *s, int rx, int tx);
// Starts (on) or ends a break. 0, or -1 (CH34x: not supported).
int ub_serdev_brk(ub_serdev_t *s, int on);
// 1 once the adapter was unplugged (the session should end).
int ub_serdev_gone(ub_serdev_t *s);
int ub_serdev_kind(ub_serdev_t *s);
void ub_serdev_counts(ub_serdev_t *s, uint64_t *rx, uint64_t *tx);
// Ends the session on the device and frees s.
void ub_serdev_close(ub_serdev_t *s);

// The chips' baud rate registers (exposed for tests): the CH341 divisor and
// prescaler word, or -1; the FTDI FT232BM/R divisor.
int ub_ch341_divisor(uint32_t baud);
uint32_t ub_ftdi_divisor(uint32_t baud);

#ifdef __cplusplus
}
#endif
