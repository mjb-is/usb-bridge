# Roadmap

Rough order. Nothing here is promised; it is the plan.

## Done recently
- **Terminal UI** (`usbbridge tui`).
- **Desktop app** for Windows and Linux (`usbbridge-gui`).

## Next for the desktop app
- Tray icon with status and quick attach/detach (Wails v2 has no tray; needs
  Wails v3 or a separate tray helper).
- Show device names, not only keys, for attachments.
- Bundle the app in the Windows installer and as a Linux desktop entry.

## Next
- Packages: `.deb`, `.rpm`, Windows installer (MSI) that also installs the
  usbip-win2 / usbipd-win prerequisites.
- Discovery of machines on the local network (mDNS), so pairing does not
  need an address.
- Direct connections across the internet without a VPN: QUIC with NAT hole
  punching, and a small self-hostable relay for networks where that fails.
- Per-device "works well remotely" hints (fine: dongles, serial, printers;
  warn: webcams and storage over slow links).
- Storage shared as a network block device (NBD/iSCSI) instead of raw USB,
  where that is the better fit.

## Ideas (to do, not started)
- **ESP32-S3 as a sharing device.** The ESP32-S3 has a USB host port and
  Wi-Fi. A small firmware could share one full-speed USB device (a Zigbee,
  Thread or Bluetooth dongle, a serial adapter) to Windows or Linux using the
  same USB/IP protocol and pairing, with TLS through mbedTLS. Limits:
  full speed (12 Mbit/s) only and a few endpoints, so no storage or webcams.
  Steps: ESP-IDF USB Host library, a USB/IP server for one device, TLS and
  pairing compatible with usb-bridge, a provisioning flow (Wi-Fi and pairing
  code), then soak tests with a real coordinator.
- Android client.
- macOS client (needs a DriverKit virtual host controller; hard).
