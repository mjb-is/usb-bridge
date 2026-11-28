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
#define UB_FAKE_SERIAL "FAKE0001"

// Returns a backend with one fake device at busid "1-1". The object lives
// for the whole program.
ub_backend_t *ub_fake_cdc_new(void);

// Test hooks: plug the device in or out (it starts plugged in).
void ub_fake_cdc_set_present(ub_backend_t *b, int present);

#ifdef __cplusplus
}
#endif
