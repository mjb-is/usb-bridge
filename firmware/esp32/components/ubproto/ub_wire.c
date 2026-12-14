// Hello and reply lines, see ub_wire.h.
#include "ub_wire.h"

#include <stdio.h>
#include <string.h>

#include "ub_json.h"

// Copies a JSON string value into dst, failing when it does not fit.
static int take_str(char *dst, size_t cap, const ub_json_value_t *v)
{
    if (v->type == UB_JSON_NULL) {
        dst[0] = 0;
        return 0;
    }
    if (v->type != UB_JSON_STRING || v->truncated || v->str_len >= cap) {
        return -1;
    }
    memcpy(dst, v->str, v->str_len + 1);
    return 0;
}

static int hello_member(void *arg, const char *key, const ub_json_value_t *v)
{
    ub_hello_t *h = arg;
    if (strcmp(key, "v") == 0) {
        if (v->type != UB_JSON_NUMBER || v->num < -2147483648.0 || v->num > 2147483647.0 ||
            v->num != (double)(int)v->num) {
            return -1;
        }
        h->v = (int)v->num;
    } else if (strcmp(key, "op") == 0) {
        return take_str(h->op, sizeof(h->op), v);
    } else if (strcmp(key, "name") == 0) {
        return take_str(h->name, sizeof(h->name), v);
    } else if (strcmp(key, "proof") == 0) {
        return take_str(h->proof, sizeof(h->proof), v);
    } else if (strcmp(key, "device") == 0) {
        return take_str(h->device, sizeof(h->device), v);
    } else if (strcmp(key, "mode") == 0) {
        return take_str(h->mode, sizeof(h->mode), v);
    }
    return 0;
}

int ub_hello_parse(const char *line, size_t n, ub_hello_t *h)
{
    memset(h, 0, sizeof(*h));
    return ub_json_parse_object(line, n, hello_member, h) == 0 ? 0 : -1;
}

static int reply_member(void *arg, const char *key, const ub_json_value_t *v)
{
    ub_reply_t *r = arg;
    if (strcmp(key, "ok") == 0) {
        if (v->type != UB_JSON_BOOL) {
            return -1;
        }
        r->ok = v->boolean;
    } else if (strcmp(key, "err") == 0) {
        if (v->type != UB_JSON_STRING) {
            return v->type == UB_JSON_NULL ? 0 : -1;
        }
        // Error text is for people: keep what fits.
        snprintf(r->err, sizeof(r->err), "%s", v->str);
    } else if (strcmp(key, "name") == 0) {
        return take_str(r->name, sizeof(r->name), v);
    } else if (strcmp(key, "proof") == 0) {
        return take_str(r->proof, sizeof(r->proof), v);
    }
    return 0;
}

int ub_reply_parse(const char *line, size_t n, ub_reply_t *r)
{
    memset(r, 0, sizeof(*r));
    return ub_json_parse_object(line, n, reply_member, r) == 0 ? 0 : -1;
}

static int finish_line(ub_jw_t *w)
{
    ub_jw_raw(w, "}\n");
    return ub_jw_end(w);
}

// A board only shares its own devices and never uses a peer's: say so, so the
// peer does not offer to pair both ways.
static void say_role(ub_jw_t *w, int *first)
{
    ub_jw_key(w, first, "role");
    ub_jw_str(w, "shares");
}

int ub_hello_encode(char *out, size_t cap, const char *op, const char *name, const char *proof)
{
    ub_jw_t w;
    ub_jw_init(&w, out, cap);
    ub_jw_raw(&w, "{\"v\":");
    ub_jw_int(&w, UB_WIRE_VERSION);
    int first = 0;
    ub_jw_key(&w, &first, "op");
    ub_jw_str(&w, op);
    if (name && *name) {
        ub_jw_key(&w, &first, "name");
        ub_jw_str(&w, name);
    }
    if (proof && *proof) {
        ub_jw_key(&w, &first, "proof");
        ub_jw_str(&w, proof);
    }
    say_role(&w, &first);
    return finish_line(&w);
}

static void reply_head(ub_jw_t *w, int *first, int ok, const char *err, const char *name)
{
    ub_jw_raw(w, "{");
    ub_jw_key(w, first, "ok");
    ub_jw_raw(w, ok ? "true" : "false");
    if (err && *err) {
        ub_jw_key(w, first, "err");
        ub_jw_str(w, err);
    }
    if (name && *name) {
        ub_jw_key(w, first, "name");
        ub_jw_str(w, name);
    }
}

int ub_reply_encode(char *out, size_t cap, int ok, const char *err, const char *name)
{
    ub_jw_t w;
    ub_jw_init(&w, out, cap);
    int first = 1;
    reply_head(&w, &first, ok, err, name);
    return finish_line(&w);
}

int ub_reply_pair_encode(char *out, size_t cap, const char *name, const char *proof)
{
    ub_jw_t w;
    ub_jw_init(&w, out, cap);
    int first = 1;
    reply_head(&w, &first, 1, NULL, name);
    say_role(&w, &first);
    ub_jw_key(&w, &first, "proof");
    ub_jw_str(&w, proof);
    return finish_line(&w);
}

static void hex4(char *out, unsigned v) { snprintf(out, 5, "%04x", v & 0xffff); }

void ub_device_base_key(const ub_devinfo_t *d, char *out, size_t cap)
{
    if (d->serial[0]) {
        snprintf(out, cap, "%04x:%04x:%s", d->dev.id_vendor, d->dev.id_product, d->serial);
    } else {
        snprintf(out, cap, "%04x:%04x", d->dev.id_vendor, d->dev.id_product);
    }
}

void ub_device_key(const ub_devinfo_t *d, char *out, size_t cap)
{
    if (d->twin && !d->serial[0]) {
        snprintf(out, cap, "%04x:%04x@%s", d->dev.id_vendor, d->dev.id_product, d->dev.busid);
    } else {
        ub_device_base_key(d, out, cap);
    }
}

const char *ub_class_text(const ub_usb_device_t *d)
{
    unsigned c = d->dev_class;
    if (c == 0 && d->num_interfaces > 0) {
        c = d->interfaces[0].cls;
    }
    switch (c) {
    case 0x01: return "audio";
    case 0x02:
    case 0x0a: return "comms";
    case 0x03: return "hid";
    case 0x06: return "imaging";
    case 0x07: return "printer";
    case 0x08: return "storage";
    case 0x09: return "hub";
    case 0x0e: return "video";
    case 0xe0: return "wireless";
    case 0xff: return "vendor";
    }
    return "";
}

static void opt_str(ub_jw_t *w, int *first, const char *key, const char *v)
{
    if (v && *v) {
        ub_jw_key(w, first, key);
        ub_jw_str(w, v);
    }
}

int ub_reply_list_encode(char *out, size_t cap, const char *name, const ub_wire_device_t *devs, int n)
{
    ub_jw_t w;
    ub_jw_init(&w, out, cap);
    int first = 1;
    reply_head(&w, &first, 1, NULL, name);
    say_role(&w, &first);
    if (n > 0) {
        ub_jw_key(&w, &first, "devices");
        ub_jw_raw(&w, "[");
        for (int i = 0; i < n; i++) {
            const ub_wire_device_t *e = &devs[i];
            char key[128] = "", vid[5] = "", pid[5] = "";
            const char *busid = "";
            if (e->info) {
                ub_device_key(e->info, key, sizeof(key));
                hex4(vid, e->info->dev.id_vendor);
                hex4(pid, e->info->dev.id_product);
                busid = e->info->dev.busid;
            } else if (e->share_key) {
                snprintf(key, sizeof(key), "%s", e->share_key);
            }
            if (i > 0) {
                ub_jw_raw(&w, ",");
            }
            int f = 1;
            ub_jw_raw(&w, "{");
            ub_jw_key(&w, &f, "busid");
            ub_jw_str(&w, busid);
            ub_jw_key(&w, &f, "key");
            ub_jw_str(&w, key);
            ub_jw_key(&w, &f, "vid");
            ub_jw_str(&w, vid);
            ub_jw_key(&w, &f, "pid");
            ub_jw_str(&w, pid);
            if (e->info) {
                opt_str(&w, &f, "manufacturer", e->info->manufacturer);
                opt_str(&w, &f, "product", e->info->product);
                opt_str(&w, &f, "serial", e->info->serial);
            }
            ub_jw_key(&w, &f, "speed");
            ub_jw_int(&w, e->info ? (long)e->info->dev.speed : 0);
            if (e->info) {
                opt_str(&w, &f, "class", ub_class_text(&e->info->dev));
            }
            ub_jw_key(&w, &f, "in_use");
            ub_jw_raw(&w, e->in_use && e->info ? "true" : "false");
            ub_jw_key(&w, &f, "present");
            ub_jw_raw(&w, e->info ? "true" : "false");
            if (e->in_use && e->info) {
                opt_str(&w, &f, "in_use_by", e->in_use_by);
            }
            if (e->mode) {
                opt_str(&w, &f, "mode", e->mode);
            }
            if (e->can_serial && e->info) {
                ub_jw_key(&w, &f, "modes");
                ub_jw_raw(&w, "[\"usbip\",\"serial\"]");
            }
            ub_jw_raw(&w, "}");
        }
        ub_jw_raw(&w, "]");
    }
    return finish_line(&w);
}

int ub_valid_name(const char *s)
{
    size_t n = strlen(s);
    if (n < 1 || n > UB_NAME_MAX) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (i == 0 ? !alnum : !(alnum || c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}
