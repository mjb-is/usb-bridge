# usb-bridge wire protocol, as the ESP32 firmware implements it

This is the protocol of the Go node (`internal/wire`, `internal/pairing`,
`internal/identity`, `internal/usbip`, `internal/daemon`) written down so the
C code in this directory can match it byte for byte. Where this file and the
Go code disagree, the Go code is right and this file is out of date.

The ESP32 is a **sharing node** with up to 4 paired peers, and it never
attaches devices. For each peer, either it paired with the peer (it dials
out and keeps offered connections open: reverse connect), or the peer paired
with it using a code the ESP showed on its web page (the peer dials the
ESP's listener). So the C
side implements the TLS client and server, the pairing client and server,
the `offer` loop, and the *server* half of `list` and `usbip` on both kinds
of connection.

## 1. Node identity

* Key: ECDSA on P-256 (secp256r1). Any other key type is refused by every Go
  node (`identity.CheckKey`), during the handshake on the dialling side and
  right after it on the listening side.
* Certificate: self signed X.509 v3, subject `CN=<node name>,
  O=usb-bridge node`, key usage digitalSignature, extended key usage
  serverAuth and clientAuth, basic constraints present (not a CA). The Go
  node never validates the chain, dates or names: the certificate is only a
  carrier for the public key. The ESP regenerates its certificate from the
  stored key at every boot; only the key is stored (NVS, DER).
* Fingerprint: `"sha256:" + lowercase hex(SHA-256(SubjectPublicKeyInfo DER))`.
  For P-256 the SubjectPublicKeyInfo is 91 bytes: `SEQUENCE { SEQUENCE {
  id-ecPublicKey, prime256v1 }, BIT STRING (04 || X || Y) }`. mbedTLS gives
  the same bytes from `mbedtls_pk_write_pubkey_der` (own key) and
  `mbedtls_x509_crt.pk_raw` (peer certificate).
* Short form for display: the first 16 hex digits in groups of 4, joined by
  `-` (`a63d-6d33-...`).

## 2. TLS

* TCP port 3241 by default (`config.DefaultPort`).
* TLS 1.3 only, both directions. ALPN `usb-bridge/1` (the Go server lists
  it; a client that offers no ALPN is also accepted, the ESP offers it).
* Mutual: the Go listener requires a client certificate of any kind
  (`RequireAnyClientCert`) and checks the key type and fingerprint itself.
* The dialler (here always the ESP) accepts any certificate chain but
  * refuses a peer key that is not P-256,
  * when it has a pinned fingerprint, refuses any other key ("server key
    changed").
  The pin is checked inside the handshake (mbedTLS verify callback), like
  Go's `VerifyConnection`.
* mbedTLS notes: `mbedtls_ssl_set_hostname(ssl, NULL)` must be called (3.6.3
  and later refuse a verifying client without it), and a CA chain must be
  configured for `MBEDTLS_SSL_VERIFY_REQUIRED`; the firmware passes its own
  certificate as a dummy CA and clears the "not trusted" flags in the verify
  callback after its own checks. Go sends TLS 1.3 session tickets after the
  handshake: `mbedtls_ssl_read` then returns
  `MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET`, which is not an error.
* Socket options on the Go side: TCP keepalive idle 20 s, interval 10 s, 10
  probes, TCP_USER_TIMEOUT 120 s (link timeout). The ESP sets the same
  keepalive values (lwIP supports them; it has no TCP_USER_TIMEOUT).
* Dial timeout 15 s, handshake timeout 20 s (dialler). The listener allows
  10 s from accept to the end of the hello (pre-auth limit).

## 3. Hello and reply lines

Inside TLS, before any USB/IP bytes, the client sends one JSON object
terminated by `\n` and the server answers with one. Lines are read one byte
at a time so nothing after the newline is consumed. Go bounds a line at
256 KiB; the ESP bounds lines it *reads* at 4 KiB (they are tiny).

Hello (client to server):

```
{"v":1,"op":"list"}
{"v":1,"op":"usbip"}
{"v":1,"op":"offer"}
{"v":1,"op":"pair","name":"<client node name>","proof":"<64 hex>"}
```

`v` must be 1, otherwise the reply is `{"ok":false,"err":"unsupported
protocol version N",...}`. Unknown fields are ignored on both sides (Go's
`encoding/json`).

Reply (server to client):

```
{"ok":true,"name":"<server node name>"}
{"ok":false,"err":"<text>","name":"<server node name>"}
{"ok":true,"name":"...","proof":"<64 hex>"}                (pair)
{"ok":true,"name":"...","devices":[RemoteDevice,...]}      (list)
```

Field names and omission rules follow Go's struct tags: `ok` always,
`err`, `name`, `role`, `proof`, `devices` omitted when empty.

`role` (from 0.4.0): the ESP sends `"role":"shares"` in its `pair` and
`offer` hellos and in its `pair` and `list` replies. It means the node only
shares its own devices and can never use a peer's. The Go node remembers it
(`share_only`), gives the ESP no access to its own devices and refuses to
pair both ways with it. A Go node that can use devices sends `"role":"uses"`
in `offer`.

RemoteDevice (one shared device as the peer sees it):

| field | type | notes |
|---|---|---|
| `busid` | string | `1-1` on the ESP |
| `key` | string | `vid:pid` or `vid:pid:serial`, vid and pid as 4 lowercase hex digits; `vid:pid@busid` for a device without a serial number while another of the same model is plugged in |
| `vid`, `pid` | string | 4 lowercase hex digits |
| `manufacturer`, `product`, `serial` | string | omitted when empty |
| `speed` | number | 1 low, 2 full, 3 high (kernel `enum usb_device_speed`) |
| `class` | string | omitted when empty: `audio`, `comms` (0x02 and 0x0a), `hid`, `imaging`, `printer`, `storage`, `hub`, `video`, `wireless` (0xe0), `vendor` (0xff), from the device class or, when that is 0, the first interface's class |
| `in_use` | bool | always present |
| `present` | bool | always present |
| `in_use_by` | string | `you` when the asking peer holds it, `another node` otherwise; omitted when free |

A share whose device is unplugged is listed as `{"busid":"","key":"<share
key>","vid":"","pid":"","speed":0,"in_use":false,"present":false}`.

Node names: `^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$`. Both sides refuse an
invalid name in a pair hello or pair reply.

## 4. Pairing (ESP is the client)

1. The Go node runs `pair-code`: 12 Crockford base32 characters
   (`0123456789ABCDEFGHJKMNPQRSTVWXYZ`), shown as `XXXX-XXXX-XXXX`, valid 10
   minutes, one use, 3 wrong proofs per source address, 10 in total.
2. Normalising what a person types: upper case; drop `-`, space and tab;
   `I` and `L` become `1`, `O` becomes `0`; anything else outside the
   alphabet, or a length other than 12, is invalid.
3. The ESP dials with no pin, records the server fingerprint `S` from the
   handshake, and with its own fingerprint `C` sends
   `{"v":1,"op":"pair","name":"<esp name>","proof":P}` where

   ```
   P = hex(HMAC-SHA256(key = normalised code (12 ASCII bytes),
                       msg = "usb-bridge-pair-v1|client|" + S + "|" + C))
   ```

   `S` and `C` are the full `sha256:<hex>` strings.
4. The server replies `{"ok":true,"name":N,"proof":Q}` with
   `Q = hex(HMAC-SHA256(code, "usb-bridge-pair-v1|server|" + S + "|" + C))`.
   The ESP compares `Q` in constant time and checks `N` is a valid name; on
   a mismatch it reports "server could not prove it knows the code" and
   stores nothing.
5. The ESP stores the peer: name `N`, fingerprint `S`, address `host:port`,
   reverse on. The Go node stores the ESP as a peer without an address
   ("connects to us") that only shares (before 0.4.0: a trusted peer).

### 4.1 Pairing the other way (ESP is the server)

The ESP issues the code (web page, `PairCode`) and listens on port 3241;
on the Go node `usbbridge pair ESP-ADDRESS CODE` (no `--reverse`). The ESP
does what Go's `handlePair` does:

* Same code rules as Go's `pairing.Codes`: one active code, 10 minutes, one
  use, 3 wrong proofs per source address, 10 in total.
* Checks the hello's name, checks `P` against its own fingerprint as `S`
  and the client certificate's as `C`, and answers
  `{"ok":true,"name":<esp name>,"proof":Q}`. Error texts are Go's, except
  "no active pairing code" points at the ESP's web page.
* Adds the Go node to its peers **without an address and with reverse
  off** (the same key again only updates the name; with 4 peers already
  the request is refused before the code is used). The Go node stores the
  ESP with its address and dials it for `list` and `usbip`.

The listener follows Go's `serveConn`: TLS 1.3 with a required client
certificate (P-256 only), at most 2 connections before their hello and 10 s
for handshake and hello, the version check, then `pair`, or `list` and
`usbip` from the paired peer only (others get `this node is not paired with
you`). `offer` is refused: the ESP never uses devices.

## 5. Reverse connect (ESP offers, Go uses)

* The ESP keeps **2** idle connections per peer (`standbySlots`). Each slot:
  dial with the pin, send `{"v":1,"op":"offer"}`, read the reply (must be
  `ok:true`), then wait with no timeout for one hello line from the peer.
  The ESP sends nothing on an idle connection.
* When a hello arrives, the slot hands the connection to a server thread and
  dials a new idle connection at once.
* Failures back off 1, 2, 4, 8, 15, 30 s (Go `backoff`), reset after a
  request arrives.
* The Go node holds at most 4 idle connections per peer (64 in total) and
  closes the oldest beyond that. It takes the newest first.
* On a used connection the Go node is the client again: it sends a normal
  `list` or `usbip` hello and the ESP answers it as a server would
  (`serveReverse`): the ESP refuses with `{"ok":false,"err":"this node no
  longer offers devices to you"}` if the peer is no longer paired with
  reverse on, and checks `v == 1`.
* `list` closes the connection after the reply. Attaching by key runs a
  `list` and then a `usbip` on two connections in quick succession, which is
  why two slots are kept.

## 6. The `usbip` operation

After `{"ok":true,"name":...}` to a `usbip` hello the stream carries plain
USB/IP, big endian, layouts from Linux `tools/usb/usbip/src/usbip_network.h`
and `drivers/usb/usbip/usbip_common.h`. The server allows 30 s for the
management request; after a successful import there is no deadline.

### 6.1 Management (op) messages

Op header, 8 bytes: `u16 version (0x0111), u16 code, u32 status`. The Go
side does not check the version on read.

| code | name | body |
|---|---|---|
| 0x8005 | OP_REQ_DEVLIST | none (status 0) |
| 0x0005 | OP_REP_DEVLIST | `u32 count`, then per device a 312 byte device record followed by `bNumInterfaces` 4 byte interface records |
| 0x8003 | OP_REQ_IMPORT | `char busid[32]` (status 0) |
| 0x0003 | OP_REP_IMPORT | on status 0 one 312 byte device record, otherwise nothing |

Device record (312 bytes):

| offset | size | field |
|---|---|---|
| 0 | 256 | path, NUL padded (must leave a terminating NUL) |
| 256 | 32 | busid, NUL padded (must leave a terminating NUL) |
| 288 | 4 | busnum |
| 292 | 4 | devnum |
| 296 | 4 | speed |
| 300 | 2 | idVendor |
| 302 | 2 | idProduct |
| 304 | 2 | bcdDevice |
| 306 | 1 | bDeviceClass |
| 307 | 1 | bDeviceSubClass |
| 308 | 1 | bDeviceProtocol |
| 309 | 1 | bConfigurationValue |
| 310 | 1 | bNumConfigurations |
| 311 | 1 | bNumInterfaces |

Interface record (4 bytes): class, subclass, protocol, padding 0.

Status: 0 OK, 1 NA, 2 DEV_BUSY, 3 DEV_ERR, 4 NODEV, 5 ERROR. A busid that is
not shared to the peer and a busid that does not exist both get NODEV (no
probing). The Go client checks the imported record's busid equals the one
it asked for, then attaches with `devid = busnum << 16 | devnum` and the
record's speed.

The Go client never sends OP_REQ_DEVLIST (it uses the JSON `list`), but the
Go server answers it, so the ESP does too. Any other code: the server logs
and closes.

Device list limit on the reading side: 1024 devices.

If the same peer imports a device it already holds, its old session is
assumed dead and is ended first (`takeOver`, up to 5 s).

### 6.2 URB traffic (after OP_REP_IMPORT with status 0)

The Go nodes pump these bytes between TLS and the kernel unchanged. On the
ESP the firmware *is* the kernel stub (`drivers/usb/usbip/stub_*.c`), so it
parses them. Every header is 48 bytes:

Basic header (20 bytes): `u32 command, u32 seqnum, u32 devid, u32
direction (0 out, 1 in), u32 ep (0..15)`.

| command | name | remaining 28 bytes |
|---|---|---|
| 1 | CMD_SUBMIT | `u32 transfer_flags, s32 transfer_buffer_length, s32 start_frame, s32 number_of_packets, s32 interval, u8 setup[8]` |
| 2 | CMD_UNLINK | `u32 unlink_seqnum`, 24 bytes padding |
| 3 | RET_SUBMIT | `s32 status, s32 actual_length, s32 start_frame, s32 number_of_packets, s32 error_count`, 8 bytes padding |
| 4 | RET_UNLINK | `s32 status`, 24 bytes padding |

Payloads:

* CMD_SUBMIT, direction out: `transfer_buffer_length` bytes of data follow
  the header. Direction in: no data.
* CMD_SUBMIT to an isochronous endpoint: after any data,
  `number_of_packets` iso descriptors of 16 bytes: `u32 offset, u32 length,
  u32 actual_length, s32 status`. For other endpoints `number_of_packets` is
  ignored (Linux sends 0; the protocol document says 0xffffffff): the
  firmware decides by the endpoint's type from the configuration
  descriptor (the alternate setting in use), as the Linux stub does with
  the real pipe type. A URB for an endpoint that is not in the setting in
  use (it can cross a SET_INTERFACE on the wire) with `number_of_packets`
  of 1 to 256 has its descriptors read all the same, so the stream stays in
  step, and is answered with -EPIPE and the descriptors.
* RET_SUBMIT for an isochronous URB: `status` is 0 unless the URB was
  cancelled (-ECONNRESET, -ESHUTDOWN); each packet has its own status and
  `actual_length`, and `error_count` counts the packets that failed. A
  packet that could not go in its frame (the board's USB task came too
  late) has -EXDEV (-18) and length 0, as Linux host controllers report a
  missed packet.
* RET_SUBMIT, direction in: `actual_length` bytes of data follow. For
  isochronous in, the packets' data is packed back to back (sum of
  actual_length), then the iso descriptors. Direction out: no data (iso out:
  descriptors only).
* RET_SUBMIT and RET_UNLINK carry `devid`, `direction` and `ep` as 0, like
  the Linux stub (`setup_base_pdu`); vhci matches on seqnum only.
* RET_UNLINK carries the **CMD_UNLINK's** seqnum.

Server rules (from the Linux stub):

* A command whose `devid` is not the imported device's devid, an unknown
  command, `ep > 15`, `direction > 1`, a negative length, or a length over
  the firmware's bound (64 KiB) is a protocol error: the session ends.
* CMD_UNLINK for a URB still pending: cancel it. When it completes, send
  **RET_UNLINK** (seqnum of the unlink, status = the URB's final status,
  normally -ECONNRESET) and **no** RET_SUBMIT for it.
* CMD_UNLINK for a seqnum not pending (already given back): RET_UNLINK with
  status 0 straight away.
* Status values are **Linux** errno numbers, negated, whatever the C
  library of the firmware uses: 0 OK, -32 EPIPE (stall), -71 EPROTO, -75
  EOVERFLOW, -104 ECONNRESET (unlinked), -108 ESHUTDOWN, -19 ENODEV, -62
  ETIME, -121 EREMOTEIO (short packet with URB_SHORT_NOT_OK), -22 EINVAL,
  -12 ENOMEM, -18 EXDEV (isochronous packet missed), -28 ENOSPC (no room
  for an isochronous endpoint), -90 EMSGSIZE (isochronous packet longer
  than the endpoint's packet size). (newlib numbers differ: EOVERFLOW is
  139 there.)
* transfer_flags (Linux `URB_*`): 0x0001 SHORT_NOT_OK, 0x0002 ISO_ASAP,
  0x0040 ZERO_PACKET, 0x0200 DIR_IN.
* The vhci side handles SET_ADDRESS itself and never sends it. It does
  send, on endpoint 0, requests the Linux stub intercepts instead of passing
  to the device; the device backend must do the same:
  * SET_CONFIGURATION (bmRequestType 0x00, bRequest 9): select that
    configuration (the stub calls `usb_set_configuration`).
  * SET_INTERFACE (0x01, 11): select the alternate setting.
  * CLEAR_FEATURE(ENDPOINT_HALT) (0x02, 1, wValue 0): clear the halt on the
    host side too (data toggle).
  * Port reset: bmRequestType 0x23 (class, other), SET_FEATURE (3), wValue
    4 (PORT_RESET): reset the device (the stub calls `usb_reset_device`),
    then answer success.

### 6.3 Seen on the wire (Linux 6.12 vhci-hcd, Go node, fake CDC device)

Enumeration of a full speed device through vhci: GET_DESCRIPTOR(device, 64),
GET_DESCRIPTOR(device, 18), GET_DESCRIPTOR(device qualifier) three times
(a full speed only device must STALL it), GET_DESCRIPTOR(config, 9) then
the full length, the string descriptors (language list, then each string
with wLength 255), SET_CONFIGURATION(1), then class requests from the
driver (cdc_acm: SET_LINE_CODING, SET_CONTROL_LINE_STATE). SET_ADDRESS
and port reset never reach the server here. The kernel logs "vhci_device
speed not set" for every full speed device; it is harmless. Closing the tty
unlinks the driver's pending bulk and interrupt IN URBs, each answered by
RET_UNLINK with -104.

## 7. The `serial` operation (serial bridge mode)

A device set to serial mode on the ESP's page (`SetSerial`) is not offered
over USB/IP. The ESP drives the adapter itself (CDC ACM, Silicon Labs
CP210x, WCH CH34x, FTDI FT232 style) and carries only its data. `list`
marks such a device with `"mode":"serial"`; an `OP_REQ_IMPORT` for it gets
`DEV_ERR`.

Hello: `{"v":1,"op":"serial","device":"<busid>","mode":"raw"|"rfc2217"}`.
Refusals (`ok:false`): `no such device` (also when the peer may not use
it), `this device is shared as USB/IP, not as a serial port`, `in use by
NAME` (one user per device, shared with USB/IP sessions), the device's
unavailable reason, or the adapter not accepting its settings. After
`{"ok":true,...}` the stream carries:

* **raw**: the serial bytes both ways, unchanged. The ESP sets the line
  settings stored with the mode (default 115200 8N1) and raises DTR and RTS,
  as a computer does when it opens a port.
* **rfc2217**: Telnet with the COM port option, the ESP as the server
  (RFC 2217). 0xFF in data is doubled both ways. It answers WILL/DO for
  BINARY, SGA and COM-PORT-OPTION (44) and refuses other options once, so
  negotiation cannot loop. Supported: SIGNATURE, SET-BAUDRATE, SET-DATASIZE,
  SET-PARITY, SET-STOPSIZE (0 asks for the current value; a refused change
  is answered with the value in force), SET-CONTROL (DTR, RTS, break; flow
  control answers "none"), NOTIFY-MODEMSTATE (a poll) and changes sent with
  their delta bits, SET-LINESTATE-MASK, SET-MODEMSTATE-MASK, PURGE-DATA,
  FLOWCONTROL-SUSPEND and RESUME (no answer, as the RFC says; data for the
  client is held while suspended). SIGNATURE is answered only when asked
  (empty). The modem state goes out once the client agrees
  COM-PORT-OPTION and on every change.

The connection ends when the adapter is unplugged, when the mode is
switched back to USB/IP on the page, when either side closes, or when the
adapter takes no data for a minute while there is data for it. The ESP
uses the first bulk IN, bulk OUT and interrupt IN endpoints of the device,
so a composite device with other interfaces before the serial one (a CDC
port next to storage, for example) is better shared over USB/IP. The Go
node offers each serial mode device on a local TCP port and opens one such
connection per program that connects; a program whose first byte is 0xFF
gets `rfc2217`, others (silent for 300 ms, or starting with other bytes)
`raw`; a connection that closes before sending anything opens nothing.
While no program is connected it asks for
`list` every 60 s and ends the attachment when the device went back to
USB/IP or moved to another busid, so it starts again the right way.

Modem lines per adapter: CDC ACM from SERIAL_STATE on the interrupt
endpoint (DCD, DSR, RI; CDC has no CTS), CP210x by GET_MDMSTS every 250 ms,
CH34x from its interrupt endpoint, FTDI from the two status bytes at the
start of every 64 byte packet (stripped from the data).

### 7.1 The `mode` operation: the using node chooses

From 0.4.0. `list` adds `"modes":["usbip","serial"]` to a device that can be
offered either way; a device without it has one way only. Hello:
`{"v":1,"op":"mode","device":"<busid>","mode":"usbip"|"serial"}`. The reply
is `{"ok":true,...}` once the device is offered that way (at once when it
already is), and the connection closes. Refusals: `no such device` (also when
the peer may not use it), `another node is using the device now`, `this device
cannot be shared as a serial port`, `unknown mode ...`. A node from before
0.4.0 answers `unknown op mode`, and is not asked, as it lists no `modes`.

The setting is the same one as on the ESP's page and stays after the peer
detaches. On the ESP, a change to serial mode starts with the default line
settings (115200 8N1) for raw connections. Who may use the device does not
change. The Go node asks before each attach when the user chose a mode, so a
change made on the sharing side meanwhile is put back when it reattaches.

## 8. What the ESP does not implement

* The `offer` server role (holding standby connections for a peer that
  shares devices): the ESP never attaches.
* More than 4 peers. Every device is shared; a device can be limited to
  chosen peers (others do not see it in `list` or `devlist`, and an import
  gets `NODEV`). One peer uses a device at a time: an import by another
  peer gets `DEV_BUSY`, and `list` tells it `in_use_by` with the holder's
  name (the holder itself sees "you").
* Isochronous transfers in the ESP-IDF USB host backend (USB speed Full or
  High, and the ESP32-S3): rejected with -EINVAL, with a log line once per
  session. The ESP32-P4's TinyUSB backend (USB speed Mixed) carries them
  (section 9). The codec handles them in both.
* In the ESP-IDF backend, alternate settings other than 0 (answered with a
  STALL). Configurations other than the one chosen at enumeration, in both
  backends (STALL).
* Cancelling one transfer: the ESP-IDF host library can only halt and flush
  a whole endpoint, so an unlink flushes the endpoint and the backend
  resubmits the other transfers that were queued on it. A control transfer
  cannot be cancelled; its RET_UNLINK carries its real result.

## 9. Isochronous transfers (ESP32-P4, USB speed Mixed)

The TinyUSB backend moves one isochronous packet per TinyUSB transfer, in
the endpoint's service interval. A URB's packets go one after another from
the completion callback, and the next queued URB follows its last packet
the same way, so the stream has no gap while URBs are queued (Linux
snd-usb-audio keeps about 18 ms of URBs in flight). `URB_ISO_ASAP` is how
Linux sends them; `start_frame` and `interval` from the client are not
used (the endpoint's bInterval sets the pace), and RET_SUBMIT's
`start_frame` is the board's frame number of the first packet.

* SET_INTERFACE is passed to the device. When it succeeds, the endpoints of
  the interface's old setting are closed (their URBs end with
  -ESHUTDOWN); the new setting's endpoints open with their first URB.
  SET_CONFIGURATION puts every interface back in setting 0.
* A setting with isochronous endpoints is refused with a STALL, before the
  device sees it, when the board cannot serve it: more than 4 isochronous
  endpoints on the board at once, high bandwidth endpoints (more than one
  packet per microframe), high speed endpoints polled more often than every
  1 ms, or less than 56 KB of internal RAM free. The log says which.
* Per endpoint at most 24 URBs are queued, and at most 512 KB of
  isochronous data on the board; past that a URB fails with -ENOMEM. URBs,
  their buffers and descriptors are in PSRAM.
* A packet that has not ended after 50 ms is taken off the bus and reported
  failed (-EPROTO); the stream goes on.
* When an endpoint closes, the log gives its packet count, missed (late)
  packets, failed packets, packets that never ended, and how many times its
  queue ran empty.
