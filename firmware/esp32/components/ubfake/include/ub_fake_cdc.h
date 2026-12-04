// A fake full speed CDC ACM serial device behind the device backend
// interface (ub_backend.h). Whatever is written to it comes back (loopback),
// so a peer that attaches it sees /dev/ttyACM0 and can test end to end
// without hardware. Used by the host tests and, with CONFIG_UB_FAKE_DEVICE,
// on the ESP32-S3 before a real stick is plugged in.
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

// Test hooks: plug the first device, or device i, in or out (they start
// plugged in).
void ub_fake_cdc_set_present(ub_backend_t *b, int present);
void ub_fake_cdc_set_present_i(ub_backend_t *b, int i, int present);

#ifdef __cplusplus
}
#endif
