# Troubleshooting

Start with `usbbridge status` on both machines, then the log
(`journalctl -u usb-bridge -e` on Linux, `C:\ProgramData\usb-bridge\usbbridge.log`
on Windows).

## "cannot reach the usbbridge daemon"

The daemon is not running, or you lack access to the control socket. Run
with `sudo` / as Administrator, or add yourself to the `usb-bridge` group and
log in again. Check the service: `systemctl status usb-bridge` or
`Get-Service usb-bridge`.

## "Can share: false" or "Can attach: false"

* Linux: a kernel module is missing. `sudo modprobe usbip-host vhci-hcd`
  and see the table in [Installing on Linux](install-linux.md).
* Windows: usbipd-win (share) or usbip-win2 (attach) is not installed.

## "Sharing needs usbipd-win" or "Plugging in USB devices from other machines needs usbip-win2" (Windows)

The driver is not installed, or its service is not running. Install it with
the setup program (tick "Share this computer's USB devices" for usbipd-win),
or from the projects' own pages. No restart of usb-bridge is needed. If
usbipd-win was only just installed, restart Windows once.

Attaching a USB serial adapter as a serial port (`attach ... --serial`) works
without usbip-win2.

## The web page: forgotten password, or pairing is refused

On the machine itself run `sudo usbbridge web reset-password` (as
Administrator on Windows). The password becomes `admin` again, and pairing and
sharing from the page stay off until you change it. Pairing from the command
line is not affected.

## Pairing fails

| Message | Meaning |
|---|---|
| `no active pairing code` | the code expired (10 minutes), was used, or a newer one replaced it. Run `pair-code` again |
| `pairing code does not match` | typing error. Spaces, dashes and case do not matter; I/L read as 1 and O as 0 |
| `too many wrong pairing attempts from this address` | 3 wrong tries from this machine; issue a new code |
| `server could not prove it knows the code` | something between the machines answered instead of the real node. Check the address |
| `a different node is already paired as "x"` | a machine with that name is already paired; `unpair` it first |
| connection refused / timed out | wrong address, daemon not running, or TCP 3241 blocked |

## Attachment stays "waiting"

The reason is shown after the state:

* `does not currently share a device matching ...`: not shared, unplugged, or
  you are not allowed (check `usbbridge remote PEER`).
* `device busy (already in use)`: another node is using it.
* `this device is already attached from PEER as ...`: you attached the same
  device twice under different names (busid and key); `detach` one.
* `server key changed`: the peer was reinstalled or replaced. If expected,
  `unpair` and pair again.
* dial or timeout errors: network. usb-bridge keeps retrying (every 30 s at most).
* `PEER is not connected: it has no address here`: the peer paired with this
  machine and can only be reached through [reverse connect](reverse-connect.md).
  Turn it on there (`usbbridge reverse THIS-NODE on`) and check its status
  for the reason it cannot connect here.

## Reverse connect shows an error

On the machine with the device, `usbbridge status` shows why it cannot
connect to the peer: `connection refused` (the peer's daemon is not running
or the port is wrong), `i/o timeout` (blocked on the way: router port
forward or firewall at the peer's end), `server key changed` (the peer was
reinstalled: unpair and pair again), `this node is not paired` (the peer
unpaired this machine).

## The device appears but does not work

* Windows shows the device with a warning: install its driver (see
  [Installing on Windows](install-windows.md#device-drivers-on-the-using-side)).
* Serial programs: use the `/dev/serial/by-id/...` path, which stays the same
  across reconnects, not `/dev/ttyUSB0`.

## The sharing machine lost a device it was not sharing

usb-bridge only takes devices you share, and gives back ports when a shared
device leaves. If something stays bound, `usbbridge unshare <busid>`
releases it, or restart the service.

## Slow or stalling

See [Devices and links](devices.md). Storage and webcams need a good LAN.
On mobile links outages show as pauses; raise `link_timeout` if they are
longer than two minutes.
