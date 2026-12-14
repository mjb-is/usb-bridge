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
   their own keys and exchange proofs: an HMAC of the code over both
   fingerprints as each side sees them.
3. A machine in the middle would see different fingerprints on each side, so
   its proofs do not match and pairing fails. Capturing one proof does not
   help it either: 60 bits cannot be guessed offline inside ten minutes.
4. Each remote address gets 3 wrong attempts; 10 wrong attempts in total
   burn the code.

After pairing, every connection is TLS 1.3 with mutual authentication and
the peer's key pinned. A changed key is refused ("server key changed").

## Trust is one way

The node that issued the code trusts the node that used it: that node may
use its shares that have no allow list. Pairing does not give the issuing
node access to the other node's devices. To allow that, pair in the other
direction too, or share with `--allow <name>`.

The exception is pairing both ways (`pair ... --both-ways`, or `both-ways PEER
on` later). The node that enters the code then also lets the other node use
its shares, so it trusts that node, and keeps a connection open to it (reverse
connect). It is always the node whose devices are opened up that decides this;
the node that gave the code cannot ask for it. `both-ways PEER off` and
`unpair` withdraw the trust; `reverse PEER off` only stops connecting out.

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
* A peer that may use a USB serial adapter may also choose how it is offered,
  over USB/IP or as a serial port. It cannot do so while another node is using
  the device, and it cannot change who may use it.
* "Not shared to you" and "not present" give the same answer, so a peer
  cannot probe what else is plugged in.
* Changing an allow list, unsharing or unpairing ends sessions that are no
  longer allowed straight away.
* `unpair` removes the peer's name from allow lists, so a different machine
  paired later under the same name gets nothing.

## Paired only listener (on by default)

The listening port can face the internet (a port forward, or the home end of
reverse connect). By default it lets only paired machines in:

* Paired keys finish the TLS handshake as usual.
* A new key finishes it only while a pairing code is active: the pairing
  window. It opens with `pair-code` (or "Show pairing code" in the app, web
  page or terminal UI), lasts the code's 10 minutes and closes as soon as the
  code is used, expires, is replaced or is burned by wrong guesses.
* Any other key gets a TLS `bad_certificate` alert the moment its
  certificate arrives. It never sends a request line, so none of the
  daemon's request handling, JSON parsing or USB code runs for it. The other
  side sees "the other node does not accept this node's key" (or "is not
  accepting pairing now" when it was trying to pair).
* An address that keeps doing it (5 refusals within a minute) is then
  dropped straight after `accept`, before any TLS work, for 1 minute; each
  new block doubles that, up to 15 minutes. IPv6 addresses count per /64.
  A blocked address still gets one handshake every 10 seconds, so a paired
  machine that shares the address (a mobile carrier's NAT) gets in within
  seconds, and a paired machine getting in lifts the block; an address where
  a paired node authenticated in the last 24 hours is never blocked. The
  table of addresses is capped (4096), so a flood from many addresses cannot
  grow memory. A paired machine that is refused (because it was unpaired
  there) retries only every 30 seconds, so it is not blocked and keeps
  showing the clear message.
* Logging cannot be flooded: refusals are not logged one by one (only
  with `--debug`). A single summary line at most once a minute gives the
  counts and one example address. `usbbridge status`, the app and the web
  page show the totals.

The one cost of the TLS 1.3 design: the client certificate arrives after the
server's own key exchange and signature, so a refused handshake still costs
the listener one ECDHE and one ECDSA signature; the per address block above
and the pre-authentication limits below bound that.

To turn it off (any key may finish the handshake and is refused afterwards,
with the old "this node is not paired" message): `usbbridge paired-only off`,
`daemon --paired-only off`, the "Who can connect" setting in the app or web
page, or `o` on the terminal UI's Overview. Pairing works the same either
way, so there is little reason to; it is there for troubleshooting.

## What is exposed

* TCP 3241 on the sharing node (on the using node instead, with reverse
  connect). With the paired only listener (default), only paired keys get
  past the TLS handshake, and new keys only while a pairing code is active.
  Before a peer proves who it is, the daemon limits unauthenticated
  connections (32 in total, 8 per address, 10 seconds each).
* The control socket: root, or members of the `usb-bridge` group on
  Linux; Administrators and SYSTEM on Windows. Anyone who can use it can
  share and attach devices, so add only trusted local users to the group.
* On Windows, TCP 3240 from usbipd-win: it is plain, unauthenticated USB/IP,
  so the installer blocks it in the firewall by default (see
  [Installing on Windows](install-windows.md)).
* The web page, only when started with `--web`: HTTPS, a password
  (pairing and sharing refused from the page while it is the default),
  sessions, rate limited logins, and only the addresses in `--web-allow`.
  Details in [Headless installs](headless.md#security).

## Files

The state directory is created with owner-only permissions. On Windows it is
owned by Administrators with access for SYSTEM and Administrators only; if it
already exists with another owner (a standard user created it first), the
daemon refuses to start rather than trust its contents.

## Reporting a problem

Please report security problems to the maintainer privately (for example
through a GitHub security advisory on the repository), not in a public issue.

## Other defaults worth knowing

* The web page is off unless you turn it on. When on, it is HTTPS with a
  login. The default password is `admin`, and pairing and sharing from the
  page are refused until it is changed.
* On an ESP32 board, holding BOOT for 10 seconds resets the page password to
  `admin` and opens the setup network without a password for 10 minutes. Keep
  the board where only you can touch it. On the ESP32-P4 board, press RST,
  release it, then immediately hold BOOT for 10 seconds. See the [ESP32 guide](../../firmware/esp32/README.md#light-and-button).
