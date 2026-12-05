# Security

A USB device is a powerful thing to expose: a keyboard can type commands, a
storage device can carry data out, a Zigbee coordinator controls a building.
usb-bridge is designed so that only machines you have explicitly paired can
use a shared device, and nobody on the network path can read or change the
traffic.

## Identity

Each node creates an ECDSA P-256 key on first start (`node.key`, readable only by
root / Administrators). Nodes recognise each other by the SHA-256 fingerprint
of the public key, shown in `usbbridge status` as `Key: a63d-6d33-...`.

P-256 is the one key type every node accepts: it is supported by every TLS
library usb-bridge runs on, including the mbedTLS used by small devices such
as the ESP32. A node presenting any other key type is refused.

## Pairing

1. The node with the device runs `usbbridge pair-code`. The code has 60 bits
   of randomness, is valid for 10 minutes and works once.
2. The other node runs `usbbridge pair HOST CODE`. Both sides set up TLS with
   their own keys and exchange proofs: an HMAC of the code over **both**
   fingerprints as each side sees them.
3. A machine in the middle would see different fingerprints on each side, so
   its proofs do not match and pairing fails. Capturing one proof does not
   help it either: 60 bits cannot be guessed offline inside ten minutes.
4. Each remote address gets 3 wrong attempts; 10 wrong attempts in total
   burn the code.

After pairing, every connection is TLS 1.3 with mutual authentication and
the peer's key pinned. A changed key is refused ("server key changed").

## Trust is one way

The node that issued the code **trusts** the node that used it: that node may
use its shares that have no allow list. Pairing does **not** give the issuing
node access to the other node's devices. To allow that, pair in the other
direction too, or share with `--allow <name>`.

The exception is **reverse connect** (`pair ... --reverse` or
`reverse PEER on`). There the node with the devices pairs outwards because it
cannot be reached, and asks for the other node to use its devices: so it also
trusts that node. `reverse PEER off` stops connecting out but keeps the
trust; `unpair` removes both.

## Reverse connect

With reverse connect the node with the devices opens the connections, but
nothing else changes: the same TLS 1.3 with pinned keys (the connecting node
checks the other node's key, the other node checks it is a paired peer), the
same requests and the same access checks for every list and attach. A node
accepts reverse connections only from paired peers, holds at most 4 idle
ones per peer (64 in total) and replaces the oldest when a peer opens more.
The node with the devices answers requests on those connections only while
reverse connect to that peer is on.

## Access to devices

* A device is only offered to a peer if it is shared and the peer is trusted
  (no allow list) or named in the allow list.
* "Not shared to you" and "not present" give the same answer, so a peer
  cannot probe what else is plugged in.
* Changing an allow list, unsharing or unpairing ends sessions that are no
  longer allowed straight away.
* `unpair` removes the peer's name from allow lists, so a different machine
  paired later under the same name gets nothing.

## What is exposed

* **TCP 3241** on the sharing node (on the using node instead, with reverse
  connect). Before a peer proves who it is, the daemon limits unauthenticated
  connections (32 in total, 8 per address, 10 seconds each).
* **The control socket**: root, or members of the `usb-bridge` group on
  Linux; Administrators and SYSTEM on Windows. Anyone who can use it can
  share and attach devices, so add only trusted local users to the group.
* **On Windows, TCP 3240** from usbipd-win: block it in the firewall (see
  [Installing on Windows](install-windows.md)).
* **The web page**, only when started with `--web`: HTTPS, a password
  (pairing and sharing refused from the page while it is the default),
  sessions, rate limited logins, and only the addresses in `--web-allow`.
  Details in [Headless installs](headless.md#security).

## Files

The state directory is created with owner-only permissions. On Windows it is
owned by Administrators with access for SYSTEM and Administrators only; if it
already exists with another owner (a standard user created it first), the
daemon refuses to start rather than trust its contents.

## Reporting a problem

Until the project is public, report security problems to the maintainer
directly rather than in an issue.
