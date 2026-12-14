# usb-bridge manual

1. [Quick start](quick-start.md): share a device and use it elsewhere in five minutes.
2. Installing
   * [Linux](install-linux.md) (including Raspberry Pi)
   * [Windows](install-windows.md)
   * [Home Assistant](home-assistant.md): the usb-bridge app for Home Assistant OS
   * [Headless installs](headless.md): the web page on a Raspberry Pi, thin
     client or NUC with no screen
   * [ESP32-S3 and ESP32-P4 boards](../../firmware/esp32/README.md): share a
     dongle (or, on the P4, several devices behind a hub) from a small board
     over Wi-Fi or a cable
3. Using it
   * [Desktop app](gui.md) (Windows and Linux)
   * [Tray icon](tray.md) (Windows and Linux)
   * [Terminal UI](tui.md) (`usbbridge tui`, also over SSH)
   * [Command reference](commands.md): every `usbbridge` command and option.
   * [Reverse connect](reverse-connect.md): when the machine with the device
     cannot accept connections (4G, CGNAT, no port forward).
4. [Configuration](configuration.md): `config.json`, ports, link timeout, files.
5. [Security](security.md): pairing, trust, keys, what is exposed.
6. [Devices and links](devices.md): what works well remotely, and on which links.
7. [Troubleshooting](troubleshooting.md)
8. [How it works](how-it-works.md)
9. [Control API](api.md): for the TUI, the GUI and your own tools.

Words used in this manual:

* **Node**: a computer running the usb-bridge daemon.
* **Share**: make a local USB device available to other nodes.
* **Attach**: plug a device that another node shares into this computer.
* **Peer**: another node this one is paired with.
* **Busid**: where a device is plugged in, like `3-1` (Linux) or `2-4` (Windows).
* **Key**: a device's identity, `vid:pid:serial` like `10c4:ea60:1c28...`.
  Shares and attachments use the key, so they follow the device to another port.
