// One time pairing codes issued by this node (Go pairing.Codes): one active
// code, 10 minutes, one use, 3 wrong proofs per source address and 10 in
// total before it is burned. See PROTOCOL.md section 4.
#pragma once

#include <pthread.h>
#include <stdint.h>

#include "ub_pairing.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UB_CODE_LIFETIME_S 600
#define UB_CODE_MAX_FAILURES_PER_SOURCE 3
#define UB_CODE_MAX_FAILURES 10
#define UB_CODE_SOURCES 16
// "XXXX-XXXX-XXXX" and NUL
#define UB_CODE_DISPLAY 15

typedef struct {
    pthread_mutex_t lock;
    char code[UB_CODE_CHARS + 1]; // empty: none active
    int64_t expires;              // seconds on the now() clock
    int failures;
    struct {
        char ip[48];
        int n;
    } src[UB_CODE_SOURCES];
    int nsrc;
    int64_t (*now)(void); // monotonic seconds; tests replace it
} ub_codes_t;

void ub_codes_init(ub_codes_t *c);

// Issues a fresh code, replacing any earlier one. Returns 0 or -1.
int ub_codes_issue(ub_codes_t *c, char display[UB_CODE_DISPLAY], int *valid_s);

// The active code and its remaining seconds: 1, or 0 when none is active.
int ub_codes_active(ub_codes_t *c, char display[UB_CODE_DISPLAY], int *valid_s);

void ub_codes_cancel(ub_codes_t *c);

// Checks a client proof from source (the remote IP). On success the code is
// used up, copied to code_out (for the server proof) and 0 is returned;
// otherwise -1 with *err set to the text Go sends.
int ub_codes_check(ub_codes_t *c, const char *source, const char *proof, const char *server_fp,
                   const char *client_fp, char code_out[UB_CODE_CHARS + 1], const char **err);

#ifdef __cplusplus
}
#endif
