# Control API

The daemon serves a small HTTP/1.1 API with JSON bodies on its control
socket, a local Unix domain socket (on Windows too):

* Linux: `/run/usb-bridge/ctl.sock` (root and the `usb-bridge` group)
* Windows: `C:\ProgramData\usb-bridge\ctl.sock` (Administrators, SYSTEM)

It is not reachable over the network. The `usbbridge` command line, the TUI
and the GUI are all clients of it. The host name in the URL is ignored.

```
curl --unix-socket /run/usb-bridge/ctl.sock http://usbbridge/status
```

Errors: status 400 with `{"error": "message"}`. Success without a
body returns `{"ok": true}`. Request bodies reject unknown fields.

> The API is stable within a minor version from 1.0; before 1.0 it may change.

## GET /status

```json
{
  "name": "loft-pi",
  "fingerprint": "sha256:a63d6d33...",
  "listen": "[::]:3241",
  "version": "0.1.0",
  "shares": [{"device": "10c4:ea60:1c28...", "allow": ["homeserver"]}],
  "peers": [{"name": "homeserver", "fingerprint": "sha256:...", "addr": "", "trusted": true},
            {"name": "office", "fingerprint": "sha256:...", "addr": "office.example.org:3241", "trusted": true, "reverse": true}],
  "links": [{"peer": "office", "direction": "out", "waiting": 2}],
  "attachments": [{
    "peer": "office-pc", "device": "046d:c52b", "state": "attached",
    "where": "vhci port 2 (local busid 5-1)", "last_error": "",
    "since": "2026-11-21T06:29:17Z", "attempts": 3
  }],
  "sessions": [{"peer": "homeserver", "busid": "1-1.3", "started": "2026-11-21T06:02:17Z"}],
  "can_share": true,
  "can_attach": true,
  "paired_only": true,
  "pairing_until": "2026-11-21T07:15:53Z",
  "refused": 12,
  "dropped": 340,
  "blocked": 1
}
```

When `can_share` or `can_attach` is false, `share_note` or `attach_note`
says why and what to add, for example "Sharing needs usbipd-win, which is
not installed. ..." on Windows. They are left out when empty. On Windows
both are checked on every request, so installing or removing usbipd-win or
usbip-win2 shows here within seconds, without restarting the service.

`paired_only` is the [paired only listener](security.md#paired-only-listener-on-by-default)
setting; `pairing_until` is present while a pairing code is active.
`refused` counts connections refused because their key is not paired,
`dropped` those closed before TLS because their address kept doing it (both
since the daemon started), and `blocked` is how many addresses are dropped now.

`attachments[].state`: `starting`, `connecting`, `attached`, `waiting`
(see `last_error`), `lost`, `detached`.

`links` describes [reverse connect](reverse-connect.md): `direction` is
`out` when this node connects to the peer and `in` when the peer connects
here; `waiting` is the number of idle connections open now (0 with a
`last_error` while it cannot connect). `uses` is true on an `in` link when the
peer said it can use devices too (an ESP32 board cannot).

## GET /local

Local USB devices.

```json
[{
  "busid": "1-1.3", "key": "10c4:ea60:1c28...", "vid": "10c4", "pid": "ea60",
  "manufacturer": "ITead", "product": "Sonoff Zigbee 3.0 USB Dongle Plus",
  "serial": "1c28...", "speed": 2, "class": "vendor",
  "in_use": true, "in_use_by": "homeserver", "present": true,
  "driver": "usbip-host", "shared": true
}]
```

`mode` is `serial` for a device shared as a serial port (omitted for
USB/IP). `can_serial` says the device looks like a serial adapter or has a
serial port now, and `serial_port` is that port (`/dev/ttyUSB0`, `COM3`)
while the system has one.

`speed`: 1 low, 2 full (12 Mbit/s), 3 high (480 Mbit/s), 5 super (5 Gbit/s),
6 super+.

## GET /remote?peer=NAME

Devices `NAME` shares with this node (same fields as `/local` without
`driver` and `shared`). `in_use_by` is `you` or `another node`. A share whose
device is unplugged appears with `present: false` and only `key` set.
`modes` is `["usbip", "serial"]` when this node may choose how to attach the
device, and left out otherwise; `mode` is how it is offered now.

## POST /share

```json
{"device": "10c4:ea60", "allow": ["homeserver"], "mode": "serial", "baud": 115200}
```

`mode` is `usbip`, `serial`, or left out to keep the mode of an existing
share (USB/IP for a new one). `baud` is the rate plain socket clients get in
serial mode. `"keep_allow": true` leaves the allow list of an existing share
as it is (to change the mode alone). Status lists each share with its
`mode`, and sessions with `serial: true` for a serial port in use.

Returns `{"device": "<stored key or busid>"}`.

## POST /unshare

```json
{"device": "10c4:ea60"}
```

## POST /pair-code

No body. Returns `{"code": "7KQD-9MXA-3TRW", "expires": "2026-11-21T07:15:53Z"}`.

## POST /pair

```json
{"addr": "loft-pi.local:3241", "code": "7KQD-9MXA-3TRW", "reverse": false}
```

Returns `{"name": "loft-pi"}`. May take a few seconds (it connects to the peer).
`reverse` (optional) pairs both ways: the peer may use this node's shares too.

## POST /both-ways

```json
{"name": "loft-pi", "on": true}
```

Sets whether a peer this node paired to may use this node's shares in return.
`on` trusts it and turns reverse connect on; `off` undoes both and ends the
sessions it may no longer have.

## POST /reverse

```json
{"name": "loft-pi", "on": true}
```

Turns reverse connect to a peer on or off. `on` also trusts the peer; `off`
leaves the trust.

## POST /settings

```json
{"paired_only": false}
```

Changes node settings; fields left out stay as they are. Saved to the config.

## POST /unpair

```json
{"name": "loft-pi"}
```

## POST /attach, POST /detach

```json
{"peer": "loft-pi", "device": "10c4:ea60:1c28...", "mode": "serial", "listen": "127.0.0.1:7000"}
```

For `attach`, `mode` (optional) is `usbip` or `serial`: how this node wants
the device. Left out, it is used as it is offered. `listen` (optional) is the
local address of a serial port.

`attach` returns at once; follow progress in `/status`.
