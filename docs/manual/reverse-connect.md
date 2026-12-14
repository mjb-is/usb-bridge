# Reverse connect

Normally the machine that uses a device connects to the machine that
has it, so the machine with the device has to accept incoming
connections on TCP 3241. Often it cannot:

* it is on a mobile (4G/5G) connection, where the provider shares one public
  address between many customers (CGNAT) and nothing can connect in;
* it is behind a router you cannot set a port forward on;
* you would rather not open a port at that site at all.

With reverse connect the machine with the device connects out instead.
It keeps a couple of connections open to the other machine, and the other
machine uses those connections exactly as if it had connected itself. Only
the machine that uses the device needs to be reachable: usually your home or
office, where you control the router.

```
 Field site (4G, no incoming)                       Home (port 3241 open)
 ┌──────────────────────────┐   connects out        ┌──────────────────────┐
 │ Zigbee dongle ── usb-    │ ════════════════════▶ │ usb- ── /dev/ttyUSB0 │
 │                 bridge   │   TLS 1.3, paired     │ bridge               │
 └──────────────────────────┘                       └──────────────────────┘
```

The traffic is the same encrypted, paired TLS 1.3 tunnel as a normal
connection; there is no VPN and no server in the middle.

The open port at home only lets paired machines in (the
[paired only listener](security.md#paired-only-listener-on-by-default), on by
default): pair while the home machine shows a pairing code, and anything else
on the internet that finds the port is turned away during the TLS handshake.

## Setting it up

On home (the machine that will use the device, and that the field site
can reach):

```
sudo usbbridge pair-code
```

On the field site (the machine with the device), pair towards home with
`--both-ways` (`--reverse` is the same option), and share the device:

```
sudo usbbridge pair home.example.org 7KQD-9MXA-3TRW --both-ways
sudo usbbridge share 10c4:ea60
```

Back on home, use it as usual (the field site shows as a peer with no
address, "connects to us"):

```
sudo usbbridge remote field
sudo usbbridge attach field 10c4:ea60
```

`home.example.org` must reach home from the field site: a public address or
dynamic DNS name with TCP 3241 forwarded to the home machine, or a VPN
address. In the desktop app, the web page and the terminal UI, choose **Both
ways** in the pairing form.

## Turning it on or off later

On the machine with the device:

```
sudo usbbridge both-ways home on
sudo usbbridge both-ways home off
```

This works for peers this machine paired *to* (it needs their address). In
the terminal UI press `v` on the peer; in the desktop app and the web page use
the **Both ways** button on the peer.

Turning it off closes the connections, withdraws the trust and detaches any
device the other machine is using from here. `usbbridge reverse home off`
only stops new connections: a device already in use stays attached until it is
detached or the link drops, and the trust stays.

## Trust

Normally pairing does not let the node that issued the code use the other
node's devices (see [Security](security.md)). Reverse connect is a request
to do exactly that, so it also marks the peer as trusted on the machine
with the device: the peer may use every share there that has no allow list.
To limit it, share with `--allow`. `both-ways PEER off` and `unpair` remove
the trust; `reverse PEER off` keeps it.

## Status

`usbbridge status` shows the link next to the peer:

```
Peers (1):
  home  home.example.org:3241  a4dd-b404-c96a-4f52  reverse out (connects to it): connected
```

and on home:

```
Peers (1):
  field  (connects to us)  fed4-620b-9b24-59ea  reverse in (it connects here): connected
```

If the field site cannot connect, its status shows the reason (for example
"connection refused" or "i/o timeout") and it keeps retrying, backing off
up to 30 seconds between tries.

## How it behaves on poor links

The connections use the same keepalive and [link timeout](configuration.md)
as normal connections, so a mobile link that stalls for a minute does not
drop the device. In testing, a 60 second outage left the device attached and
working afterwards. When a connection does die, the field site opens a new
one and the device is attached again by itself, as after any other outage.

## Limits

* One side must still accept a connection: reverse connect turns the
  direction around, it does not get through two blocked sites. Connecting
  two sites that are both behind CGNAT needs a relay; that is on the
  [roadmap](../../ROADMAP.md).
* A peer that only connects in (no address here) can only be reached while
  its reverse connections are up. A request waits up to 10 seconds for one.
