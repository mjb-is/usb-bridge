// Minimal JSON reader and writer, see ub_json.h.
#include "ub_json.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *s;
    size_t n;
    size_t i;
} cur_t;

static void skip_ws(cur_t *c)
{
    while (c->i < c->n && (c->s[c->i] == ' ' || c->s[c->i] == '\t' || c->s[c->i] == '\n' || c->s[c->i] == '\r')) {
        c->i++;
    }
}

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

static int read_hex4(cur_t *c, uint32_t *out)
{
    if (c->n - c->i < 4) {
        return -1;
    }
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        int h = hexval(c->s[c->i + k]);
        if (h < 0) {
            return -1;
        }
        v = v << 4 | (uint32_t)h;
    }
    c->i += 4;
    *out = v;
    return 0;
}

typedef struct {
    char *out;
    size_t cap;
    size_t len;
    int truncated;
} sbuf_t;

static void sb_put(sbuf_t *b, char ch)
{
    if (b->out == NULL) {
        return;
    }
    if (b->len + 1 < b->cap) {
        b->out[b->len++] = ch;
    } else {
        b->truncated = 1;
    }
}

static void sb_utf8(sbuf_t *b, uint32_t cp)
{
    if (cp < 0x80) {
        sb_put(b, (char)cp);
    } else if (cp < 0x800) {
        sb_put(b, (char)(0xc0 | cp >> 6));
        sb_put(b, (char)(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
        sb_put(b, (char)(0xe0 | cp >> 12));
        sb_put(b, (char)(0x80 | ((cp >> 6) & 0x3f)));
        sb_put(b, (char)(0x80 | (cp & 0x3f)));
    } else {
        sb_put(b, (char)(0xf0 | cp >> 18));
        sb_put(b, (char)(0x80 | ((cp >> 12) & 0x3f)));
        sb_put(b, (char)(0x80 | ((cp >> 6) & 0x3f)));
        sb_put(b, (char)(0x80 | (cp & 0x3f)));
    }
}

// Parses a string at c (which must be at the opening quote) into b (may have
// out NULL to only validate).
static int parse_string(cur_t *c, sbuf_t *b)
{
    if (c->i >= c->n || c->s[c->i] != '"') {
        return -1;
    }
    c->i++;
    while (c->i < c->n) {
        unsigned char ch = (unsigned char)c->s[c->i++];
        if (ch == '"') {
            if (b->out) {
                b->out[b->len] = 0;
            }
            return 0;
        }
        if (ch < 0x20) {
            return -1;
        }
        if (ch != '\\') {
            sb_put(b, (char)ch);
            continue;
        }
        if (c->i >= c->n) {
            return -1;
        }
        char e = c->s[c->i++];
        switch (e) {
        case '"': sb_put(b, '"'); break;
        case '\\': sb_put(b, '\\'); break;
        case '/': sb_put(b, '/'); break;
        case 'b': sb_put(b, '\b'); break;
        case 'f': sb_put(b, '\f'); break;
        case 'n': sb_put(b, '\n'); break;
        case 'r': sb_put(b, '\r'); break;
        case 't': sb_put(b, '\t'); break;
        case 'u': {
            uint32_t cp;
            if (read_hex4(c, &cp) < 0) {
                return -1;
            }
            if (cp >= 0xd800 && cp < 0xdc00) {
                uint32_t lo;
                if (c->n - c->i >= 6 && c->s[c->i] == '\\' && c->s[c->i + 1] == 'u') {
                    c->i += 2;
                    if (read_hex4(c, &lo) < 0) {
                        return -1;
                    }
                    if (lo >= 0xdc00 && lo < 0xe000) {
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                    } else {
                        cp = 0xfffd;
                    }
                } else {
                    cp = 0xfffd;
                }
            } else if (cp >= 0xdc00 && cp < 0xe000) {
                cp = 0xfffd;
            }
            sb_utf8(b, cp);
            break;
        }
        default:
            return -1;
        }
    }
    return -1;
}

static int parse_number(cur_t *c, double *out)
{
    size_t start = c->i;
    if (c->i < c->n && c->s[c->i] == '-') {
        c->i++;
    }
    if (c->i >= c->n) {
        return -1;
    }
    if (c->s[c->i] == '0') {
        c->i++;
    } else if (c->s[c->i] >= '1' && c->s[c->i] <= '9') {
        while (c->i < c->n && c->s[c->i] >= '0' && c->s[c->i] <= '9') {
            c->i++;
        }
    } else {
        return -1;
    }
    if (c->i < c->n && c->s[c->i] == '.') {
        c->i++;
        size_t d = c->i;
        while (c->i < c->n && c->s[c->i] >= '0' && c->s[c->i] <= '9') {
            c->i++;
        }
        if (c->i == d) {
            return -1;
        }
    }
    if (c->i < c->n && (c->s[c->i] == 'e' || c->s[c->i] == 'E')) {
        c->i++;
        if (c->i < c->n && (c->s[c->i] == '+' || c->s[c->i] == '-')) {
            c->i++;
        }
        size_t d = c->i;
        while (c->i < c->n && c->s[c->i] >= '0' && c->s[c->i] <= '9') {
            c->i++;
        }
        if (c->i == d) {
            return -1;
        }
    }
    char tmp[64];
    size_t len = c->i - start;
    if (len >= sizeof(tmp)) {
        len = sizeof(tmp) - 1; // only the value is approximate then
    }
    memcpy(tmp, c->s + start, len);
    tmp[len] = 0;
    *out = strtod(tmp, NULL);
    return 0;
}

static int match_word(cur_t *c, const char *w)
{
    size_t l = strlen(w);
    if (c->n - c->i < l || memcmp(c->s + c->i, w, l) != 0) {
        return -1;
    }
    c->i += l;
    return 0;
}

// Validates and skips any value.
static int skip_value(cur_t *c, int depth)
{
    if (depth > UB_JSON_MAX_DEPTH) {
        return -1;
    }
    skip_ws(c);
    if (c->i >= c->n) {
        return -1;
    }
    char ch = c->s[c->i];
    if (ch == '"') {
        sbuf_t b = {0};
        return parse_string(c, &b);
    }
    if (ch == '{' || ch == '[') {
        char close = ch == '{' ? '}' : ']';
        c->i++;
        skip_ws(c);
        if (c->i < c->n && c->s[c->i] == close) {
            c->i++;
            return 0;
        }
        for (;;) {
            if (ch == '{') {
                skip_ws(c);
                sbuf_t b = {0};
                if (parse_string(c, &b) < 0) {
                    return -1;
                }
                skip_ws(c);
                if (c->i >= c->n || c->s[c->i] != ':') {
                    return -1;
                }
                c->i++;
            }
            if (skip_value(c, depth + 1) < 0) {
                return -1;
            }
            skip_ws(c);
            if (c->i >= c->n) {
                return -1;
            }
            if (c->s[c->i] == ',') {
                c->i++;
                continue;
            }
            if (c->s[c->i] == close) {
                c->i++;
                return 0;
            }
            return -1;
        }
    }
    if (ch == 't') {
        return match_word(c, "true");
    }
    if (ch == 'f') {
        return match_word(c, "false");
    }
    if (ch == 'n') {
        return match_word(c, "null");
    }
    double d;
    return parse_number(c, &d);
}

int ub_json_parse_object(const char *s, size_t n, ub_json_member_fn fn, void *arg)
{
    cur_t c = {s, n, 0};
    char key[UB_JSON_MAX_KEY];
    char str[UB_JSON_MAX_STR];
    skip_ws(&c);
    if (c.i >= c.n || c.s[c.i] != '{') {
        return -1;
    }
    c.i++;
    skip_ws(&c);
    if (c.i < c.n && c.s[c.i] == '}') {
        c.i++;
        goto end;
    }
    for (;;) {
        skip_ws(&c);
        sbuf_t kb = {key, sizeof(key), 0, 0};
        if (parse_string(&c, &kb) < 0) {
            return -1;
        }
        skip_ws(&c);
        if (c.i >= c.n || c.s[c.i] != ':') {
            return -1;
        }
        c.i++;
        skip_ws(&c);
        if (c.i >= c.n) {
            return -1;
        }
        ub_json_value_t v = {0};
        char ch = c.s[c.i];
        if (ch == '"') {
            sbuf_t vb = {str, sizeof(str), 0, 0};
            if (parse_string(&c, &vb) < 0) {
                return -1;
            }
            v.type = UB_JSON_STRING;
            v.str = str;
            v.str_len = vb.len;
            v.truncated = vb.truncated;
        } else if (ch == '{' || ch == '[') {
            if (skip_value(&c, 1) < 0) {
                return -1;
            }
            v.type = ch == '{' ? UB_JSON_OBJECT : UB_JSON_ARRAY;
        } else if (ch == 't' || ch == 'f') {
            if (match_word(&c, ch == 't' ? "true" : "false") < 0) {
                return -1;
            }
            v.type = UB_JSON_BOOL;
            v.boolean = ch == 't';
        } else if (ch == 'n') {
            if (match_word(&c, "null") < 0) {
                return -1;
            }
            v.type = UB_JSON_NULL;
        } else {
            if (parse_number(&c, &v.num) < 0) {
                return -1;
            }
            v.type = UB_JSON_NUMBER;
        }
        if (kb.truncated) {
            // A key this long is none of ours: ignore the member.
        } else if (fn) {
            int r = fn(arg, key, &v);
            if (r != 0) {
                return r;
            }
        }
        skip_ws(&c);
        if (c.i >= c.n) {
            return -1;
        }
        if (c.s[c.i] == ',') {
            c.i++;
            continue;
        }
        if (c.s[c.i] == '}') {
            c.i++;
            break;
        }
        return -1;
    }
end:
    skip_ws(&c);
    return c.i == c.n ? 0 : -1;
}

void ub_jw_init(ub_jw_t *w, char *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->overflow = cap == 0;
}

static void jw_put(ub_jw_t *w, char ch)
{
    if (w->len + 1 < w->cap) {
        w->buf[w->len++] = ch;
    } else {
        w->overflow = 1;
    }
}

void ub_jw_raw(ub_jw_t *w, const char *s)
{
    while (*s) {
        jw_put(w, *s++);
    }
}

void ub_jw_str(ub_jw_t *w, const char *s)
{
    static const char hex[] = "0123456789abcdef";
    jw_put(w, '"');
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') {
            jw_put(w, '\\');
            jw_put(w, (char)ch);
        } else if (ch == '\n') {
            ub_jw_raw(w, "\\n");
        } else if (ch == '\r') {
            ub_jw_raw(w, "\\r");
        } else if (ch == '\t') {
            ub_jw_raw(w, "\\t");
        } else if (ch < 0x20 || ch == '<' || ch == '>' || ch == '&') {
            // Go escapes <, > and & too; matching it keeps output identical.
            ub_jw_raw(w, "\\u00");
            jw_put(w, hex[ch >> 4]);
            jw_put(w, hex[ch & 15]);
        } else {
            jw_put(w, (char)ch);
        }
    }
    jw_put(w, '"');
}

void ub_jw_key(ub_jw_t *w, int *first, const char *key)
{
    if (!*first) {
        jw_put(w, ',');
    }
    *first = 0;
    ub_jw_str(w, key);
    jw_put(w, ':');
}

void ub_jw_int(ub_jw_t *w, long v)
{
    char tmp[24];
    snprintf(tmp, sizeof(tmp), "%ld", v);
    ub_jw_raw(w, tmp);
}

int ub_jw_end(ub_jw_t *w)
{
    if (w->cap > 0) {
        w->buf[w->len < w->cap ? w->len : w->cap - 1] = 0;
    }
    return w->overflow ? -1 : (int)w->len;
}
