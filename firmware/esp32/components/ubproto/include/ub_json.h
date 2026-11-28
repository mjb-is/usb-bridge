// A small, bounded JSON reader and writer: just enough for the hello and
// reply lines of the usb-bridge tunnel (PROTOCOL.md section 3). The reader
// walks the members of one top level object; nested values are validated and
// skipped. It never allocates.
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UB_JSON_MAX_DEPTH 32
#define UB_JSON_MAX_KEY 64
#define UB_JSON_MAX_STR 512

typedef enum {
    UB_JSON_STRING,
    UB_JSON_NUMBER,
    UB_JSON_BOOL,
    UB_JSON_NULL,
    UB_JSON_OBJECT, // skipped, contents not reported
    UB_JSON_ARRAY,  // skipped, contents not reported
} ub_json_type_t;

typedef struct {
    ub_json_type_t type;
    const char *str;   // decoded, NUL terminated (UB_JSON_STRING)
    size_t str_len;
    int truncated;     // the string was longer than UB_JSON_MAX_STR - 1
    double num;
    int boolean;
} ub_json_value_t;

// Return non zero to stop with that value as the result.
typedef int (*ub_json_member_fn)(void *arg, const char *key, const ub_json_value_t *v);

// Parses one object (optionally surrounded by white space) from s[0..n).
// Returns 0, the callback's non zero result, or -1 for malformed input.
// Duplicate keys are reported each time (Go keeps the last one).
int ub_json_parse_object(const char *s, size_t n, ub_json_member_fn fn, void *arg);

// Writer into a fixed buffer; overflow is sticky and reported by ub_jw_end.
typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    int overflow;
} ub_jw_t;

void ub_jw_init(ub_jw_t *w, char *buf, size_t cap);
void ub_jw_raw(ub_jw_t *w, const char *s);
void ub_jw_str(ub_jw_t *w, const char *s); // quoted and escaped
void ub_jw_key(ub_jw_t *w, int *first, const char *key); // ,"key":
void ub_jw_int(ub_jw_t *w, long v);
// NUL terminates; returns the length or -1 on overflow.
int ub_jw_end(ub_jw_t *w);

#ifdef __cplusplus
}
#endif
