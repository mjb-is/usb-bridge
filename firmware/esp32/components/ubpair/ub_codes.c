// Pairing codes this node issues, see ub_codes.h.
#include "ub_codes.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static int64_t mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec;
}

void ub_codes_init(ub_codes_t *c)
{
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->lock, NULL);
    c->now = mono_now;
}

static void display_of(const char *code, char out[UB_CODE_DISPLAY])
{
    snprintf(out, UB_CODE_DISPLAY, "%.4s-%.4s-%.4s", code, code + 4, code + 8);
}

int ub_codes_issue(ub_codes_t *c, char display[UB_CODE_DISPLAY], int *valid_s)
{
    unsigned char b[UB_CODE_CHARS];
    if (ub_rng(NULL, b, sizeof(b)) != 0) {
        return -1;
    }
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < UB_CODE_CHARS; i++) {
        c->code[i] = alphabet[b[i] & 31]; // 256 is a multiple of 32: no bias
    }
    c->code[UB_CODE_CHARS] = 0;
    c->expires = c->now() + UB_CODE_LIFETIME_S;
    c->failures = 0;
    c->nsrc = 0;
    display_of(c->code, display);
    *valid_s = UB_CODE_LIFETIME_S;
    pthread_mutex_unlock(&c->lock);
    memset(b, 0, sizeof(b));
    return 0;
}

// Drops an expired code. Called with the lock held.
static int live(ub_codes_t *c)
{
    if (c->code[0] && c->now() > c->expires) {
        memset(c->code, 0, sizeof(c->code));
    }
    return c->code[0] != 0;
}

int ub_codes_active(ub_codes_t *c, char display[UB_CODE_DISPLAY], int *valid_s)
{
    pthread_mutex_lock(&c->lock);
    int on = live(c);
    if (on) {
        display_of(c->code, display);
        *valid_s = (int)(c->expires - c->now());
    }
    pthread_mutex_unlock(&c->lock);
    return on;
}

void ub_codes_cancel(ub_codes_t *c)
{
    pthread_mutex_lock(&c->lock);
    memset(c->code, 0, sizeof(c->code));
    pthread_mutex_unlock(&c->lock);
}

static int *source_count(ub_codes_t *c, const char *ip)
{
    for (int i = 0; i < c->nsrc; i++) {
        if (strcmp(c->src[i].ip, ip) == 0) {
            return &c->src[i].n;
        }
    }
    if (c->nsrc == UB_CODE_SOURCES) {
        return NULL; // table full: the total limit still applies
    }
    snprintf(c->src[c->nsrc].ip, sizeof(c->src[0].ip), "%s", ip);
    c->src[c->nsrc].n = 0;
    return &c->src[c->nsrc++].n;
}

int ub_codes_check(ub_codes_t *c, const char *source, const char *proof, const char *server_fp,
                   const char *client_fp, char code_out[UB_CODE_CHARS + 1], const char **err)
{
    pthread_mutex_lock(&c->lock);
    int rc = -1;
    if (!live(c)) {
        *err = "no active pairing code (show one on the usb-bridge node's web page)";
        goto out;
    }
    int *n = source_count(c, source);
    if (n && *n >= UB_CODE_MAX_FAILURES_PER_SOURCE) {
        *err = "too many wrong pairing attempts from this address";
        goto out;
    }
    char want[65];
    if (ub_pair_proof(c->code, "client", server_fp, client_fp, want) != 0 || !ub_pair_equal(want, proof)) {
        c->failures++;
        if (n) {
            (*n)++;
        }
        if (c->failures >= UB_CODE_MAX_FAILURES) {
            memset(c->code, 0, sizeof(c->code));
        }
        *err = "pairing code does not match";
        goto out;
    }
    memcpy(code_out, c->code, UB_CODE_CHARS + 1);
    memset(c->code, 0, sizeof(c->code));
    rc = 0;
out:
    pthread_mutex_unlock(&c->lock);
    return rc;
}
