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
| `paired_only` | Absent or `true` (the default): only paired keys finish the TLS handshake, new keys only while a pairing code is active. `false`: any key finishes it and unpaired ones are refused afterwards. Set with `usbbridge paired-only on\|off` or `daemon --paired-only on\|off`. See [Security](security.md#paired-only-listener-on-by-default). |
| `shares[].device` | Key (`vid:pid:serial`), `vid:pid` or busid. |
| `shares[].allow` | Peer names allowed to use it. Absent: all trusted peers. |
| `peers[].fingerprint` | SHA-256 of the peer's public key. Connections are refused if it changes. |
| `peers[].addr` | Where to reach the peer. Present for peers this node paired *to*. |
| `peers[].trusted` | The peer paired using a code from this node, so it may use shares without an allow list. Also set by reverse connect. |
| `peers[].reverse` | Reverse connect: this node keeps connections open to the peer at `addr`, so the peer can use this node's shares without connecting here. See [Reverse connect](reverse-connect.md). |
| `attach[]` | Remote devices this node keeps attached. |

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

## Ports

| Port | Use |
|---|---|
| TCP 3241 | usb-bridge, between nodes. Only the sharing node needs it open inbound. |
| TCP 3240 | plain USB/IP. usb-bridge never uses it on the network. On Windows, usbipd-win listens on it: block it inbound. |
