// Bulk rate control while an isochronous (audio) stream runs, as pure code
// so it can be tested on a PC. The TinyUSB backend (ub_tusb.c) calls
// ub_throttle_step every 100 ms with what happened in that time and limits
// bulk transfers to the rate it returns (a token bucket of its own).
//
// Back off fast when the stream suffers, recover slowly when it is clean.
// A stream of one packet a millisecond has 100 packets in a period; one late
// packet in a period (1%) is what audio tolerates, so:
// * 3 or more late packets, or a network send dropped for want of room in
//   the transmit ring: half the rate;
// * 2 late packets, the stream's queue running empty several times, or many
//   sends that had to wait for room: three quarters;
// * otherwise: plus 5% (and at least 4 KB/s);
// never below min (storage is slowed, never stopped) nor above max.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t rate; // bytes a second
    uint32_t min, max;
} ub_throttle_t;

// What one 100 ms period saw.
typedef struct {
    uint32_t late;      // isochronous packets that missed their frame
    uint32_t empty;     // times an isochronous queue ran empty
    uint32_t net_waits; // sends that waited for room in the transmit ring
    uint32_t net_drops; // sends dropped: no room even after waiting
} ub_throttle_signals_t;

#define UB_THROTTLE_LATE_SOME 2    // late packets in 100 ms: three quarters
#define UB_THROTTLE_LATE_MANY 3    // late packets in 100 ms: half
#define UB_THROTTLE_EMPTY_BAD 5    // queue empty this often in 100 ms: three quarters
#define UB_THROTTLE_NET_WAITS 20   // waits in 100 ms: three quarters

void ub_throttle_init(ub_throttle_t *t, uint32_t start, uint32_t min, uint32_t max);
// Applies one period's signals; returns the new rate.
uint32_t ub_throttle_step(ub_throttle_t *t, const ub_throttle_signals_t *s);

#ifdef __cplusplus
}
#endif
