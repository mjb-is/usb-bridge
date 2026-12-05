# usb-bridge (working name)

**Use a USB device plugged into one computer from another computer, over the
network, as if it were plugged in locally.** Like a network share, but for
USB: Zigbee, Thread and Bluetooth dongles, serial adapters, printers,
scanners, storage.

```
 Raspberry Pi in the loft                          Home Assistant server
 ┌───────────────────────┐   encrypted, paired    ┌────────────────────────┐
 │ Zigbee dongle ── usb- │ ═══════ TCP 3241 ═════ │ usb- ── /dev/ttyUSB0   │
 │                bridge │   LAN, VPN or 4G       │ bridge   (as if local) │
 └───────────────────────┘                        └────────────────────────┘
```

usb-bridge does not invent a new USB protocol. It drives the USB/IP drivers
the operating systems already have, and adds what they lack:

* **Pairing.** Machines pair once with a one-time code (`XXXX-XXXX-XXXX`).
* **Encryption and authentication.** TLS 1.3 with pinned keys on every
  connection. Plain USB/IP has neither.
* **Access control.** Each shared device can be limited to named machines.
* **Stays attached.** Survives network outages, restarts on either side and
  the device being unplugged and plugged back in. A device follows its serial
  number, not the USB port.
* **Built for poor links.** Tested over a 4G link with a minute-long outage
  every few minutes: a Zigbee coordinator stayed attached throughout.
* **Works across the internet without a VPN.** The connection is already
  encrypted and authenticated. If the machine with the device cannot accept
  connections (4G, CGNAT, no port forward), [reverse connect](docs/manual/reverse-connect.md)
  has it connect out instead, so only one side needs an open port.
* **Linux and Windows**, x86-64 and arm64 (Raspberry Pi), sharing or using.
* **Home Assistant app.** Home Assistant OS can use a Zigbee or Z-Wave stick
  plugged into another machine, so a Home Assistant VM needs no USB
  passthrough ([Home Assistant](docs/manual/home-assistant.md)).
* **ESP32-S3 firmware (in development).** A small board shares a dongle over
  Wi-Fi ([firmware/esp32](firmware/esp32/README.md)).

### What works where

Wi-Fi adapters, drives, webcams, and HDMI or network adapters on a hub or
dock only really work when shared from a PC or a Raspberry Pi. Bluetooth,
Zigbee, Thread, Matter, Z-Wave and serial dongles work well from an ESP32-S3
too, which in effect turns them into network devices. The ESP32-S3 is full
speed USB only (12 Mbit/s), its throughput is limited by Wi-Fi (42 to 71
KiB/s measured on a weak signal), and its 8 USB host channels allow one
simple hub with 2 or 3 small devices; USB-C docks use up every channel and
do not work. Details: [What works on the ESP32](firmware/esp32/README.md#what-works-on-the-esp32).

> **Status: early development (0.1.0-dev).** It works and is tested (see
> [docs/TESTING.md](docs/TESTING.md)), but the command line and config may
> still change before 1.0. Besides the command line there is a terminal UI
> (`usbbridge tui`) and a desktop app for Windows and Linux
> ([usbbridge-gui](docs/manual/gui.md)).

## Screenshots

| Desktop app (Linux) | Desktop app (Windows) |
|---|---|
| ![This machine: devices, sharing and who uses them](docs/images/gui-linux-this-machine.png) | ![Peers: what another machine shares, attach](docs/images/gui-windows-peers.png) |

[Terminal UI](docs/manual/tui.md) (`usbbridge tui`), also over SSH:

![Terminal UI](docs/images/tui-this-machine.png)

## Quick start

On the machine with the device:

```
sudo usbbridge local                     # find the device
sudo usbbridge share 10c4:ea60           # share it (busid, vid:pid or vid:pid:serial)
sudo usbbridge pair-code                 # prints a one-time code
```

On the machine that wants it:

```
sudo usbbridge pair loft-pi 7KQD-9MXA-3TRW
sudo usbbridge remote loft-pi            # what it shares with you
sudo usbbridge attach loft-pi 10c4:ea60  # attach it, and keep it attached
sudo usbbridge status
```

The full walk-through is in the [Quick start guide](docs/manual/quick-start.md).

## Install

| Platform | How |
|---|---|
| Linux (Debian, Ubuntu, Mint, Raspberry Pi OS, Fedora, ...) | release archive + `sudo ./install.sh` ([guide](docs/manual/install-linux.md)) |
| Windows 10/11, Server 2019+ | `usbbridge.exe service install` plus usbip-win2 and/or usbipd-win ([guide](docs/manual/install-windows.md)) |
| Headless (Raspberry Pi, thin client, NUC) | `sudo ./install.sh --web`: managed from a browser over HTTPS with a password ([guide](docs/manual/headless.md)) |

## Documentation

* [Manual](docs/manual/README.md): install, quick start, command reference,
  configuration, security, troubleshooting, how it works.
* [Control API](docs/manual/api.md): the local HTTP API the CLI, TUI and GUI use.
* [Testing](docs/TESTING.md): what is tested and the live results.
* [Changelog](CHANGELOG.md) and [Roadmap](ROADMAP.md).

## How it works, in one paragraph

On the machine with the device, the kernel's `usbip-host` driver (Linux) or
usbipd-win (Windows) takes the device away from local drivers. usb-bridge
answers the USB/IP handshake itself, gives the kernel one end of a local
socket and carries the other end through a TLS tunnel to the other machine.
There usb-bridge does the mirror image with the virtual host controller
(`vhci-hcd` on Linux, usbip-win2 on Windows), and the device appears as if
plugged in. USB traffic is only copied, never parsed. More in
[How it works](docs/manual/how-it-works.md).

## Licence

GNU General Public License v3.0 or later. See [LICENSE](LICENSE).

usb-bridge works with other GPL projects: the Linux USB/IP drivers,
[usbip-win2](https://github.com/vadimgrn/usbip-win2) and
[usbipd-win](https://github.com/dorssel/usbipd-win).
