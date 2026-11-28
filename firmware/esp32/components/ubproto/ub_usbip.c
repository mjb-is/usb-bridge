// USB/IP message encoding and decoding. See ub_usbip.h and PROTOCOL.md.
#include "ub_usbip.h"

#include <string.h>

int ub_op_header_encode(uint8_t *out, size_t cap, uint16_t code, uint32_t status)
{
    if (cap < UB_OP_HEADER_SIZE) {
        return UB_ERR_SPACE;
    }
    ub_put16(out, UB_USBIP_VERSION);
    ub_put16(out + 2, code);
    ub_put32(out + 4, status);
    return UB_OP_HEADER_SIZE;
}

int ub_op_header_decode(const uint8_t *in, size_t len, ub_op_header_t *h)
{
    if (len < UB_OP_HEADER_SIZE) {
        return UB_ERR_SHORT;
    }
    h->version = ub_get16(in);
    h->code = ub_get16(in + 2);
    h->status = ub_get32(in + 4);
    return UB_OP_HEADER_SIZE;
}

// Copies s into a NUL padded field, keeping a terminating NUL like the C tools.
static int put_string(uint8_t *dst, size_t size, const char *s)
{
    size_t n = strnlen(s, size);
    if (n >= size) {
        return UB_ERR_RANGE;
    }
    memset(dst, 0, size);
    memcpy(dst, s, n);
    return UB_OK;
}

static void get_string(char *dst, const uint8_t *src, size_t size)
{
    size_t n = 0;
    while (n < size && src[n] != 0) {
        n++;
    }
    if (n == size) {
        n = size - 1; // a field without NUL: keep what fits
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

int ub_device_encode(uint8_t *out, size_t cap, const ub_usb_device_t *d)
{
    if (cap < UB_DEVICE_SIZE) {
        return UB_ERR_SPACE;
    }
    if (put_string(out, UB_PATH_SIZE, d->path) != UB_OK ||
        put_string(out + UB_PATH_SIZE, UB_BUSID_SIZE, d->busid) != UB_OK) {
        return UB_ERR_RANGE;
    }
    uint8_t *p = out + UB_PATH_SIZE + UB_BUSID_SIZE;
    ub_put32(p, d->busnum);
    ub_put32(p + 4, d->devnum);
    ub_put32(p + 8, d->speed);
    ub_put16(p + 12, d->id_vendor);
    ub_put16(p + 14, d->id_product);
    ub_put16(p + 16, d->bcd_device);
    p[18] = d->dev_class;
    p[19] = d->dev_subclass;
    p[20] = d->dev_protocol;
    p[21] = d->config_value;
    p[22] = d->num_configs;
    p[23] = d->num_interfaces;
    return UB_DEVICE_SIZE;
}

int ub_device_decode(const uint8_t *in, size_t len, ub_usb_device_t *d)
{
    if (len < UB_DEVICE_SIZE) {
        return UB_ERR_SHORT;
    }
    memset(d, 0, sizeof(*d));
    get_string(d->path, in, UB_PATH_SIZE);
    get_string(d->busid, in + UB_PATH_SIZE, UB_BUSID_SIZE);
    const uint8_t *p = in + UB_PATH_SIZE + UB_BUSID_SIZE;
    d->busnum = ub_get32(p);
    d->devnum = ub_get32(p + 4);
    d->speed = ub_get32(p + 8);
    d->id_vendor = ub_get16(p + 12);
    d->id_product = ub_get16(p + 14);
    d->bcd_device = ub_get16(p + 16);
    d->dev_class = p[18];
    d->dev_subclass = p[19];
    d->dev_protocol = p[20];
    d->config_value = p[21];
    d->num_configs = p[22];
    d->num_interfaces = p[23];
    return UB_DEVICE_SIZE;
}

static int num_ifaces(const ub_usb_device_t *d)
{
    return d->num_interfaces > UB_MAX_INTERFACES ? UB_MAX_INTERFACES : d->num_interfaces;
}

size_t ub_rep_devlist_size(const ub_usb_device_t *devs, int n)
{
    size_t sz = UB_OP_HEADER_SIZE + 4;
    for (int i = 0; i < n; i++) {
        sz += UB_DEVICE_SIZE + (size_t)num_ifaces(&devs[i]) * UB_INTERFACE_SIZE;
    }
    return sz;
}

int ub_rep_devlist_encode(uint8_t *out, size_t cap, const ub_usb_device_t *devs, int n)
{
    if (n < 0 || n > UB_MAX_DEVICES) {
        return UB_ERR_RANGE;
    }
    size_t need = ub_rep_devlist_size(devs, n);
    if (cap < need) {
        return UB_ERR_SPACE;
    }
    size_t o = (size_t)ub_op_header_encode(out, cap, UB_OP_REP_DEVLIST, UB_ST_OK);
    ub_put32(out + o, (uint32_t)n);
    o += 4;
    for (int i = 0; i < n; i++) {
        ub_usb_device_t d = devs[i];
        d.num_interfaces = (uint8_t)num_ifaces(&devs[i]);
        int r = ub_device_encode(out + o, cap - o, &d);
        if (r < 0) {
            return r;
        }
        o += (size_t)r;
        for (int j = 0; j < d.num_interfaces; j++) {
            out[o++] = d.interfaces[j].cls;
            out[o++] = d.interfaces[j].subcls;
            out[o++] = d.interfaces[j].proto;
            out[o++] = 0;
        }
    }
    return (int)o;
}

int ub_rep_devlist_decode(const uint8_t *in, size_t len, ub_usb_device_t *devs, int max, int *n)
{
    ub_op_header_t h;
    int r = ub_op_header_decode(in, len, &h);
    if (r < 0) {
        return r;
    }
    if (h.code != UB_OP_REP_DEVLIST || h.status != UB_ST_OK) {
        return UB_ERR_PROTO;
    }
    if (len < UB_OP_HEADER_SIZE + 4) {
        return UB_ERR_SHORT;
    }
    uint32_t count = ub_get32(in + UB_OP_HEADER_SIZE);
    if (count > UB_MAX_DEVICES || (int)count > max) {
        return UB_ERR_RANGE;
    }
    size_t o = UB_OP_HEADER_SIZE + 4;
    for (uint32_t i = 0; i < count; i++) {
        r = ub_device_decode(in + o, len - o, &devs[i]);
        if (r < 0) {
            return r;
        }
        o += (size_t)r;
        if (devs[i].num_interfaces > UB_MAX_INTERFACES) {
            return UB_ERR_RANGE;
        }
        for (int j = 0; j < devs[i].num_interfaces; j++) {
            if (len - o < UB_INTERFACE_SIZE) {
                return UB_ERR_SHORT;
            }
            devs[i].interfaces[j].cls = in[o];
            devs[i].interfaces[j].subcls = in[o + 1];
            devs[i].interfaces[j].proto = in[o + 2];
            o += UB_INTERFACE_SIZE;
        }
    }
    *n = (int)count;
    return (int)o;
}

int ub_req_import_encode(uint8_t *out, size_t cap, const char *busid)
{
    if (cap < UB_OP_HEADER_SIZE + UB_BUSID_SIZE) {
        return UB_ERR_SPACE;
    }
    ub_op_header_encode(out, cap, UB_OP_REQ_IMPORT, UB_ST_OK);
    if (put_string(out + UB_OP_HEADER_SIZE, UB_BUSID_SIZE, busid) != UB_OK) {
        return UB_ERR_RANGE;
    }
    return UB_OP_HEADER_SIZE + UB_BUSID_SIZE;
}

int ub_req_import_decode(const uint8_t *in, size_t len, char busid[UB_BUSID_SIZE])
{
    ub_op_header_t h;
    int r = ub_op_header_decode(in, len, &h);
    if (r < 0) {
        return r;
    }
    if (h.code != UB_OP_REQ_IMPORT) {
        return UB_ERR_PROTO;
    }
    if (len < UB_OP_HEADER_SIZE + UB_BUSID_SIZE) {
        return UB_ERR_SHORT;
    }
    get_string(busid, in + UB_OP_HEADER_SIZE, UB_BUSID_SIZE);
    return UB_OP_HEADER_SIZE + UB_BUSID_SIZE;
}

int ub_rep_import_encode(uint8_t *out, size_t cap, uint32_t status, const ub_usb_device_t *d)
{
    size_t need = UB_OP_HEADER_SIZE + (status == UB_ST_OK ? UB_DEVICE_SIZE : 0);
    if (cap < need) {
        return UB_ERR_SPACE;
    }
    if (status == UB_ST_OK && d == NULL) {
        return UB_ERR_RANGE;
    }
    ub_op_header_encode(out, cap, UB_OP_REP_IMPORT, status);
    if (status == UB_ST_OK) {
        int r = ub_device_encode(out + UB_OP_HEADER_SIZE, cap - UB_OP_HEADER_SIZE, d);
        if (r < 0) {
            return r;
        }
    }
    return (int)need;
}

int ub_urb_header_encode(uint8_t *out, size_t cap, const ub_urb_header_t *h)
{
    if (cap < UB_URB_HEADER_SIZE) {
        return UB_ERR_SPACE;
    }
    memset(out, 0, UB_URB_HEADER_SIZE);
    ub_put32(out, h->command);
    ub_put32(out + 4, h->seqnum);
    ub_put32(out + 8, h->devid);
    ub_put32(out + 12, h->direction);
    ub_put32(out + 16, h->ep);
    uint8_t *p = out + 20;
    switch (h->command) {
    case UB_CMD_SUBMIT:
        ub_put32(p, h->u.submit.transfer_flags);
        ub_put32(p + 4, (uint32_t)h->u.submit.transfer_buffer_length);
        ub_put32(p + 8, (uint32_t)h->u.submit.start_frame);
        ub_put32(p + 12, (uint32_t)h->u.submit.number_of_packets);
        ub_put32(p + 16, (uint32_t)h->u.submit.interval);
        memcpy(p + 20, h->u.submit.setup, 8);
        break;
    case UB_RET_SUBMIT:
        ub_put32(p, (uint32_t)h->u.ret_submit.status);
        ub_put32(p + 4, (uint32_t)h->u.ret_submit.actual_length);
        ub_put32(p + 8, (uint32_t)h->u.ret_submit.start_frame);
        ub_put32(p + 12, (uint32_t)h->u.ret_submit.number_of_packets);
        ub_put32(p + 16, (uint32_t)h->u.ret_submit.error_count);
        break;
    case UB_CMD_UNLINK:
        ub_put32(p, h->u.unlink.seqnum);
        break;
    case UB_RET_UNLINK:
        ub_put32(p, (uint32_t)h->u.ret_unlink.status);
        break;
    default:
        return UB_ERR_PROTO;
    }
    return UB_URB_HEADER_SIZE;
}

int ub_urb_header_decode(const uint8_t *in, size_t len, ub_urb_header_t *h)
{
    if (len < UB_URB_HEADER_SIZE) {
        return UB_ERR_SHORT;
    }
    memset(h, 0, sizeof(*h));
    h->command = ub_get32(in);
    h->seqnum = ub_get32(in + 4);
    h->devid = ub_get32(in + 8);
    h->direction = ub_get32(in + 12);
    h->ep = ub_get32(in + 16);
    const uint8_t *p = in + 20;
    switch (h->command) {
    case UB_CMD_SUBMIT:
        h->u.submit.transfer_flags = ub_get32(p);
        h->u.submit.transfer_buffer_length = (int32_t)ub_get32(p + 4);
        h->u.submit.start_frame = (int32_t)ub_get32(p + 8);
        h->u.submit.number_of_packets = (int32_t)ub_get32(p + 12);
        h->u.submit.interval = (int32_t)ub_get32(p + 16);
        memcpy(h->u.submit.setup, p + 20, 8);
        break;
    case UB_RET_SUBMIT:
        h->u.ret_submit.status = (int32_t)ub_get32(p);
        h->u.ret_submit.actual_length = (int32_t)ub_get32(p + 4);
        h->u.ret_submit.start_frame = (int32_t)ub_get32(p + 8);
        h->u.ret_submit.number_of_packets = (int32_t)ub_get32(p + 12);
        h->u.ret_submit.error_count = (int32_t)ub_get32(p + 16);
        break;
    case UB_CMD_UNLINK:
        h->u.unlink.seqnum = ub_get32(p);
        break;
    case UB_RET_UNLINK:
        h->u.ret_unlink.status = (int32_t)ub_get32(p);
        break;
    default:
        return UB_ERR_PROTO;
    }
    return UB_URB_HEADER_SIZE;
}

int ub_iso_desc_encode(uint8_t *out, size_t cap, const ub_iso_desc_t *d)
{
    if (cap < UB_ISO_DESC_SIZE) {
        return UB_ERR_SPACE;
    }
    ub_put32(out, d->offset);
    ub_put32(out + 4, d->length);
    ub_put32(out + 8, d->actual_length);
    ub_put32(out + 12, (uint32_t)d->status);
    return UB_ISO_DESC_SIZE;
}

int ub_iso_desc_decode(const uint8_t *in, size_t len, ub_iso_desc_t *d)
{
    if (len < UB_ISO_DESC_SIZE) {
        return UB_ERR_SHORT;
    }
    d->offset = ub_get32(in);
    d->length = ub_get32(in + 4);
    d->actual_length = ub_get32(in + 8);
    d->status = (int32_t)ub_get32(in + 12);
    return UB_ISO_DESC_SIZE;
}
