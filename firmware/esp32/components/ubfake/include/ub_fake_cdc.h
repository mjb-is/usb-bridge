// A fake full speed CDC ACM serial device behind the device backend
// interface (ub_backend.h). Whatever is written to it comes back (loopback),
// so a peer that attaches it sees /dev/ttyACM0 and can test end to end
// without hardware. Used by the host tests and, through the mux below, as
// the ESP32-S3's test devices (turned on from the page).
#pragma once

#include "ub_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UB_FAKE_VID 0x1209 // pid.codes
#define UB_FAKE_PID 0x0001 // pid.codes test PID
#define UB_FAKE_SERIAL "FAKE0001" // of the first device

#define UB_FAKE_MAX 4

// Returns a backend with one fake device at busid "1-1". The object lives
// for the whole program (free() releases it in tests).
ub_backend_t *ub_fake_cdc_new(void);

// n fake devices (1 to UB_FAKE_MAX) at busids "1-1" to "1-n", serials
// FAKE0001 to FAKE000n, each opened and used independently.
ub_backend_t *ub_fake_cdc_new_n(int n);

// The same with busids "<bus>-1" to "<bus>-n".
ub_backend_t *ub_fake_cdc_new_bus(int n, int bus);

// A backend that lists the devices of real (may be NULL) and the test
// devices: up to UB_FAKE_MAX fake loopback serial ports on bus test_bus
// (busids "<test_bus>-1" and on, a bus real never uses; keys
// 1209:0001:FAKE0001 and on). They are virtual: no USB host channels. Each
// is opened on its own, so different peers can use different ones at once.
// They start off.
ub_backend_t *ub_mux_new(ub_backend_t *real, int test_bus);
// How many test devices (0 to UB_FAKE_MAX). Fewer ends sessions on the
// removed ones, like an unplug; every device counts as plugged in again.
void ub_mux_set_test(ub_backend_t *b, int count);
int ub_mux_test_on(ub_backend_t *b);
// Unplugs or plugs test device i (0 based). 0, or -1 when there is no such
// device on now.
int ub_mux_test_plug(ub_backend_t *b, int i, int present);
// Bit i set: test device i is unplugged.
int ub_mux_test_unplugged(ub_backend_t *b);

// Test hooks: plug the first device, or device i, in or out (they start
// plugged in).
void ub_fake_cdc_set_present(ub_backend_t *b, int present);
void ub_fake_cdc_set_present_i(ub_backend_t *b, int i, int present);

#ifdef __cplusplus
}
#endif
