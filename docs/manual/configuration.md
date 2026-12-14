# Configuration

## Files

| | Linux | Windows |
|---|---|---|
| State directory | `/var/lib/usb-bridge` | `C:\ProgramData\usb-bridge` |
| Config | `config.json` in the state directory | same |
| Node key and certificate | `node.key`, `node.crt` in the state directory | same |
| Control socket | `/run/usb-bridge/ctl.sock` | `ctl.sock` in the state directory |
| Log | the journal: `journalctl -u usb-bridge` | `usbbridge.log` in the state directory |

The daemon owns `config.json` and rewrites it when you use the commands, so
change things with commands where possible. If you edit it by hand, stop the
daemon first.

## config.json

```json
{
  "name": "loft-pi",
  "listen": ":3241",
  "link_timeout": 120,
  "shares": [
    { "device": "10c4:ea60:1c285272eea5ed1185d9eba32981d5c7" },
    { "device": "1-1.4", "allow": ["homeserver"] }
  ],
  "peers": [
    { "name": "homeserver", "fingerprint": "sha256:9b44...", "trusted": true },
    { "name": "office-pc", "fingerprint": "sha256:61aa...", "addr": "192.168.1.20:3241" }
  ],
  "attach": [
    { "peer": "office-pc", "device": "046d:c52b" }
  ]
}
```

| Field | Meaning |
|---|---|
| `name` | Node name shown to peers. |
| `listen` | Where to accept peers. `:3241` is all interfaces; `192.168.1.5:3241` limits it to one. |
| `link_timeout` | Seconds a stalled link is kept (20 to 900, default 120). See below. |
| `rto_min_ms` | Linux only. Minimum TCP retransmit timeout in milliseconds that this node sets on its connections when it attaches a peer's USB/IP device (1 to 200). Absent: 60. `0`: off. See [Quick resends to an ESP32 board](#quick-resends-to-an-esp32-board). Set with `daemon --rto-min MS\|off\|default`. |
| `paired_only` | Absent or `true` (the default): only paired keys finish the TLS handshake, new keys only while a pairing code is active. `false`: any key finishes it and unpaired ones are refused afterwards. Set with `usbbridge paired-only on\|off` or `daemon --paired-only on\|off`. See [Security](security.md#paired-only-listener-on-by-default). |
| `shares[].device` | Key (`vid:pid:serial`), `vid:pid` or busid. |
| `shares[].allow` | Peer names allowed to use it. Absent: all trusted peers. |
| `peers[].fingerprint` | SHA-256 of the peer's public key. Connections are refused if it changes. |
| `peers[].addr` | Where to reach the peer. Present for peers this node paired *to*. |
| `peers[].trusted` | The peer paired using a code from this node, so it may use shares without an allow list. Also set by pairing both ways. |
| `peers[].reverse` | Reverse connect: this node keeps connections open to the peer at `addr`, so the peer can use this node's shares without connecting here. See [Reverse connect](reverse-connect.md). |
| `peers[].share_only` | The peer said it only shares its own devices (an ESP32 board with firmware 0.4.0 or later). It gets no access to this node's devices, and both ways is refused for it. |
| `attach[]` | Remote devices this node keeps attached. |
| `attach[].mode` | How this node wants the device: `usbip` or `serial`. Absent: as the peer offers it. |

## Choosing the link timeout

The link timeout is how long the tunnel survives when nothing gets through.

* **Higher** (the default 120 s, or more on mobile links): short outages are
  just a pause. Devices stay plugged in, and programs using them (Zigbee2MQTT,
  ZHA, a serial terminal) carry on when the link comes back.
* **Lower** (down to 20 s): a dead link is noticed sooner. Only matters if
  *another* node needs the device quickly after the link dies; the same node
  reconnecting always gets its device back at once.

Tested: a 4G link that drops for about a minute every five minutes, with the
default of 120 s: a Zigbee coordinator stayed attached for the whole test.

## Quick resends to an ESP32 board

An ESP32 board drops a small share of the frames it receives (about one in
3000 while a USB audio stream runs). Linux resends them, but when the lost
frame ends a burst nothing later triggers a fast retransmit, so the sender waits
for TCP's retransmission timer, which is never shorter than 200 ms. For USB
audio that is an audible gap. With a minimum of 20 ms the worst gaps measured
fell from about 210 ms to about 43 ms.

On Linux the node sets the shorter minimum itself, on the connections it uses to
attach a peer's USB/IP device, when the peer has a private IPv4 address:

1. Kernel 6.15 and later: the socket option `TCP_RTO_MIN_US` on that
   connection. Nothing else changes.
2. Older kernels (Debian 13 has 6.12): a /32 route to the peer with the
   `rto_min` metric, the same as `ip route add BOARD_IP/32 dev ETH rto_min lock 60ms`,
   copying the interface and gateway the kernel already uses for that address.
   It is added when the first connection to the peer starts and removed when
   the last one ends. It needs root; without it the node logs one line and
   skips this. A /32 route to the peer that already exists is left alone. The
   node marks its routes with routing protocol number 201 and records them in
   `rto-routes.json` in its state directory, and deletes only those. Routes a
   crash left behind are removed at the next start, and by `usbbridge
   rto-cleanup`, which the package removal scripts run.

A short minimum also means Linux resends sooner when the board is only slow to
ACK. ESP32 firmware from this release sends its delayed ACKs within 50 ms
(earlier firmware took up to 250 ms: with 20 ms, a P4 resent 85 segments in 2
minutes on a drive's session waiting next to an audio stream; now 1 with 20 ms,
and none with 60 ms). The default is therefore 60 ms: above the board's 50 ms
ACK timer, and still well under the kernel's 200 ms.

The log says which method was used and for which peer. To turn it off, set
`"rto_min_ms": 0` or start the daemon with `--rto-min off`; `--rto-min 50`
changes the value (saved in `config.json`; restart the daemon for a change in
the file to apply). On Windows and macOS nothing is changed.

## Ports

| Port | Use |
|---|---|
| TCP 3241 | usb-bridge, between nodes. Only the sharing node needs it open inbound. |
| TCP 3240 | plain USB/IP. usb-bridge never uses it on the network. On Windows, usbipd-win listens on it: block it inbound. |
