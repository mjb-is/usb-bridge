# Desktop app (usbbridge-gui)

A window for the same things the command line does: see this computer's USB
devices and share them, pair with other machines, attach their devices, and
watch the state of everything. It controls the local usb-bridge service,
which must be installed and running ([Linux](install-linux.md),
[Windows](install-windows.md)); closing the app does not stop sharing or
attachments.

## Starting it

* **Windows:** run `usbbridge-gui.exe`. It asks for Administrator rights,
  which the service's control socket requires.
* **Linux:** run `usbbridge-gui` as your normal user. Your user must be in the
  `usb-bridge` group (the installer adds the user who ran it; log out and in
  again once). It needs GTK 3 and WebKitGTK 4.1 (`libwebkit2gtk-4.1-0`),
  present on most desktops. Download `usbbridge-gui-VERSION-linux-amd64` for
  x86-64 or `usbbridge-gui-VERSION-linux-arm64` for a Raspberry Pi 4 or 5 (or
  any other 64 bit ARM machine) running a 64 bit desktop, make it executable
  (`chmod +x`) and run it. It is a separate download, not part of the `.deb`,
  `.rpm` or Arch packages. On a machine with no screen use the web page
  instead ([Headless installs](headless.md)).

If the app shows a red banner saying it cannot reach the service, start the
service, and check the group membership or Administrator rights.

![Overview](../images/gui-linux-overview.png)

## The views

* **Overview**: counts of peers, shared devices, devices in use by peers and
  devices attached here; what is in use by whom; this computer's name, key
  and abilities; and **Who can connect**: paired machines only (the
  default; a new machine only while a pairing code is shown) or any machine.
  Under it: whether pairing is open now, and how many unpaired connections
  were refused. See [Security](security.md#paired-only-listener-on-by-default).

![Who can connect](../images/web-who-can-connect.png)

* **This machine**: the USB devices plugged into this computer. **Share**
  offers a device to paired machines (optionally only to named ones); **Stop
  sharing** gives it back to this computer. The status shows which peer is
  using a shared device. The share dialog offers **USB/IP** (the default) or,
  for a USB serial adapter, **Serial port**: this computer keeps the adapter
  and shares its serial port, for Zigbee2MQTT, ZHA and pyserial on the other
  machine. **Change** on a shared device switches between the two and keeps
  who may use it.
* **Peers**: the machines paired with this one, and how ("Uses this
  machine's devices", "This machine uses its devices", "Both ways"). Choose
  one to see what it shares with you and **Attach** a device. For a USB serial
  adapter, Attach asks how this computer uses it: as a USB device plugged in
  here, or as a serial port with a network address. **Unpair** forgets the
  machine. **Both ways: on / off** (for machines this one paired to) sets
  whether it may use the devices shared here in return; a line under the peer
  shows the state of the connection kept open for that
  ([reverse connect](reverse-connect.md)). An ESP32 board only ever shares its
  own devices, so it has no such button.
* **Attachments**: devices from other machines kept plugged into this
  computer, their state (attached, waiting with the reason, reconnecting) and
  **Detach**.

![Attachments on Windows](../images/gui-windows-attachments.png)

## Pairing

![Pairing dialog](../images/gui-windows-pair.png)

* **Show pairing code** (bottom left) on the computer that will share.
* **Pair with a machine** on the computer that will use the devices: enter
  the other computer's name or address and the code.
* Choose **One way** (the default: this computer uses the other one's devices)
  or **Both ways** (the other one can also use this computer's devices). Both
  ways is greyed out, with the reason under it, when the other one is an ESP32
  board, which can only share its own devices, or when this computer cannot
  share devices.
* If this computer has the devices but the other computer cannot connect to
  it, for example on a 4G connection, pair from this computer and choose
  **Both ways**. See [Reverse connect](reverse-connect.md).

See [Security](security.md) for what pairing allows.

## Building

`gui/build.sh linux|windows|all [VERSION]` builds into `dist/`. Linux builds
need `libgtk-3-dev` and `libwebkit2gtk-4.1-dev`; Windows builds cross-compile
from Linux without a C toolchain.
