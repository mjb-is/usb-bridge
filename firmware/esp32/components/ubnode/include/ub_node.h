// The usb-bridge node as the ESP32 runs it: one identity, up to
// UB_MAX_PEERS paired peers (each reached by reverse connect or connecting
// in), the devices of a device backend, each used by one peer at a time and
// limited to chosen peers if wanted.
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
#include "ub_serial.h"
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

// A paired peer. Paired from here (ub_node_pair): host and port set,
// reverse on, this node connects out. Paired from there (the peer used a
// code this node issued): no host, reverse off, the peer connects in.
typedef struct {
    char name[UB_NAME_MAX + 1];
    char fp[UB_FP_LEN];
    char host[128];
    int port;
    int reverse;
} ub_peer_t;

#define UB_MAX_PEERS 4

// Incoming connections being set up at once (handshake and hello), and the
// time they get (Go preAuthTimeout).
#define UB_MAX_PREAUTH 2
#define UB_PREAUTH_TIMEOUT_S 10

// Idle connections kept open to each reverse peer (Go standbySlots).
#define UB_STANDBY_SLOTS 2
// Requests served at once: device sessions (one per device) plus lists.
// Each runs on its own thread, so this also bounds stack memory (in PSRAM
// on the ESP32-P4, whose hub takes many devices; each session also needs
// an eventfd, see main.c).
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif
// A new device session (USB/IP or serial) is refused when less internal RAM
// than this is free. A test build can raise it to see the refusal.
#if defined(CONFIG_UB_TEST_SESSION_MIN_INTERNAL_KB) && CONFIG_UB_TEST_SESSION_MIN_INTERNAL_KB > 0
#define UB_SESSION_MIN_INTERNAL (CONFIG_UB_TEST_SESSION_MIN_INTERNAL_KB * 1024)
#else
#define UB_SESSION_MIN_INTERNAL (48 * 1024)
#endif
#if defined(CONFIG_IDF_TARGET_ESP32P4)
#define UB_MAX_SERVING 14
#else
#define UB_MAX_SERVING 6
#endif
// Keys of devices seen, listed as unplugged while they are away (so the
// peer can wait for one to come back).
// At least as many as a backend lists, or the list would push its own
// devices out and write NVS on every listing.
#define UB_MAX_KNOWN 28
// Devices with their own settings (who may use it, serial mode).
#define UB_MAX_SETTINGS 8
#ifndef UB_THREAD_STACK
#ifdef ESP_PLATFORM
#define UB_THREAD_STACK (16 * 1024)
#else
// glibc's resolver and AddressSanitizer need far more than the ESP does.
#define UB_THREAD_STACK (512 * 1024)
#endif
#endif

// A peer slot: the peer and the state of its reverse connect.
typedef struct {
    int used;
    unsigned gen;        // changes whenever the slot gets a different peer
    ub_peer_t p;
    int idle;            // idle offered connections to it now
    char last_err[160];
    ub_tls_t *slot_conn[UB_STANDBY_SLOTS];
} ub_peer_slot_t;

// Which peers may use a device (by key). No entry: every paired peer.
typedef struct {
    char key[128];
    int n;
    char fp[UB_MAX_PEERS][UB_FP_LEN];
} ub_access_t;

// A device (by key) in serial bridge mode, with the line settings a plain
// (raw) connection uses. No entry: USB/IP mode.
typedef struct {
    char key[128];
    ub_line_t line;
} ub_sermode_t;

// Length of the text describing what a session does ("USB/IP", "serial,
// RFC 2217, 115200 8N1").
#define UB_HOW_LEN 48

typedef struct ub_node {
    char name[UB_NAME_MAX + 1];
    ub_identity_t id;
    ub_store_t store;
    ub_backend_t *backend;

    pthread_mutex_t lock;
    pthread_cond_t cond;
    ub_peer_slot_t peers[UB_MAX_PEERS];
    int npeers;
    ub_access_t access[UB_MAX_SETTINGS];
    int naccess;
    ub_sermode_t serial[UB_MAX_SETTINGS];
    int nserial;
    // Per model without a serial number: the socket of the one that was
    // plugged in alone last. When a twin joins it, settings stored under the
    // plain "vid:pid" key stay with this one (see ub_node_settings_key).
    struct {
        uint16_t vid, pid;
        char busid[32];
    } first[UB_MAX_SETTINGS];
    int nfirst;
    char known[UB_MAX_KNOWN][128]; // keys of devices seen (no bus id), newest last
    int nknown;
    int known_dirty;     // known changed, not stored yet (ub_node_tick)
    int serial_dirty;    // serial modes changed on a thread that must not write flash (ub_node_tick)
    int running;
    int serving;         // requests being served
    struct ub_active *active; // sessions holding devices (one per busid)

    ub_codes_t codes;    // pairing codes this node issues
    int listen_fd;       // -1 when not listening
    int listen_port;
    int preauth;         // incoming connections not yet past their hello
} ub_node_t;

// Loads the identity (creating and storing a key on first start), builds
// the certificate for name, and loads the stored peers (a single peer
// stored by older firmware moves to the list) and device access.
int ub_node_init(ub_node_t *n, const char *name, ub_store_t store, ub_backend_t *backend);

// Pairs with the node at addr ("host", "host:port" or "[v6]:port") using a
// code it issued; with reverse, stores the peer for reverse connect. The
// same peer again updates its entry; a new one needs a free place (up to
// UB_MAX_PEERS). peer_name (may be NULL) gets the peer's name. Returns 0 or
// -1 with a reason in err.
int ub_node_pair(ub_node_t *n, const char *addr, const char *code, int reverse, char *err, size_t errcap,
                 char peer_name[UB_NAME_MAX + 1]);

// Forgets the peer called name (any case): ends its connections and
// sessions and takes it out of device access lists. 0, or -1 when there is
// no such peer.
int ub_node_unpair(ub_node_t *n, const char *name);

// Limits device key to the peers named (all: every paired peer, the
// default). Returns 0, or -1 with a reason in err (unknown name, full).
int ub_node_set_access(ub_node_t *n, const char *key, int all, const char *const *names, int nnames, char *err,
                       size_t errcap);
// Who may use key: returns 1 for every peer, else 0 and the names of the
// allowed peers in names (up to UB_MAX_PEERS).
int ub_node_get_access(ub_node_t *n, const char *key, char names[UB_MAX_PEERS][UB_NAME_MAX + 1], int *nnames);

// Serial bridge mode for device key: on, with the line settings a plain
// connection uses (RFC 2217 clients set their own), or off (USB/IP, the
// default). A session holding the device ends, so the peer comes back in
// the new mode. 0, or -1 with a reason in err.
int ub_node_set_serial(ub_node_t *n, const char *key, int on, const ub_line_t *line, char *err, size_t errcap);
// 1 (and *line, may be NULL) when key is in serial mode, else 0.
int ub_node_get_serial(ub_node_t *n, const char *key, ub_line_t *line);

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
// Stores what changed in the background (keys of devices seen). Call
// about once a second from a thread that may write flash (the main loop):
// request threads run on PSRAM stacks on the ESP and never write flash.
void ub_node_tick(ub_node_t *n);

typedef struct {
    ub_peer_t p;
    int idle;            // waiting reverse connections
    char last_err[160];  // of its reverse connect, empty while connected
    int using;           // devices it has attached now
} ub_peer_status_t;

typedef struct {
    int npeers;
    ub_peer_status_t peers[UB_MAX_PEERS];
    int idle;            // over all peers
    int serving;
    int session_active;  // devices in use
    char in_use[UB_BACKEND_MAX_DEVICES][32];               // their busids
    char in_use_by[UB_BACKEND_MAX_DEVICES][UB_NAME_MAX + 1]; // and who
    char in_use_how[UB_BACKEND_MAX_DEVICES][UB_HOW_LEN];     // and how
    int listen_port;     // 0 when not listening
    int code_valid_s;    // seconds left on the active pairing code, or 0
    char code[UB_CODE_DISPLAY];
} ub_node_status_t;
void ub_node_status(ub_node_t *n, ub_node_status_t *st);

// The name of the peer that has busid attached now, or NULL.
const char *ub_node_in_use(const ub_node_status_t *st, const char *busid);
// How busid is used now ("USB/IP", "serial, raw, 115200 8N1"), or NULL.
const char *ub_node_in_use_how(const ub_node_status_t *st, const char *busid);

// Keys of devices seen but not plugged in now (for the page). Returns how
// many were written (up to max).
int ub_node_unplugged(ub_node_t *n, const ub_devinfo_t *present, int npresent, char out[][128], int max);

// Forgets devices seen before and not plugged in now: the nkeys keys (ones
// ub_node_unplugged gives), or every such device (nkeys < 0). Their settings
// (who may use them, serial mode, a twin's "key@busid" ones too) go with
// them, so one plugged in again starts as a new device; stored once. Keys
// plugged in now are skipped (counted in *skipped). Returns how many were
// forgotten, or -1 with err when keys were given and none could be.
int ub_node_forget(ub_node_t *n, const char *const *keys, int nkeys, const ub_devinfo_t *present, int npresent,
                   int *skipped, char *err, size_t errcap);

// The backend's devices now, with twins marked (two or more of one model
// without a serial number: each gets "vid:pid@busid" from ub_device_key).
// Returns how many (0 on error).
int ub_node_list(ub_node_t *n, ub_devinfo_t *out, int max);

// The key a device's settings (access, serial mode) are stored under: the
// key itself, except for the twin that was plugged in first, which keeps
// the plain "vid:pid" settings it had while it was alone.
void ub_node_settings_key(ub_node_t *n, const char *key, char *out, size_t cap);

// Splits "host[:port]" with a default port. Returns 0 or -1.
int ub_split_host_port(const char *addr, int def_port, char *host, size_t hostcap, int *port);

#ifdef __cplusplus
}
#endif
