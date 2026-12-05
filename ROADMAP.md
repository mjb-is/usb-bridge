# Roadmap

Rough order. Nothing here is promised; it is the plan.

## Done recently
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

## Next for the desktop app
- Tray icon with status and quick attach/detach (Wails v2 has no tray; needs
  Wails v3 or a separate tray helper).
- Show device names, not only keys, for attachments.
- A Linux desktop entry and package for the app (the Windows installer
  includes it).

## Next
- Packages, next steps: code signing for the MSI and its programs, signed
  package repositories (apt, dnf), a Linux desktop app package, and a test
  of the ARM64 Windows build on ARM64 hardware (built and checked, never
  run). Perhaps a "Change" button in the setup program to add or remove
  sharing later (today: `/repair /quiet ShareDevices=1`, or install
  usbipd-win on its own).
- **Home Assistant app: publish it.** Built and tested as a local app
  (repository `usb-bridge-ha`); next: prebuilt images on a registry so it
  installs from a repository URL, an icon, and a test with a real Zigbee
  coordinator in Zigbee2MQTT and ZHA.
- Coral USB accelerator test, after the remote site trial: it changes USB ID when its
  firmware loads (so the share must follow the new ID), and every detection
  is several round trips. Measure Frigate inference time on the LAN and over
  the internet against a local Coral before recommending it.
- Prove live migration of a VM using an attached device (expected to behave
  like a short link pause, which is already tested).
- Discovery of machines on the local network (mDNS), so pairing does not
  need an address.
- Connections where **neither** side can accept one (both behind CGNAT): QUIC
  with NAT hole punching, a meeting point so the two find each other, and a
  small self-hostable relay for networks where hole punching fails.
- Per-device "works well remotely" hints (fine: dongles, serial, printers;
  warn: webcams and storage over slow links).
- Storage shared as a network block device (NBD/iSCSI) instead of raw USB,
  where that is the better fit.

## Ideas (to do, not started)
- **ESP32-S3 as a sharing device, as an ESPHome external component.** The
  ESP32-S3 has a USB host port and Wi-Fi; ESPHome adds Wi-Fi setup, OTA
  updates and Home Assistant entities (a "Show pairing code" button, link and
  "attached by" sensors).
  1. Serial bridge mode: ESPHome's USB host support drives CP210x, CH34x and
     CDC-ACM adapters (most Zigbee/Thread dongles); the serial stream goes
     through the usual paired tunnel and appears on the PC as a serial port.
  2. Full USB/IP mode: a USB/IP server on the ESP-IDF USB Host library, so the
     PC attaches the real device with its own drivers. Full speed only and a
     few endpoints: dongles, serial adapters, HID; no storage or webcams.
  Prerequisite done: node keys are ECDSA P-256, which mbedTLS supports. To
  check on hardware: mbedTLS TLS 1.3 server with client certificates (TLS 1.2
  with ECDHE-ECDSA-AES-GCM as a per-device fallback).
- Android client.
- macOS client (needs a DriverKit virtual host controller; hard).
