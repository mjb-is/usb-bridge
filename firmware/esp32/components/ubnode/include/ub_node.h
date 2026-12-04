// The usb-bridge node as the ESP32 runs it: one identity, one paired peer
// reached by reverse connect, one shared device from a device backend.
// Portable: BSD sockets, pthreads and eventfd, so the same code runs on the
// ESP32-S3 (lwIP, FreeRTOS pthreads) and on Linux for tests against a real
// Go node.
#pragma once

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "ub_backend.h"
#include "ub_codes.h"
#include "ub_pairing.h"
#include "ub_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

// Persistent key/value storage (NVS on the ESP, files on Linux).
typedef struct {
    // Copies the value into buf (cap bytes); *len gets its length. 0, or -1
    // when missing or too large.
    int (*get)(void *ctx, const char *key, uint8_t *buf, size_t cap, size_t *len);
    int (*set)(void *ctx, const char *key, const uint8_t *buf, size_t len);
    int (*erase)(void *ctx, const char *key);
    void *ctx;
} ub_store_t;

// The one paired peer. Paired from here (ub_node_pair): host and port set,
// reverse on, this node connects out. Paired from there (the peer used a
// code this node issued): no host, reverse off, the peer connects in.
typedef struct {
    char name[UB_NAME_MAX + 1];
    char fp[UB_FP_LEN];
    char host[128];
    int port;
    int reverse;
} ub_peer_t;

// Incoming connections being set up at once (handshake and hello), and the
// time they get (Go preAuthTimeout).
#define UB_MAX_PREAUTH 2
#define UB_PREAUTH_TIMEOUT_S 10

// Idle connections kept open to the peer (Go standbySlots).
#define UB_STANDBY_SLOTS 2
// Requests served at once: device sessions (one per device) plus lists.
// Each runs on its own thread, so this also bounds stack memory.
#define UB_MAX_SERVING 6
// Keys of devices seen, listed as unplugged while they are away (so the
// peer can wait for one to come back).
#define UB_MAX_KNOWN 8
#ifndef UB_THREAD_STACK
#ifdef ESP_PLATFORM
#define UB_THREAD_STACK (16 * 1024)
#else
// glibc's resolver and AddressSanitizer need far more than the ESP does.
#define UB_THREAD_STACK (512 * 1024)
#endif
#endif

typedef struct ub_node {
    char name[UB_NAME_MAX + 1];
    ub_identity_t id;
    ub_store_t store;
    ub_backend_t *backend;

    pthread_mutex_t lock;
    pthread_cond_t cond;
    ub_peer_t peer;
    int have_peer;
    char known[UB_MAX_KNOWN][128]; // keys of devices seen, newest last
    int nknown;
    int running;
    int idle;            // idle offered connections now
    int serving;         // requests being served
    char last_err[160];
    struct ub_active *active; // sessions holding devices (one per busid)
    ub_tls_t *slot_conn[UB_STANDBY_SLOTS];

    ub_codes_t codes;    // pairing codes this node issues
    int listen_fd;       // -1 when not listening
    int listen_port;
    int preauth;         // incoming connections not yet past their hello
} ub_node_t;

// Loads the identity (creating and storing a key on first start), builds
// the certificate for name, and loads the stored peer.
int ub_node_init(ub_node_t *n, const char *name, ub_store_t store, ub_backend_t *backend);

// Pairs with the node at addr ("host", "host:port" or "[v6]:port") using a
// code it issued; with reverse, stores the peer for reverse connect.
// Returns 0 or -1 with a reason in err.
int ub_node_pair(ub_node_t *n, const char *addr, const char *code, int reverse, char *err, size_t errcap);

// Forgets the peer.
int ub_node_unpair(ub_node_t *n);

// Issues a pairing code for a peer to pair with this node ("usbbridge pair
// THIS-HOST CODE" there); needs ub_node_listen. Returns 0 or -1.
int ub_node_pair_code(ub_node_t *n, char display[UB_CODE_DISPLAY], int *valid_s);

// Starts the reverse connect slots. Returns 0 or -1.
int ub_node_start(ub_node_t *n);

// Listens on port (Go's listener): answers pair with a code from
// ub_node_pair_code, and list and usbip from the paired peer. Returns 0 or
// -1 when the port cannot be opened.
int ub_node_listen(ub_node_t *n, int port);
// Stops the slots and ends sessions (best effort, for tests and shutdown).
void ub_node_stop(ub_node_t *n);

typedef struct {
    int have_peer;
    ub_peer_t peer;
    int idle;
    int serving;
    int session_active;  // devices in use
    char in_use[UB_BACKEND_MAX_DEVICES][32]; // their busids
    char last_err[160];
    int listen_port;     // 0 when not listening
    int code_valid_s;    // seconds left on the active pairing code, or 0
    char code[UB_CODE_DISPLAY];
} ub_node_status_t;
void ub_node_status(ub_node_t *n, ub_node_status_t *st);

// 1 when busid is attached by the peer now.
int ub_node_in_use(const ub_node_status_t *st, const char *busid);

// Keys of devices seen but not plugged in now (for the page). Returns how
// many were written (up to max).
int ub_node_unplugged(ub_node_t *n, const ub_devinfo_t *present, int npresent, char out[][128], int max);

// Splits "host[:port]" with a default port. Returns 0 or -1.
int ub_split_host_port(const char *addr, int def_port, char *host, size_t hostcap, int *port);

#ifdef __cplusplus
}
#endif
