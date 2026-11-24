# Roadmap

Rough order. Nothing here is promised; it is the plan.

## Done recently
- **Reverse connect**: the machine with the device connects out, so only one
  side needs to accept connections (4G/CGNAT sites work without a VPN).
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
- **Home Assistant OS add-on**, so a Home Assistant VM can use a Zigbee or
  Z-Wave stick plugged into another machine and still live migrate between
  Proxmox nodes (USB passthrough pins a VM to one host). Needs a privileged
  add-on with the daemon, the HAOS kernel's USB/IP client module (vhci-hcd)
  and a small settings page for pairing. HAOS 18.4 builds `CONFIG_USBIP_VHCI_HCD`
  and `CONFIG_USBIP_HOST` as modules (8 ports) and ships the usbip tools, so
  the add-on needs `kernel_modules: true` to load them.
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
- Option to accept only already paired keys on the internet-facing port
  (listen for pairing only while a code is active).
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
