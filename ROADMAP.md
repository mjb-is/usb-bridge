# Roadmap

Rough order. Nothing here is promised; it is the plan.

## Done recently
- **ESP32-S3 as a sharing device** (`firmware/esp32`, ESP-IDF 5.5, not an
  ESPHome component): USB/IP mode, so the PC attaches the real device with
  its own drivers (full speed, simple hubs, several devices); pairing both
  ways and reverse connect; up to 4 paired nodes, one user per device and
  per device access lists; an HTTPS web page (status, pairing, settings,
  firmware update with rollback, self-signed certificate or your own);
  setup network with WPA2 and captive portal; mDNS discovery; virtual test
  devices for testing without hardware. See [What works on the ESP32](firmware/esp32/README.md#what-works-on-the-esp32).
- **Discovery of machines on the local network (mDNS)**: the daemons and
  the ESP32 announce themselves; `usbbridge discover` and the pairing
  dialogs list what they find, so pairing does not need an address.
- **Packages**: `.deb`, `.rpm` and Arch packages for amd64 and arm64, and a
  Windows installer (MSI) with the service, the desktop app, a firewall
  rule, the web page option and the usbip-win2 client driver; sharing from
  Windows as a setup option (usbipd-win, with plain USB/IP on 3240 blocked);
  x64 and ARM64 builds.
- **Paired only listener** (default on): an internet-facing port lets in only
  paired keys, and new keys only while a pairing code is shown.
- **Headless web page** for any install (Raspberry Pi, thin client, NUC
  without a screen): HTTPS with a certificate from the node key or your own,
  a login (default `admin`, pairing and sharing refused until changed),
  sessions and login limits, and `install.sh --web` to turn it on. See
  [Headless installs](docs/manual/headless.md).
- **Home Assistant app** (`usb-bridge-ha`): the desktop app's screens in the
  Home Assistant sidebar; attach and share on Home Assistant OS, so a Home
  Assistant VM no longer needs USB passthrough and can move between hosts.
- **Reverse connect**: the machine with the device connects out, so only one
  side needs to accept connections (4G/CGNAT sites work without a VPN).
- **Terminal UI** (`usbbridge tui`).
- **Desktop app** for Windows and Linux (`usbbridge-gui`).
- **ESP32 serial bridge mode** (built, tested with the test devices on the
  board): per device, the ESP drives a CDC ACM, CP210x, CH34x or FTDI
  serial adapter itself and carries only the serial data, line settings
  and DTR/RTS; the computer offers it as a network serial port that
  Zigbee2MQTT (`tcp://`), ZHA (`socket://`) and pyserial (`rfc2217://`)
  open directly, with no USB/IP driver. About 2.8 times the streaming
  speed of USB/IP over the same Wi-Fi. USB/IP stays the default.
- **ESP32 wired or wireless** (built; untested with a real W5500): W5500
  SPI Ethernet with Network Auto, Wired or Wi-Fi, profiles for the
  Waveshare ESP32-S3-ETH and a module on the GoouuuTech board.
- **ESP32 Home Assistant entities** over MQTT discovery (opt in, tested on a
  test Home Assistant): links, devices, who has them, mode, network,
  firmware, restart and "Show pairing code" buttons.

## Next for the desktop app
- Tray icon with status and quick attach/detach (Wails v2 has no tray; needs
  Wails v3 or a separate tray helper).
- Show device names, not only keys, for attachments.
- A Linux desktop entry and package for the app (the Windows installer
  includes it).

## Next
- **ESP32 on real sticks**: a Zigbee coordinator (Sonoff ZBDongle-P,
  CP2102) and a 433 MHz serial stick in both modes (USB/IP and serial
  port), a thumb drive, a Bluetooth dongle, unplug and replug, a hub, and a
  real W5500. Waiting for the board's 5 V output to be enabled (IN-OUT
  pads).
- ESP32: MQTT over TLS to the broker; serial mode on the Linux and Windows
  nodes too (share a local serial adapter as a network serial port).
- Packages, next steps: code signing for the MSI and its programs, signed
  package repositories (apt, dnf), a Linux desktop app package, and a test
  of the ARM64 Windows build on ARM64 hardware (built and checked, never
  run).
- **Home Assistant app: publish it.** Built and tested as a local app
  (repository `usb-bridge-ha`); next: prebuilt images on a registry so it
  installs from a repository URL, an icon, a test with a real Zigbee
  coordinator in Zigbee2MQTT and ZHA, and ESP32 boards found by mDNS listed
  for pairing (the app's pairing dialog already lists what mDNS finds; the
  app needs `host_network: true` for multicast to reach it, and a binary
  built from this branch).
- Coral USB accelerator test, after the remote site trial: it changes USB ID when its
  firmware loads (so the share must follow the new ID), and every detection
  is several round trips. Measure Frigate inference time on the LAN and over
  the internet against a local Coral before recommending it.
- Prove live migration of a VM using an attached device (expected to behave
  like a short link pause, which is already tested).
- Connections where **neither** side can accept one (both behind CGNAT): QUIC
  with NAT hole punching, a meeting point so the two find each other, and a
  small self-hostable relay for networks where hole punching fails.
- Per-device "works well remotely" hints (fine: dongles, serial, printers;
  warn: webcams and storage over slow links).
- Storage shared as a network block device (NBD/iSCSI) instead of raw USB,
  where that is the better fit.

## Ideas (to do, not started)
- Android client.
- macOS client (needs a DriverKit virtual host controller; hard).
