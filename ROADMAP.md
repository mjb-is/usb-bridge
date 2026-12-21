# Roadmap

This is the plan, in rough order. Nothing here is promised.

## Done so far

- ESP32-S3 as a sharing device (`firmware/esp32`, ESP-IDF 5.5, not an ESPHome
  component). USB/IP mode, so the computer attaches the real device with its
  own drivers (on the S3: full speed, one simple hub, a few small devices).
  The board only shares. Pairing started from either side, and reverse
  connect. Up to 4 paired nodes, one user per device and per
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
- Desktop app for Windows and Linux (`usbbridge-gui`). It opens once: a
  second start brings the open window to the front (0.4.0).
- Tray icon for Windows and Linux (`usbbridge-tray`, 0.4.0): paired machines
  and their devices, attach and detach, pairing with machines on the network,
  and the desktop app. In the Windows installer, started at login. Tried on
  Windows 11, Linux Mint (Cinnamon) and Raspberry Pi OS (labwc).
- Pairing one way (the default) or both ways, and the user of a serial
  adapter chooses USB/IP or network serial port when attaching (0.4.0).
- ESP32-P4 (0.3.0), on the Waveshare ESP32-P4-WIFI6-DEV-KIT: high speed USB
  (480 Mbit/s) through the board's hub (three USB-A sockets), USB speed Mixed
  (high, full and low speed devices together behind hubs and USB-C docks), its
  own 100 Mbit Ethernet with Wi-Fi 6 as the fallback, room for 10 hubs and 24
  devices plugged in (5 hubs and 8 devices in use advised). Tested with a real
  Sonoff Zigbee stick, a CSR Bluetooth adapter and a thumb drive, a USB-C dock,
  and 7 hubs with 16 devices. See
  [ESP32-P4](firmware/esp32/README.md#esp32-p4-waveshare-esp32-p4-wifi6-dev-kit).
- ESP32 serial bridge mode (built, tested with the test devices on the S3 and
  with a real Sonoff ZBDongle-P on the P4). Per device, the ESP drives a CDC ACM, CP210x, CH34x or FTDI serial
  adapter itself and carries only the serial data, line settings and
  DTR/RTS. The computer offers it as a network serial port that Zigbee2MQTT
  (`tcp://`), ZHA (`socket://`) and pyserial (`rfc2217://`) open directly,
  with no USB/IP driver. It streams about 2.8 times faster than USB/IP over
  the same Wi-Fi (on the S3). USB/IP stays the default.
- ESP32-S3 wired or wireless (built, untested with a real W5500 module): a
  W5500 SPI Ethernet module with Network Auto, Wired or Wi-Fi, and profiles
  for the Waveshare ESP32-S3-ETH and a module on the GoouuuTech board. The P4
  has its own Ethernet port, tested with real cables.
- ESP32 Home Assistant entities over MQTT discovery (opt in, tested against a
  test Home Assistant): links, devices, who has them, mode, network,
  firmware, restart and "Show pairing code" buttons.

## Next for the desktop app

- Show device names, not only keys, for attachments.
- A Linux desktop entry and package for the app (the Windows installer
  includes it).

## Next

- Serial port mode with a Sonoff Zigbee stick on the ESP32-S3: the median
  round trip is about 40 ms (6 ms on the ESP32-P4), to be looked at. Opening
  it as `rfc2217://` no longer restarts it (0.4.3); it restarts only when the
  program turns DTR and RTS off or pulses them, as ZHA does on purpose.
- ESP32-S3: a real W5500 module. Tested on the S3 so far (December 2026): a
  Sonoff Zigbee stick in USB/IP mode, a Bluetooth dongle, USB sticks, and a
  hub with a headset base, a Bluetooth dongle and a USB stick (0.3.3 gives
  each its own bus id; 0.3.4 handles plugging them in and out). The
  S3 board needs its 5 V output enabled first (bridge the USB-OTG pads on
  the GoouuuTech board).
- ESP32-S3: say "not enough USB channels" when a device is refused because
  another device holds the channels (today the node reports only "device in
  error state").
- ESP32, both boards: 433 MHz, Z-Wave, Thread and Matter sticks. Expected to
  work but not yet tested on hardware.
- Tray icon: try it on GNOME (with the AppIndicator extension) and KDE
  Plasma, and package it for Linux with a desktop entry.
- Packages: code signing for the MSI and its programs, signed package
  repositories (apt, dnf), a Linux desktop app package, and a test of the
  ARM64 Windows build on ARM64 hardware (built and checked, never run).
- Home Assistant app: it is published (repository `usb-bridge-ha`, with
  prebuilt images) and installs from a repository URL. Next: a test with a real
  Zigbee coordinator in Zigbee2MQTT and ZHA, and ESP32 boards found by mDNS listed for pairing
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
