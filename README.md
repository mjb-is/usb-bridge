# usb-bridge (working name)

Share a USB device plugged into one machine with another machine over the
network, as if it were plugged in locally. Like a network share, but for USB:
Zigbee, Thread and Bluetooth dongles, serial adapters, printers, scanners,
storage, webcams.

usb-bridge does not invent a new USB protocol. It drives the USB/IP drivers
the operating systems already have, and wraps them in what they lack:

* **Pairing.** Nodes pair once with a one-time code (`XXXX-XXXX-XXXX`, ten
  minutes, single use). The code proof is bound to both nodes' TLS keys, so a
  machine in the middle cannot pair in your place.
* **Encryption and authentication.** Every connection is TLS 1.3 with mutual
  authentication and pinned keys. Plain USB/IP has neither.
* **Per-device access.** Each shared device can be limited to named peers.
* **Stays attached.** An attachment survives network drops, server restarts
  and the device being unplugged and plugged back in, with backoff. Devices
  are identified by vendor, product and serial, so a new port does not matter.
* **One tool on every platform.** Linux (x86-64, arm64 including Raspberry
  Pi) and Windows, both as the machine with the device and as the one using it.

## Status

Early development. Linux to Linux works end to end (storage and serial tested
with data integrity checks). Windows support is being tested.

## Requirements

| Platform | Share a device | Use a remote device |
|---|---|---|
| Linux | kernel module `usbip-host` (in most distributions' kernels; Debian/Ubuntu "cloud" kernels lack it) | kernel module `vhci-hcd` |
| Windows | [usbipd-win](https://github.com/dorssel/usbipd-win) | [usbip-win2](https://github.com/vadimgrn/usbip-win2) |

The daemon loads the Linux modules itself. It runs as root (Linux) or
Administrator (Windows).

## Quick start

On the machine with the device:

```
usbbridge daemon &            # normally a service
usbbridge local               # find the device
usbbridge share 10c4:ea60     # share it (busid, vid:pid or vid:pid:serial)
usbbridge pair-code           # prints XXXX-XXXX-XXXX
```

On the machine that wants it:

```
usbbridge daemon &
usbbridge pair server.example 7KQD-9MXA-3TRW
usbbridge remote server       # what it shares
usbbridge attach server 10c4:ea60
usbbridge status
```

The daemon listens on TCP 3241. Only that port needs to be reachable.

## How it works

```
 device ─ usbip-host ─ loopback ─ usbbridge ══TLS══ usbbridge ─ loopback ─ vhci-hcd ─ /dev/ttyUSB0
          (kernel)     socket      daemon     3241   daemon     socket     (kernel)
```

The server daemon answers the USB/IP import handshake itself, hands one end of
a loopback socket to the kernel driver and pumps the other end through the
TLS tunnel. The client does the mirror image with the virtual host controller.
URB traffic is never parsed, only copied.

## Licence

To be decided before the first public release.
