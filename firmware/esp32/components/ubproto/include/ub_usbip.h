// USB/IP message encoding and decoding, server side, matching
// internal/usbip in the Go node and the Linux usbip stub. All multi byte
// fields are big endian on the wire. See PROTOCOL.md section 6.
//
// Every function works on caller supplied buffers and checks bounds. Decoders
// return UB_ERR_SHORT when more bytes are needed, so they can be driven from
// a stream.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Return codes (negative). Non negative values are byte counts.
#define UB_OK 0
#define UB_ERR_SHORT (-1)  // need more input
#define UB_ERR_PROTO (-2)  // malformed or unexpected message
#define UB_ERR_SPACE (-3)  // output buffer too small
#define UB_ERR_RANGE (-4)  // a field is out of the allowed range
#define UB_ERR_IO (-5)     // the transport failed
#define UB_ERR_NOMEM (-6)

#define UB_USBIP_VERSION 0x0111

// Op codes.
#define UB_OP_REQ_DEVLIST 0x8005
#define UB_OP_REP_DEVLIST 0x0005
#define UB_OP_REQ_IMPORT 0x8003
#define UB_OP_REP_IMPORT 0x0003

// Op status codes.
#define UB_ST_OK 0
#define UB_ST_NA 1
#define UB_ST_DEV_BUSY 2
#define UB_ST_DEV_ERR 3
#define UB_ST_NODEV 4
#define UB_ST_ERROR 5

// Speeds (kernel enum usb_device_speed).
#define UB_SPEED_UNKNOWN 0
#define UB_SPEED_LOW 1
#define UB_SPEED_FULL 2
#define UB_SPEED_HIGH 3

// URB commands.
#define UB_CMD_SUBMIT 1
#define UB_CMD_UNLINK 2
#define UB_RET_SUBMIT 3
#define UB_RET_UNLINK 4

#define UB_DIR_OUT 0
#define UB_DIR_IN 1

// Linux URB transfer flags.
#define UB_URB_SHORT_NOT_OK 0x0001
#define UB_URB_ISO_ASAP 0x0002
#define UB_URB_ZERO_PACKET 0x0040
#define UB_URB_DIR_IN 0x0200

// Linux errno values used in URB status fields. These are the Linux
// numbers, not the C library's: newlib differs (EOVERFLOW is 139 there).
#define UB_LINUX_ENOENT 2
#define UB_LINUX_ENOMEM 12
#define UB_LINUX_EXDEV 18      // an isochronous packet that was not sent or received in its frame
#define UB_LINUX_ENODEV 19
#define UB_LINUX_EINVAL 22
#define UB_LINUX_ENOSPC 28     // no room for the endpoint's bandwidth
#define UB_LINUX_EPIPE 32
#define UB_LINUX_ETIME 62
#define UB_LINUX_EPROTO 71
#define UB_LINUX_EOVERFLOW 75
#define UB_LINUX_EMSGSIZE 90
#define UB_LINUX_ECONNRESET 104
#define UB_LINUX_ESHUTDOWN 108
#define UB_LINUX_EREMOTEIO 121

// Sizes.
#define UB_OP_HEADER_SIZE 8
#define UB_PATH_SIZE 256
#define UB_BUSID_SIZE 32
#define UB_DEVICE_SIZE 312
#define UB_INTERFACE_SIZE 4
#define UB_URB_HEADER_SIZE 48
#define UB_ISO_DESC_SIZE 16

// Bounds the firmware enforces on input.
#define UB_MAX_INTERFACES 32
#define UB_MAX_DEVICES 1024        // in a device list (same as the Go reader)
// transfer_buffer_length: Linux usb-storage sends up to 120 KiB per URB.
#define UB_MAX_TRANSFER (256 * 1024)
#define UB_MAX_ISO_PACKETS 256

typedef struct {
    uint16_t version;
    uint16_t code;
    uint32_t status;
} ub_op_header_t;

typedef struct {
    uint8_t cls, subcls, proto;
} ub_interface_t;

// usbip_usb_device plus its interfaces.
typedef struct {
    char path[UB_PATH_SIZE];
    char busid[UB_BUSID_SIZE];
    uint32_t busnum, devnum, speed;
    uint16_t id_vendor, id_product, bcd_device;
    uint8_t dev_class, dev_subclass, dev_protocol;
    uint8_t config_value, num_configs, num_interfaces;
    ub_interface_t interfaces[UB_MAX_INTERFACES];
} ub_usb_device_t;

static inline uint32_t ub_devid(const ub_usb_device_t *d) { return d->busnum << 16 | (d->devnum & 0xffff); }

// ---- op messages ----

int ub_op_header_encode(uint8_t *out, size_t cap, uint16_t code, uint32_t status);
int ub_op_header_decode(const uint8_t *in, size_t len, ub_op_header_t *h);

// The fixed 312 byte record. Strings that would not leave a NUL are refused.
int ub_device_encode(uint8_t *out, size_t cap, const ub_usb_device_t *d);
int ub_device_decode(const uint8_t *in, size_t len, ub_usb_device_t *d);

// OP_REP_DEVLIST: header, count, records and interfaces. num_interfaces in
// the record is taken from d->num_interfaces (bounded by UB_MAX_INTERFACES).
size_t ub_rep_devlist_size(const ub_usb_device_t *devs, int n);
int ub_rep_devlist_encode(uint8_t *out, size_t cap, const ub_usb_device_t *devs, int n);
// Decodes a whole OP_REP_DEVLIST including its header (for tests and tools).
int ub_rep_devlist_decode(const uint8_t *in, size_t len, ub_usb_device_t *devs, int max, int *n);

// OP_REQ_IMPORT including its header: 40 bytes.
int ub_req_import_encode(uint8_t *out, size_t cap, const char *busid);
// Decodes the 40 byte request; busid gets a NUL terminated copy.
int ub_req_import_decode(const uint8_t *in, size_t len, char busid[UB_BUSID_SIZE]);
// OP_REP_IMPORT: 8 bytes, or 320 with the record when status is UB_ST_OK.
int ub_rep_import_encode(uint8_t *out, size_t cap, uint32_t status, const ub_usb_device_t *d);

// ---- URB messages ----

typedef struct {
    uint32_t command, seqnum, devid, direction, ep;
    union {
        struct {
            uint32_t transfer_flags;
            int32_t transfer_buffer_length, start_frame, number_of_packets, interval;
            uint8_t setup[8];
        } submit;
        struct {
            int32_t status, actual_length, start_frame, number_of_packets, error_count;
        } ret_submit;
        struct {
            uint32_t seqnum;
        } unlink;
        struct {
            int32_t status;
        } ret_unlink;
    } u;
} ub_urb_header_t;

typedef struct {
    uint32_t offset, length, actual_length;
    int32_t status;
} ub_iso_desc_t;

// Encodes 48 bytes. Unknown commands are refused.
int ub_urb_header_encode(uint8_t *out, size_t cap, const ub_urb_header_t *h);
// Decodes 48 bytes. Only checks the command is 1 to 4; the session checks
// the rest (devid, ep, direction, lengths).
int ub_urb_header_decode(const uint8_t *in, size_t len, ub_urb_header_t *h);

int ub_iso_desc_encode(uint8_t *out, size_t cap, const ub_iso_desc_t *d);
int ub_iso_desc_decode(const uint8_t *in, size_t len, ub_iso_desc_t *d);

// Big endian helpers.
static inline void ub_put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = (uint8_t)v; }
static inline void ub_put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24; p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline uint16_t ub_get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t ub_get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

#ifdef __cplusplus
}
#endif
