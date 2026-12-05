// Minimal test helpers shared by the host tests.
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int t_failures, t_checks;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        t_checks++;                                                                 \
        if (!(cond)) {                                                              \
            t_failures++;                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                           \
    } while (0)

#define CHECK_EQ(a, b)                                                                                  \
    do {                                                                                                \
        long long _a = (long long)(a), _b = (long long)(b);                                             \
        t_checks++;                                                                                     \
        if (_a != _b) {                                                                                 \
            t_failures++;                                                                               \
            fprintf(stderr, "FAIL %s:%d: %s == %s (%lld != %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); \
        }                                                                                               \
    } while (0)

#define CHECK_STR(a, b)                                                                         \
    do {                                                                                        \
        const char *_a = (a), *_b = (b);                                                        \
        t_checks++;                                                                             \
        if (strcmp(_a, _b) != 0) {                                                              \
            t_failures++;                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n  got  %s\n  want %s\n", __FILE__, __LINE__, #a, _a, _b); \
        }                                                                                       \
    } while (0)

#define RUN(fn)                                   \
    do {                                          \
        int _f = t_failures;                      \
        fn();                                     \
        printf("%s %s\n", t_failures == _f ? "ok  " : "FAIL", #fn); \
    } while (0)

static int t_summary(const char *name)
{
    printf("%s: %d checks, %d failures\n", name, t_checks, t_failures);
    return t_failures ? 1 : 0;
}

// Looks up "KEY rest-of-line" in the Go vectors file. Returns a static copy
// of the rest (without newline) or NULL.
__attribute__((unused)) static const char *t_vector(const char *path, const char *key, int nth)
{
    static char line[8192];
    FILE *f = fopen(path, "r");
    if (!f) {
        return NULL;
    }
    size_t kl = strlen(key);
    int seen = 0;
    const char *res = NULL;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, kl) == 0 && line[kl] == ' ') {
            if (seen++ == nth) {
                line[strcspn(line, "\n")] = 0;
                res = line + kl + 1;
                break;
            }
        }
    }
    fclose(f);
    return res;
}

__attribute__((unused)) static size_t t_unhex(const char *hex, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (hex[0] && hex[1] && n < cap) {
        unsigned v;
        sscanf(hex, "%2x", &v);
        out[n++] = (uint8_t)v;
        hex += 2;
    }
    return n;
}
