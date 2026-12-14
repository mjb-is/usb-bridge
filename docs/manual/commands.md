# Command reference

```
usbbridge [--dir DIR] <command> [arguments]
```

All commands except `daemon`, `service`, `discover`, `web`, `help` and `version` talk to the running
daemon through its control socket, so the daemon must be running. They need
root / Administrator, or membership of the `usb-bridge` group on Linux.

**Global option**

| Option | Meaning |
|---|---|
| `--dir DIR` | Use `DIR` for state and the control socket instead of the system location (`/var/lib/usb-bridge` + `/run/usb-bridge/ctl.sock`, or `C:\ProgramData\usb-bridge`). For testing several nodes on one machine. |

## Devices given as arguments

Wherever a command takes `DEVICE`, you can write:

* a **busid** such as `3-1` (this exact port),
* `vid:pid` such as `10c4:ea60` (must match exactly one device),
* the full **key** `vid:pid:serial`, as shown by `local` and `remote`,
* `vid:pid@busid` for one of two or more devices of the same model without
  a serial number (shown that way by `local` and `remote` while both are
  plugged in).

## Running the node

### `daemon [--listen ADDR] [--name NAME] [--link-timeout SECONDS] [--debug] [--web ADDR ...]`

Runs the node in the foreground. Normally started by the service.

| Option | Meaning |
|---|---|
| `--listen ADDR` | Address and port to accept peers on, saved to the config. Default `:3241`. |
| `--name NAME` | Node name on first start (default: host name). Letters, digits, `.`, `_`, `-`; up to 63 characters. |
| `--link-timeout SECONDS` | How long a stalled link is kept before reconnecting (20 to 900, default 120). Saved. |
| `--rto-min MS\|off\|default` | Linux: the minimum TCP retransmit timeout, in milliseconds (1 to 200), that the node sets on connections it uses to attach a peer's device. `off` turns it off, `default` means 60. Saved. See [Quick resends to an ESP32 board](configuration.md#quick-resends-to-an-esp32-board). |
| `--debug` | More detailed log (including each refused connection). |
| `--no-mdns` | Do not answer `discover` (mDNS) questions about this node. |
| `--no-share` | Do not share this computer's devices, and give back any shared before. The Windows setup program sets it when sharing is not chosen. |
| `--paired-only on\|off` | `on` (the default): only paired keys finish the TLS handshake, new keys only while a pairing code is active. `off`: any key does and unpaired ones are refused afterwards. Saved, so a service started with it sets it again at every start. See `paired-only` below. |
| `--web ADDR` | Also serve the web interface (the desktop app's screens in a browser) on this address, for example `:8443`. HTTPS and a password by default. See [Headless installs](headless.md). Not saved. |
| `--web-allow LIST` | Who may reach the web interface besides this machine (loopback): addresses and ranges such as `192.168.1.0/24,10.0.0.5`, or `any`. Everything else gets "forbidden". Default: loopback only. |
| `--web-login on\|off\|auto` | The web page password. `auto` (default) is on, except when `--web-allow` names only Home Assistant's ingress proxy (`172.30.32.x`), which logs users in itself. `off` anywhere else logs a warning: everyone allowed controls the node. |
| `--web-tls on\|off\|auto` | HTTPS. `auto` (default) is on except behind Home Assistant ingress. The certificate is made at start from the node key (self-signed), unless `--web-cert` is given. |
| `--web-cert FILE --web-key FILE` | Your own certificate and key (PEM), for example from Let's Encrypt. Read again when the file changes. |

### `web reset-password` and `web set-password`

`web reset-password` puts the web page password back to the default,
`admin`, and ends every web login. It is the way back in when the password
is forgotten, so it needs access to the state directory (root on Linux,
Administrator on Windows). `web set-password` sets it from standard input
(8 characters or more), for scripted installs:
`printf '%s' "$PW" | sudo usbbridge web set-password`.

### `service install [DAEMON OPTIONS] | uninstall | start | stop` (Windows)

Installs `usbbridge daemon` as the Windows service `usb-bridge` (automatic
start, restart on failure), removes it, or starts/stops it. Options after
`install` are passed to the daemon, for example
`usbbridge service install --web :8443 --web-allow any`. On Linux use
`install.sh` (and its `--web` option).

### `tui`

A full-screen terminal interface: tabs for Overview, This machine (share and
unshare with `s`), Peers (list a peer's devices with `enter`, attach with
`a`, or a serial adapter the other way with `m`, unpair with `u`, both ways on
or off with `v`) and Attachments
(detach with `d`); `o` on Overview turns paired only on or off. `c` shows a pairing
code, `p` pairs with another machine, `?` lists all keys, `q` quits. It
refreshes every two seconds and works over SSH. See [Terminal UI](tui.md).

### `discover [--seconds N] [--json]`

Lists the usb-bridge nodes on the local network that answer a multicast
DNS question (UDP 5353): other machines running the daemon and ESP32
boards (S3 and P4). For each: name, address to pair with, role (share, use or both),
key fingerprint, and the web page if it has one. Listens 3 seconds by
default. mDNS stays on the local network: nodes across a VPN or the
internet are paired by address as before.

Every daemon answers these questions about itself (as
`usb-bridge-NAME.local`, service `_usb-bridge._tcp`) unless started with
`--no-mdns`. It shares UDP 5353 with Avahi, Bonjour or Windows' own mDNS.

### `status`

This node's name, key fingerprint, listen address, peers (with the state of
any [reverse connect](reverse-connect.md) link), shared devices, devices in
use by peers, and attachments with their state:

| State | Meaning |
|---|---|
| `attached` | in use on this machine |
| `connecting` | trying now |
| `waiting` | the last try failed; the reason is shown; retrying with back-off (1 s up to 30 s) |
| `lost` | the connection just ended; reconnecting |

## On the machine with the device

### `local`

Lists USB devices on this machine with busid, key, class, speed, whether
shared, how (`USB/IP` or `serial`), who is using it, and the serial port
(`/dev/ttyUSB0`, `COM3`) the system made for it when there is one.

### `share DEVICE [--allow PEER,PEER...] [--serial [--baud N] | --usbip]`

Shares a device. Without `--allow` it is usable by every trusted peer
(nodes that paired using a code from this machine). With `--allow`, only the
named peers (trusted or not). Running `share` again on a shared device
with `--allow` (or with neither `--allow` nor a mode) replaces its allow list.

`--usbip` (the default for a new share) plugs the whole device into the other
machine over USB/IP. `--serial` shares a USB serial adapter as a network
serial port instead, the same way an ESP32 does in serial mode: this machine
keeps the adapter, opens its serial port (a `ttyUSB` or `ttyACM` device on
Linux and the Raspberry Pi, a COM port on Windows) and carries only its data.
CDC ACM, CP210x, CH34x and FTDI adapters work, whatever the system has a
serial driver for. While a device is in serial mode it is not bound to
usbip-host or usbipd-win. Choosing a mode alone (`share KEY --serial`) keeps
who may use an existing share. `--baud` is the rate a plain socket client
gets (default 115200 8N1); a client that speaks RFC 2217 sets its own baud
rate, format, DTR and RTS, and sees CTS, DSR, RI and DCD change.

One program at a time uses a serial port. A new connection from the same
node takes over from the old one; another node is refused with "in use by
NAME" until it is free. The machine that uses the port attaches it with
`attach`, exactly as for an ESP32 (see below). Linux and the Raspberry Pi
need no extra driver for serial mode. On Windows the adapter needs its normal
COM port driver and must not be bound in usbipd-win (usb-bridge unbinds it
when you choose serial); usbipd-win is still needed to list the devices.

A device without a serial number is shared by port (busid), so plugging
an identical device into another port does not share it too.

### `unshare DEVICE`

Stops sharing, ends any session using it and gives the device back to the
local system.

### `pair-code`

Prints a one-time pairing code, valid for 10 minutes. Issuing a new code
cancels the previous one. While a code is active the pairing window is open:
a machine this node does not know yet can connect to pair. The window closes
when the code is used, expires or is burned by wrong guesses.

## On the machine that wants to use a device

### `pair HOST[:PORT] CODE [--both-ways]`

Pairs with the node at `HOST` using a code it issued. This node can then use
the devices `HOST` shares, and not the other way round. Spaces, dashes and
letter case in the code do not matter.

With `--both-ways`, `HOST` can use the devices shared here in return: this
node trusts it and keeps connections open to it, so it works even when `HOST`
cannot connect here. `--reverse` is the same option by its older name. See
[Reverse connect](reverse-connect.md).

### `both-ways PEER on|off`

Turns both ways on or off later. `PEER` must be one this node paired to (it
needs the address). `off` withdraws the trust and ends any session `PEER` has
with a device here, except for devices shared with it by name (`share
--allow`). This node can still use what `PEER` shares.

### `reverse PEER on|off`

Starts or stops the connections this node keeps open to `PEER`. `on` is the
same as `both-ways PEER on`; `off` stops new connections but leaves the trust
and any device in use. See [Reverse connect](reverse-connect.md).

### `remote PEER`

Lists the devices `PEER` shares with this node: busid, key, class, speed,
state (`free`, `in use (by you)`, `in use (by another node)`, `unplugged`)
and mode (`USB/IP`, or `serial` for a device shared as a serial port, by an
ESP32 or by a Linux or Windows node).

### `attach PEER DEVICE [--usbip | --serial [--listen HOST:PORT]]`

Attaches a remote device and keeps it attached (remembered across restarts).
Prefer the full key: it survives the device moving to another port on the peer.

A USB serial adapter can be used in two ways, and this node chooses:

* `--usbip`: the adapter is plugged in here, and this computer's own driver
  gives it a port (`/dev/ttyUSB0`, `COM3`).
* `--serial`: the other node keeps the adapter and offers its serial port,
  which appears here as a network address.

The other node switches the device over if it has to. It refuses while a third
node is using the device. The choice is remembered, so it is asked for again
each time the device is attached. With neither option the device is used as it
is offered. Nodes older than 0.4.0 do not offer the choice.

A device in serial mode (an ESP32 or a Linux or Windows node drives the
serial adapter itself, see
[serial bridge mode](../../firmware/esp32/README.md#serial-bridge-mode)) is
not plugged in here. It is offered as a network serial port on
`127.0.0.1:7000` (the first free port from 7000, kept in the config), or on
`--listen HOST:PORT`. Programs open it directly: Zigbee2MQTT with
`port: tcp://127.0.0.1:7000`, ZHA and zigpy with `socket://127.0.0.1:7000`,
pyserial and ser2net style tools with `rfc2217://127.0.0.1:7000`. A program
that speaks RFC 2217 sets its own baud rate and DTR and RTS; others get the
line settings chosen on the ESP's page. `usbbridge status` shows the
address. The port has no password: keep it on `127.0.0.1` unless the
network it listens on is trusted.

### `detach PEER DEVICE`

Detaches it and stops reconnecting. Use the same `DEVICE` text as for `attach`.

## Other

### `unpair PEER`

Forgets a peer: removes it, its attachments and its name from allow lists,
and ends its sessions. A share that only that peer was allowed to use stays
closed rather than opening to everyone.

### `paired-only on|off`

Who may connect to this node. `on` (the default): only paired machines, and a
new machine only while a pairing code is active; any other key is turned
away during the TLS handshake, and an address that keeps trying is dropped
before TLS for a while. `off`: any machine can set up the encrypted
connection and an unpaired one is then refused. Applies to the next
connection and is saved. `status` shows the setting, whether pairing is open
and how many connections were refused. See
[Security](security.md#paired-only-listener-on-by-default).

### `version`

Prints the version.

### `help`

Prints the command summary (also `--help` and `-h`).
