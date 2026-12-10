// The server side of an imported USB/IP device: parses CMD_SUBMIT and
// CMD_UNLINK from the peer, drives the device backend, and writes
// RET_SUBMIT and RET_UNLINK back, following the Linux usbip stub.
//
// Threading: ub_session_feed, ub_session_flush and ub_session_free run on one
// thread (the session thread). The backend may complete URBs on any thread;
// the session then calls notify so the session thread runs ub_session_flush.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ub_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

// Writes all n bytes or fails (returns a negative value).
typedef int (*ub_write_fn)(void *io, const uint8_t *p, size_t n);
// Wakes the session thread. Called from the backend's completion thread.
typedef void (*ub_notify_fn)(void *arg);

// Most URBs pending at once; more are failed with -ENOMEM.
#define UB_SESSION_MAX_PENDING 128
// Replies are gathered and written together up to this many bytes (one TLS
// record at the default mbedTLS output size of 16 KiB).
#define UB_SESSION_OUT_BATCH (16 * 1024)

typedef struct ub_session ub_session_t;

// Creates a session. Then open the backend with ub_session_complete as the
// completion function and the session as its argument, and on success call
// ub_session_opened with the imported device's devid.
ub_session_t *ub_session_new(ub_backend_t *b, ub_write_fn write, void *io, ub_notify_fn notify, void *notify_arg);

// Records that the backend opened devid (busnum << 16 | devnum) with handle
// h. Commands for any other devid end the session, as in the Linux stub.
void ub_session_opened(ub_session_t *s, uint32_t devid, void *h);

// The backend completion function for this session.
void ub_session_complete(void *session, ub_urb_t *urb);

// Feeds bytes read from the peer. Returns UB_OK, or a negative UB_ERR_* when
// the stream is malformed or a write failed: the session must then end.
int ub_session_feed(ub_session_t *s, const uint8_t *data, size_t len);

// Sends replies for completed URBs. Returns UB_OK or UB_ERR_IO.
int ub_session_flush(ub_session_t *s);

// Number of URBs submitted and not yet answered.
int ub_session_pending(ub_session_t *s);
// Of those, isochronous ones (an audio stream runs). Session thread only.
int ub_session_iso_pending(ub_session_t *s);

// True once the backend reported the device unplugged: end the session.
int ub_session_device_gone(ub_session_t *s);

// Cancels everything (backend close), frees all URBs and the session.
void ub_session_free(ub_session_t *s);

// Counters for tests and logs.
typedef struct {
    uint32_t submits, unlinks, ret_submits, ret_unlinks, errors;
} ub_session_stats_t;
void ub_session_get_stats(ub_session_t *s, ub_session_stats_t *out);

#ifdef __cplusplus
}
#endif
