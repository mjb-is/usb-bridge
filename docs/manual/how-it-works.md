# How it works

```
 sharing node                                            using node
 ┌─────────────────────────────────┐                     ┌─────────────────────────────────┐
 │ USB device                      │                     │                       app       │
 │    │                            │                     │                        │        │
 │ usbip-host (kernel)             │                     │ vhci-hcd (kernel)  /dev/ttyUSB0 │
 │    │ loopback socket            │                     │    │ loopback socket            │
 │ usbbridge daemon ═══════ TLS 1.3, TCP 3241 ═══════ usbbridge daemon                     │
 └─────────────────────────────────┘                     └─────────────────────────────────┘
   Windows: usbipd-win instead of usbip-host;   Windows: usbip-win2 instead of vhci-hcd
```

## USB/IP

USB/IP is a protocol, in the Linux kernel since 2009, that carries USB
requests (URBs) over TCP. One side's kernel driver takes the device from its
local drivers and executes requests on it; the other side's driver is a
virtual USB host controller that makes the device appear locally. A short
handshake (`OP_REQ_IMPORT` / `OP_REP_IMPORT`) selects the device; after that
the stream is URB traffic.

Plain USB/IP has no encryption, no authentication and no notion of who may
use which device. usb-bridge adds those around it.

## The tunnel

1. The using node connects to the sharing node on TCP 3241 and completes a
   TLS 1.3 handshake. Both present their node certificate; each checks the
   other's key against the one pinned at pairing.
2. It sends one JSON line naming the operation (`list`, `usbip` or `pair`).
3. For `usbip`, the sharing node checks the peer may use the requested
   device, binds it to the export driver, and answers the USB/IP handshake
   itself.
4. It creates a connected pair of loopback TCP sockets, hands one to the
   kernel driver (by writing its file descriptor to sysfs `usbip_sockfd`), and
   copies bytes between the other one and the TLS connection.
5. The using node does the mirror image: after the handshake it gives one
   end of its own loopback pair to `vhci-hcd` (sysfs `attach`), and the device
   is plugged in. On Windows, usbip-win2's driver connects to a local port
   that usb-bridge forwards through the tunnel.

Bytes after the handshake are copied, never parsed, so every USB device class
works the same way.

### Reverse connect

With [reverse connect](reverse-connect.md) the sharing node opens the TCP
and TLS connection instead (pinning the using node's key) and sends the
operation `offer`. The using node checks it is a paired peer, answers, and
keeps the connection idle in a small pool, reading from it only to notice if
it dies. When it needs that peer (to list or attach), it takes a connection
from the pool and runs steps 2 to 5 on it exactly as above, in the same
direction as usual: it sends the operation line, the sharing node answers.
The sharing node keeps two idle connections per peer and opens a new one as
soon as one is used.

## Staying attached

* The using node keeps a loop per attachment: connect, attach, wait, and on
  any loss reconnect with back-off (1 s to 30 s).
* Devices are named by `vid:pid:serial`, so a device plugged into another
  port is found again. The sharing node rebinds a shared device when it
  reappears, and releases a port when its device leaves.
* Dead links are detected by TCP keepalive and TCP_USER_TIMEOUT (TCP_MAXRT
  on Windows) after the link timeout. Shorter outages are pauses.
* When a node asks again for a device it already holds, its old session must
  be dead, so the sharing node ends it and hands the device over at once.

## Code map

| Package | What |
|---|---|
| `internal/usbip` | USB/IP handshake messages |
| `internal/linuxusb` | sysfs: device list, usbip-host bind/export, vhci attach |
| `internal/daemon` | the node: listener, sessions, attachments, reverse connect, control API, backends |
| `internal/wire` | tunnel framing, TLS settings, socket options |
| `internal/pairing` | pairing codes and proofs |
| `internal/identity` | node key and certificate |
| `internal/config` | config file |
| `internal/ui` | the graphical front end (HTML, CSS, JavaScript) and the methods it calls, shared by the desktop app (Wails bindings) and the web interface (`POST api/<Method>`) |
| `internal/client`, `internal/view` | control API client and the display strings the CLI, TUI and GUI share |
| `cmd/usbbridge` | command line, daemon start-up (and `--web`), Windows service |
| `gui` | the desktop app: a Wails window around `internal/ui` |
