# Home Assistant

The usb-bridge app for Home Assistant OS lets Home Assistant use a USB device
plugged into another machine, such as a Zigbee or Z-Wave stick on a Raspberry
Pi in the middle of the house, or at another site. Home Assistant sees the
device as if it were plugged in locally: it appears under Settings > System >
Hardware with its usual `/dev/serial/by-id/...` name, and Zigbee2MQTT, ZHA or
Z-Wave JS use it unchanged.

It also works the other way round: Home Assistant can share its own USB
devices with other machines.

Because the device is reached over the network, a Home Assistant VM no longer
needs USB passthrough, so it can be moved between virtualisation hosts.

The app's page in the sidebar is the same as the [desktop app](gui.md):

![Peers in the Home Assistant app](../images/ha-peers.png)

## Installing

The app lives in its own repository, `usb-bridge-ha`. It is not yet published
as ready-made images, so install it as a local app. First build the
`usbbridge` binaries for amd64 and arm64 (see the repository's README for
where they go). Then copy the `usb-bridge` folder of that repository to
`/local_apps/usb_bridge` on Home Assistant (with the Samba or Terminal & SSH
app), then Settings > Apps > App store > ⋮ > Check for updates, and install
**usb-bridge**. Start it and turn on **Show in sidebar**.

It runs on 64 bit Intel/AMD (Home Assistant OS VMs, mini PCs) and 64 bit ARM
(Raspberry Pi 4 and 5, Home Assistant Green and Yellow).

## Options

| Option | Meaning |
|---|---|
| Node name | The name other machines see. Used the first time the app starts; after that the saved name is kept. Default `homeassistant`. |
| Link timeout | Seconds a stalled connection is kept before reconnecting (20 to 900, default 120). Raise it for mobile links with long outages. |
| Debug logging | More detail in the app's log. |

TCP port 3241 is opened on Home Assistant for other machines to connect to.
You can clear it under Network if every other machine uses reverse connect.

## Using a Zigbee stick on another machine

1. Install usb-bridge on the machine with the stick ([Linux](install-linux.md),
   [Windows](install-windows.md)) and share the stick there:
   `sudo usbbridge share 10c4:ea60`.
2. On that machine run `sudo usbbridge pair-code`.
3. In Home Assistant open **USB bridge** in the sidebar, choose **Pair with a
   machine**, and enter the other machine's address and the code.
4. Under **Peers** choose the machine and **Attach** the stick.
5. Point Zigbee2MQTT or ZHA at the stick's `/dev/serial/by-id/...` path
   (shown under Settings > System > Hardware). Use the by-id path, which stays
   the same across reconnects, not `/dev/ttyUSB0`.

The attachment is kept: after a restart of Home Assistant, the app or the
other machine, and after network outages, the stick comes back by itself.

### When the stick is at another site

If the machine with the stick cannot accept connections (4G, CGNAT, no port
forward), turn the direction round with [reverse connect](reverse-connect.md):
show the pairing code in Home Assistant, and on the other machine run
`sudo usbbridge pair HOME-ADDRESS CODE --reverse`. Home Assistant must then be
reachable from that site on TCP 3241 (a port forward or a VPN).

## Sharing Home Assistant's own devices

Under **This machine**, choose **Share** on a device. Machines that paired
with Home Assistant using its code can then attach it.

## Permissions

The app needs more access than most apps, and Home Assistant shows a lower
security rating for it:

* **Kernel modules**: it loads the kernel's USB/IP drivers (`vhci-hcd` to
  attach, `usbip-host` to share), which Home Assistant OS includes.
* **SYS_ADMIN, no AppArmor profile**: Home Assistant mounts `/sys` read-only
  in apps, and attaching and sharing write to it, so the app remounts it
  writable when it starts. The default AppArmor profile forbids that.
* **USB and udev access**: to list and share this machine's USB devices.

It does not need full access, and Protection mode can stay on.

The sidebar page is only reachable through Home Assistant (ingress), which
logs users in; the app refuses the page from anywhere else.

## Things to know

* Besides this app, an ESP32 board can publish its own status to Home
  Assistant over MQTT. That is a separate feature of the board, described in
  the [ESP32 guide](../../firmware/esp32/README.md#using-the-mosquitto-broker-app-in-home-assistant-alongside-zigbee2mqtt).
* Stopping or updating the app detaches its devices until it starts again,
  so Zigbee2MQTT or ZHA see the stick disappear for a few seconds and
  reconnect. The app starts before Home Assistant itself when the machine
  boots.
* The usb-bridge command line is not available inside Home Assistant; use the
  sidebar page.
* A Zigbee stick needs very little bandwidth and works well over a LAN or a
  mobile link. See [Devices and links](devices.md) for other devices.
