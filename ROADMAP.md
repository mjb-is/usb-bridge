# Roadmap

This is the plan, in rough order. Nothing here is promised.

## Done so far

- ESP32-S3 as a sharing device (`firmware/esp32`, ESP-IDF 5.5, not an ESPHome
  component). USB/IP mode, so the computer attaches the real device with its
  own drivers (full speed, simple hubs, several devices). Pairing both ways
  and reverse connect. Up to 4 paired nodes, one user per device and per
  device access lists. An HTTPS web page (status, pairing, settings, firmware
  update with rollback, self-signed certificate or your own). A setup network
  with WPA2 and a captive portal. mDNS discovery. Virtual test devices for
  testing without hardware. See [What works on the ESP32](firmware/esp32/README.md#what-works-on-the-esp32).
- Discovery of machines on the local network (mDNS). The daemons and the
  ESP32 announce themselves, and `usbbridge discover` and the pairing dialogs
  list what they find, so pairing does not need an address.
- Packages: `.deb`, `.rpm` and Arch packages for amd64 and arm64, and a
  Windows installer (MSI) with the service, the desktop app, a firewall rule,
  the web page option and the usbip-win2 client driver. Sharing from Windows
  is a setup option (usbipd-win, with plain USB/IP on TCP 3240 blocked). The
  Windows builds are for x64 and ARM64.
- Paired only listener (default on). An internet-facing port lets in only
  paired keys, and new keys only while a pairing code is shown.
- Headless web page for any install (Raspberry Pi, thin client, NUC without a
  screen): HTTPS with a certificate from the node key or your own, a login
  (default `admin`, pairing and sharing refused until changed), sessions and
  login limits, and `install.sh --web` to turn it on. See
  [Headless installs](docs/manual/headless.md).
- Home Assistant app (`usb-bridge-ha`): the desktop app's screens in the Home
  Assistant sidebar, with attach and share on Home Assistant OS, so a Home
  Assistant VM no longer needs USB passthrough and can move between hosts.
- Reverse connect: the machine with the device connects out, so only one side
  needs to accept connections (4G and CGNAT sites work without a VPN).
- Terminal UI (`usbbridge tui`).
- Desktop app for Windows and Linux (`usbbridge-gui`).
- ESP32 serial bridge mode (built, and tested with the test devices on the
  board). Per device, the ESP drives a CDC ACM, CP210x, CH34x or FTDI serial
  adapter itself and carries only the serial data, line settings and
  DTR/RTS. The computer offers it as a network serial port that Zigbee2MQTT
  (`tcp://`), ZHA (`socket://`) and pyserial (`rfc2217://`) open directly,
  with no USB/IP driver. It streams about 2.8 times faster than USB/IP over
  the same Wi-Fi. USB/IP stays the default.
- ESP32 wired or wireless (built, untested with a real W5500): a W5500 SPI
  Ethernet module with Network Auto, Wired or Wi-Fi, and profiles for the
  Waveshare ESP32-S3-ETH and a module on the GoouuuTech board.
- ESP32 Home Assistant entities over MQTT discovery (opt in, tested against a
  test Home Assistant): links, devices, who has them, mode, network,
  firmware, restart and "Show pairing code" buttons.

## Next for the desktop app

- A tray icon with status and quick attach and detach (Wails v2 has no tray,
  so this needs Wails v3 or a separate tray helper).
- Show device names, not only keys, for attachments.
- A Linux desktop entry and package for the app (the Windows installer
  includes it).

## Next

- ESP32 on real sticks: a Zigbee coordinator (Sonoff ZBDongle-P, CP2102) and
  a 433 MHz serial stick in both modes (USB/IP and serial port), a Z-Wave
  stick, a Bluetooth dongle, a thumb drive, unplug and replug, a hub, and a
  real W5500 module. These are expected to work but are not yet tested on
  hardware. The test boards need their 5 V output enabled first (bridge the
  IN-OUT pads on the GoouuuTech board).
- ESP32: MQTT over TLS to the broker, and serial mode on the Linux and
  Windows nodes too (share a local serial adapter as a network serial port).
- Packages: code signing for the MSI and its programs, signed package
  repositories (apt, dnf), a Linux desktop app package, and a test of the
  ARM64 Windows build on ARM64 hardware (built and checked, never run).
- Home Assistant app: publish it. It is built and tested as a local app
  (repository `usb-bridge-ha`). Next: prebuilt images on a registry so it
  installs from a repository URL, a test with a real Zigbee coordinator in
  Zigbee2MQTT and ZHA, and ESP32 boards found by mDNS listed for pairing
  (the app's pairing dialog already lists what mDNS finds, but the app needs
  `host_network: true` for multicast to reach it, and a build of usb-bridge
  that includes discovery).
- Test a Coral USB accelerator: it changes its USB ID when its firmware
  loads (so the share must follow the new ID), and every detection is several
  round trips. Measure inference time in a video recording application on the
  LAN and over the internet against a local accelerator before recommending
  it.
- Prove live migration of a VM using an attached device. It is expected to
  behave like a short link pause, which is already tested.
- Connections where neither side can accept one (both behind CGNAT): QUIC with
  NAT hole punching, a meeting point so the two find each other, and a small
  self-hostable relay for networks where hole punching fails.
- Per-device "works well remotely" hints (fine: dongles, serial, printers;
  warn: webcams and storage over slow links).
- Storage shared as a network block device (NBD or iSCSI) instead of raw USB,
  where that is the better fit.

## Ideas, not started

- An Android client.
- A macOS client (needs a DriverKit virtual host controller, which is hard).
