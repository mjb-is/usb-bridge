# Quick start

This walks through sharing a Zigbee dongle plugged into a Raspberry Pi
(`loft-pi`) with a Linux server (`homeserver`). Windows works the same way;
see [Installing on Windows](install-windows.md) for the extra drivers.

## 1. Install on both machines

Follow [Installing on Linux](install-linux.md). Afterwards check the daemon is
running on each machine:

```
$ sudo usbbridge status
Node:       loft-pi (version <version>)
Key:        a63d-6d33-6ab6-1837
Listening:  [::]:3241
Can share:  true  Can attach:  true
```

The node name defaults to the host name.

## 2. Share the device (on loft-pi)

List local USB devices:

```
$ sudo usbbridge local
BUSID  KEY                                         CLASS   SPEED  SHARED  IN USE  DESCRIPTION
1-1.3  10c4:ea60:1c285272eea5ed1185d9eba32981d5c7  vendor  12M    -       -       ITead Sonoff Zigbee 3.0 USB Dongle Plus
```

Share it. Any of the busid, `vid:pid` or the full key works; usb-bridge
stores the full key so the share follows the device if it moves port:

```
$ sudo usbbridge share 10c4:ea60
Shared 10c4:ea60 as 10c4:ea60:1c285272eea5ed1185d9eba32981d5c7
```

The device disappears from loft-pi itself (for example `/dev/ttyUSB0` goes):
it now belongs to the nodes that attach it.

## 3. Pair (code from loft-pi, used on homeserver)

On loft-pi:

```
$ sudo usbbridge pair-code
Pairing code: 7KQD-9MXA-3TRW
Valid until 14:32:10, for one use.
```

On homeserver, within ten minutes:

```
$ sudo usbbridge pair loft-pi.local 7KQD-9MXA-3TRW
Paired with loft-pi.
```

Use a name or address homeserver can reach; add `:PORT` if loft-pi does not
listen on the default 3241. Pairing gives homeserver access to loft-pi's
shares, not the other way round (see [Security](security.md)). To let loft-pi
use homeserver's shares too, add `--both-ways`.

homeserver must be able to reach loft-pi on TCP 3241, so open that port in
loft-pi's firewall if it has one. If loft-pi cannot accept connections at
all (4G, no port forward), use [reverse connect](reverse-connect.md).

## 4. Attach (on homeserver)

```
$ sudo usbbridge remote loft-pi
BUSID  KEY                                         CLASS   SPEED  STATE  DESCRIPTION
1-1.3  10c4:ea60:1c285272eea5ed1185d9eba32981d5c7  vendor  12M    free   ITead Sonoff Zigbee 3.0 USB Dongle Plus

$ sudo usbbridge attach loft-pi 10c4:ea60:1c285272eea5ed1185d9eba32981d5c7
$ ls /dev/serial/by-id/
usb-ITead_Sonoff_Zigbee_3.0_USB_Dongle_Plus_1c285272eea5ed1185d9eba32981d5c7-if00-port0
```

The device keeps its usual `/dev/serial/by-id` name, so an existing
Zigbee2MQTT or ZHA configuration works unchanged.

The attachment is remembered: usb-bridge reattaches after a reboot, a network
outage, or the dongle being unplugged and plugged back in on loft-pi.

## 5. Stop

```
$ sudo usbbridge detach loft-pi 10c4:ea60:1c285272eea5ed1185d9eba32981d5c7   # on homeserver
$ sudo usbbridge unshare 10c4:ea60                                             # on loft-pi
```

After `unshare` the dongle is back on loft-pi as a normal local device.

## Without sudo

Members of the `usb-bridge` group can run these commands (and the TUI and
GUI) without sudo. The installer adds the user who ran it; log out and in
again for that to take effect.
