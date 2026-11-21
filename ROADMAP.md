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
