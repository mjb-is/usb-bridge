# usb-bridge

usb-bridge is a working name. It may change before 1.0.

## What it is

usb-bridge lets one computer use a USB device that is plugged into another
computer, over the network, as if it were plugged in locally. It is like a
network share, but for USB.

```
 Raspberry Pi in the loft                          Home Assistant server
 ┌───────────────────────┐   encrypted, paired    ┌────────────────────────┐
 │ Zigbee dongle ── usb- │ ═══════ TCP 3241 ═════ │ usb- ── /dev/ttyUSB0   │
 │                bridge │   LAN, VPN or 4G       │ bridge   (as if local) │
 └───────────────────────┘                        └────────────────────────┘
```

## Who it is for

* People who run Home Assistant, Zigbee2MQTT, ZHA, Z-Wave JS or similar in a
  virtual machine or a container, and want the radio stick somewhere else
  (a better spot, another room, another site) without USB passthrough.
* Anyone who needs a serial adapter, dongle, security key or printer on a
  machine that is not next to it.
* Small sites on mobile broadband, where the machine with the device cannot
  accept incoming connections.

It is early software (0.3, a pre-release). It works and is tested (see
[docs/TESTING.md](docs/TESTING.md)), but the command line and configuration
may still change before 1.0.

## What can share and what can use

A USB device can be plugged into a Raspberry Pi, an ESP32-S3 or ESP32-P4
board, a Linux or Windows PC, or Home Assistant (the sharers). It can be used from Linux,
Windows, a Raspberry Pi or Home Assistant (the users), over the same
encrypted, paired link. Any sharer works with any user. Only the ESP32 board
is one way: it shares and cannot use.

| Plugged in here | Used by Linux | Used by Windows | Used by Raspberry Pi | Used by Home Assistant |
|---|---|---|---|---|
| Raspberry Pi | yes | yes | yes | yes |
| ESP32-S3 or ESP32-P4 board | yes | yes | yes | yes |
| Linux or Windows PC | yes | yes | yes | yes |
| Home Assistant | yes | yes | yes | yes |

Some real life examples:

* A Zigbee stick on a Raspberry Pi in the loft, used by Home Assistant
  downstairs. Home Assistant needs no USB passthrough.
* A label printer plugged into the office PC, used from a laptop in another
  room.
* A serial adapter on a Raspberry Pi at a remote site, used over 4G. Reverse
  connect means the site does not need to accept connections.
* A Zigbee stick on an ESP32 board by the garage, used by Home Assistant. No
  computer is needed out there.
* A Zigbee stick on a Raspberry Pi or a PC shared as a network serial port
  (`usbbridge share KEY --serial`), as the ESP32 does in serial mode: the
  user opens `tcp://`, `socket://` or `rfc2217://` on 127.0.0.1:7000 and the
  Pi or PC keeps the stick.

## What it adds to USB/IP

usb-bridge does not invent a new USB protocol. It drives the USB/IP drivers
that Linux and Windows already have, and adds what they lack.

* Pairing. Two machines pair once with a one-time code (`XXXX-XXXX-XXXX`).
* Encryption and authentication. Every connection uses TLS 1.3 with pinned
  keys. Plain USB/IP has neither.
* Access control. A shared device can be limited to named machines.
* It stays attached. It survives network outages, restarts on either side and
  the device being unplugged and plugged back in. A device is followed by its
  serial number, not by the USB port.
* It copes with poor links. In a test over a 4G link with an outage of about a
  minute every few minutes, a Zigbee coordinator stayed attached throughout.
* It works across the internet without a VPN. The connection is already
  encrypted and authenticated. If the machine with the device cannot accept
  connections (4G, CGNAT, no port forward), [reverse connect](docs/manual/reverse-connect.md)
  makes it connect out instead, so only one side needs an open port.

## What is supported

| | |
|---|---|
| Linux, x86-64 and arm64 (including Raspberry Pi 4 and 5) | sharing and using; the desktop app and the tray icon are separate downloads for both (arm64 needs a 64 bit desktop) |
| Windows 10, 11 and Server 2019 or later, x64 | sharing and using |
| Windows on ARM64 | built, but not yet run on ARM64 hardware |
| Home Assistant OS | an app that uses and shares devices ([usb-bridge-ha](docs/manual/home-assistant.md)) |
| ESP32-S3 board | shares small devices (full speed USB only) over Wi-Fi; a wired W5500 module is built but untested with a real module. See [firmware/esp32](firmware/esp32/README.md) |
| ESP32-P4 board (Waveshare ESP32-P4-WIFI6-DEV-KIT) | high speed USB: shares devices on its 3 USB-A sockets, and on hubs and docks plugged into them, over its own Ethernet port or Wi-Fi 6 (up to 5 hubs and 8 devices in use advised). See [firmware/esp32](firmware/esp32/README.md#esp32-p4-waveshare-esp32-p4-wifi6-dev-kit) |
| macOS, Android | not supported |

There is a command line, a terminal UI (`usbbridge tui`), a desktop app for
Windows and Linux ([usbbridge-gui](docs/manual/gui.md)), a tray icon for
Windows and Linux ([usbbridge-tray](docs/manual/tray.md)) and a web page for
machines with no screen ([headless installs](docs/manual/headless.md)).

## Screenshots

| Desktop app (Linux) | Desktop app (Windows) |
|---|---|
| ![This machine: devices, sharing and who uses them](docs/images/gui-linux-this-machine.png) | ![Peers: what another machine shares, attach](docs/images/gui-windows-peers.png) |

The [terminal UI](docs/manual/tui.md) (`usbbridge tui`) also works over SSH:

![Terminal UI](docs/images/tui-this-machine.png)

## Quick start

Install usb-bridge on both machines (see Install below). Then, on the machine
with the device:

```
sudo usbbridge local                     # find the device
sudo usbbridge share 10c4:ea60           # share it (busid, vid:pid or vid:pid:serial)
sudo usbbridge pair-code                 # prints a one-time code, valid for 10 minutes
```

On the machine that wants to use it:

```
sudo usbbridge pair loft-pi 7KQD-9MXA-3TRW     # name or address of the first machine, and the code
sudo usbbridge remote loft-pi                  # what it shares with you
sudo usbbridge attach loft-pi 10c4:ea60        # attach it, and keep it attached
sudo usbbridge status
```

On Windows, run the same commands from an Administrator prompt, without
`sudo`. The full walk-through is in the [Quick start guide](docs/manual/quick-start.md).

## Install

Download the files for your system from
[GitHub Releases](https://github.com/mjb-is/usb-bridge/releases). Each release
has a `SHA256SUMS.txt` with the SHA-256 of every file. To check a download,
compare the file's hash with the one listed:

```
Get-FileHash usb-bridge-setup-<version>-x64.exe        # Windows PowerShell
sha256sum usb-bridge_<version>-1_amd64.deb             # Linux
```

Or put `SHA256SUMS.txt` in the same folder as your downloads and run
`sha256sum -c --ignore-missing SHA256SUMS.txt`. To build the files yourself,
use `scripts/release.sh` and `scripts/packages.sh`.

| Platform | How |
|---|---|
| Debian, Ubuntu, Mint, Raspberry Pi OS | `sudo apt install ./usb-bridge_<version>-1_<arch>.deb` |
| Fedora and the RHEL family | `sudo dnf install ./usb-bridge-<version>-1.<arch>.rpm` |
| Arch Linux | `sudo pacman -U usb-bridge-<version>-1-<arch>.pkg.tar.zst` |
| Other Linux | release archive, then `sudo ./install.sh` |
| Windows | `usb-bridge-setup-<version>-x64.exe`: installs the usbip-win2 driver, optionally usbipd-win for sharing, and usb-bridge |
| Machine with no screen | add the web page: `sudo ./install.sh --web`, or set it in `/etc/default/usb-bridge` for a package |
| Home Assistant OS | the usb-bridge app, added as a repository (button below), see [Home Assistant](docs/manual/home-assistant.md) |
| ESP32-S3 or ESP32-P4 board | flash `usb-bridge-esp32-<version>-full.bin` (S3) or `usb-bridge-esp32p4-<version>-full.bin` (P4), see [Flashing a release](firmware/esp32/README.md#flashing-a-release) |

To add the Home Assistant app repository in one step:

[![Add the usb-bridge repository to my Home Assistant](https://my.home-assistant.io/badges/supervisor_add_addon_repository.svg)](https://my.home-assistant.io/redirect/supervisor_add_addon_repository/?repository_url=https%3A%2F%2Fgithub.com%2Fmjb-is%2Fusb-bridge-ha)

Guides: [Linux](docs/manual/install-linux.md), [Windows](docs/manual/install-windows.md),
[headless](docs/manual/headless.md).

Linux needs the kernel modules `usbip-host` (to share) and `vhci-hcd` (to
use). Most distributions have them; the Linux guide lists the exceptions
(for example Fedora needs `kernel-modules-extra`, and Debian cloud kernels
lack them).

## Limits

* One user at a time. A shared device is used by one machine at a time, and
  the sharing machine cannot use it while it is shared.
* Delay matters. Dongles, serial adapters, printers and security keys work
  well, even over 4G. Keyboards, mice and drawing tablets are expected to
  work on a LAN but are latency sensitive, and a tablet is the most demanding.
  Webcams and audio interfaces need a wired LAN and may not work (from an
  ESP32-P4 board a full speed USB headset works, with gaps under load). Storage
  works but is slow over the internet. See
  [Devices and links](docs/manual/devices.md).
* Hubs cannot be shared, only the devices on them.
* The machine using a device needs the same driver as if the device were
  plugged in there.
* Packages and installers are not code signed yet. Windows SmartScreen may
  warn on the first run.
* On Windows, using a device needs usbip-win2 and sharing needs usbipd-win.
  The setup program installs them.

### The ESP32 boards

Two ESP32 boards can share USB devices over the network, which turns a dongle
into a network device. Each chip has its own limits.

ESP32-S3 (for example the GoouuuTech N16R8): full speed USB only (12 Mbit/s),
8 host channels (one simple hub with 2 or 3 small devices), Wi-Fi, or a W5500
Ethernet module (built, untested with a real module). Measured over Wi-Fi,
USB/IP mode moves about 36 to 48 KiB/s and serial mode about 91 to 103 KiB/s.

* Suits: serial adapters, Zigbee coordinators and 433 MHz sticks (433 MHz is
  not yet tested on hardware). Z-Wave and Bluetooth dongles are expected to
  work, but are not yet tested on the S3.
* Does not suit: storage, Wi-Fi or Ethernet adapters, webcams, sound cards,
  display adapters and USB-C docks.
* The S3 has been tested only with the board's own virtual test devices. No
  real stick has been used through it yet.

ESP32-P4 (Waveshare ESP32-P4-WIFI6-DEV-KIT): high speed USB (480 Mbit/s), a
USB hub with three USB-A sockets, its own 100 Mbit Ethernet port (used by
default, with Wi-Fi 6 as the fallback), so several sticks on one small board.
With USB speed Mixed (the default for new boards) high, full and low speed
devices work together behind high speed hubs and USB-C docks. It has room for
10 hubs and 24 devices plugged in, and we advise at most 5 hubs and 8 devices
in use at once. Tested with real hardware: a Zigbee stick (USB/IP and serial
mode), a Bluetooth dongle, a thumb drive (about 2.2 MB/s read over USB/IP),
all three at once, a USB-C dock and 7 hubs with 16 devices. Docks, drives and
hubs need their own power. Z-Wave, Thread, Matter and 433 MHz sticks have not
been tried on either board. See
[ESP32-P4](firmware/esp32/README.md#esp32-p4-waveshare-esp32-p4-wifi6-dev-kit).

Details: [What works on the ESP32](firmware/esp32/README.md#what-works-on-the-esp32)
and [Suitable boards](firmware/esp32/README.md#suitable-boards). This is not
ESPHome firmware; it runs alongside ESPHome devices.

## Security

A USB device is powerful: a keyboard can type commands and a Zigbee
coordinator controls a building. usb-bridge is built so that only machines you
have paired can use a shared device.

* Pairing. A one-time code, valid for 10 minutes and used once, binds the two
  machines' keys. Pairing gives the machine that used the code access to the
  shares of the machine that issued it, not the other way round.
* Paired only listener. On by default. The listening port (TCP 3241) lets in
  only paired keys, and new keys only while a pairing code is shown. Anything
  else is turned away during the TLS handshake.
* Encryption. TLS 1.3 with mutual authentication and pinned keys. A changed
  key is refused.
* Web page. Optional. HTTPS, with a login. The default password is `admin`
  and must be changed: pairing and sharing from the page stay off until it is.
  Only the addresses you list can reach it.
* Windows. Plain USB/IP on TCP 3240 is not encrypted, so the installer blocks
  it in the firewall by default.
* ESP32. The web page is HTTPS with the same default password rule. Holding
  the BOOT button for 10 seconds resets the page password to `admin` and opens
  the setup network without a password for 10 minutes, so keep the board
  physically safe.

Details: [Security](docs/manual/security.md).

## Troubleshooting

Start with `usbbridge status` on both machines, then the log. See
[Troubleshooting](docs/manual/troubleshooting.md) for messages and fixes.

## Documentation

* [Manual](docs/manual/README.md): install, quick start, command reference,
  configuration, security, troubleshooting, how it works.
* [Control API](docs/manual/api.md): the local HTTP API the command line, the
  terminal UI and the desktop app use.
* [Testing](docs/TESTING.md): what is tested and the results.
* [Changelog](CHANGELOG.md) and [Roadmap](ROADMAP.md).
* Command help: `usbbridge help`.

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

usb-bridge is licensed under the GNU General Public License, version 3 or
later. See [LICENSE](LICENSE).

It works with other open source projects:

* The Linux USB/IP drivers, part of the Linux kernel (GPL-2.0).
* [usbip-win2](https://github.com/vadimgrn/usbip-win2), the Windows driver for
  using devices (BSD-2-Clause).
* [usbipd-win](https://github.com/dorssel/usbipd-win), the Windows program
  for sharing devices (GPL-3.0-only).

The Windows setup program bundles unmodified installers of usbip-win2 and
usbipd-win, checked against pinned SHA-256 digests. They run as separate
programs and are not linked into usb-bridge. Their licences are installed with
usb-bridge, with a link to the source of the usbipd-win version included.

The Linux tray icon is built with a copy of
[godbus](https://github.com/godbus/dbus) (BSD-2-Clause) changed in one line,
in [tray/third_party](tray/third_party/README.md), which says why.
