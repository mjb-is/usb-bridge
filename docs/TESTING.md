# Testing

## Automated

`test/ci.sh` (same as the GitHub workflow): gofmt, `go vet` for Linux and
Windows, `go test -race` for every package, cross builds for linux/amd64,
linux/arm64 and windows/amd64.

Unit and in-process tests cover:

* USB/IP wire format against the C struct layout (offsets, sizes), device
  lists, import replies, fuzzing of the list parser.
* sysfs parsing against a fake tree: device attributes, interface classes from
  directories and from the raw `descriptors` file, vhci status files, bind
  order, refusal of unsafe busids.
* Pairing codes: format, normalisation, proof binding to both keys, single
  use, expiry, per-address attempt limits, burning after too many failures.
* Two daemons over loopback TLS with fake USB backends: pairing, wrong and
  reused codes, unpaired nodes refused, per-device allow lists, one-way trust,
  key pinning against an impostor on the same address, reattach after the
  server restarts, re-import by the same peer replacing its dead session,
  unshare by busid or key, serial-less devices shared by port, unpair ending
  attachments and sessions, pre-auth connection limits.
* Reverse connect: list and attach through connections the device node
  opened, used connections replaced, turning it off and on, surviving a
  restart of the receiving node, unpair on either side, the per-peer limit on
  idle connections, refusal for peers without an address.
* Windows tool output parsers (usbipd-win `state`, usbip-win2 `attach`).

## Live lab (test/lab, run on test VMs)

| Path | Device | Result |
|---|---|---|
| Linux → Linux (Debian 13 VMs, LAN) | virtual USB 3 stick | 128 MB write/read SHA-256 match; bytes verified on the server disk after detach |
| Linux → Linux | virtual FTDI serial (echo backend) | 64 KB echo match, RTT median 0.6 ms |
| Linux → Linux | stick, after server daemon restart | client reattached by itself, integrity match |
| Linux → Linux | stick, physically unplugged and replugged on the server | client noticed, reattached by itself, integrity match |
| Linux → Linux | detach + unshare | server gets the devices back on their normal drivers |
| Linux → Windows Server 2022 (usbip-win2 0.9.8.1) | virtual stick | disk appears as USB disk; FAT32 file written on Windows has the same SHA-256 when read on the Linux server |
| Linux → Windows | stick, after server restart | Windows reattached by itself |
| Linux → Windows | virtual FTDI serial | COM port appears, but data shows FTDI status bytes every 62 bytes. Identical with stock `usbipd` + usbip-win2 and no usb-bridge, so it is QEMU's FTDI emulation with the Windows FTDI driver, not usb-bridge |
| Windows (usbipd-win 5.3.0) → Linux | virtual stick | integrity match (write 6.7 MB/s) |
| Linux over 4G + WireGuard → Linux | **real Sonoff ZBDongle-P (CC2652P, Z-Stack 2.7.1)** | read-only SYS_VERSION and 100 × SYS_PING: no loss, RTT median 51 ms (5 ms local) |
| same, 75 s silent link drop | real dongle | both ends tore down, dongle freed on the server, reattached 2 s after the link returned, 50/50 pings |
| same, 30 minute soak (link timeout 120 s), port held open, SYS_PING every second | real dongle | 1,429 answered, 34 lost, all 34 inside 6 real 4G outages of 48 to 64 s (logged independently by a TCP probe); the serial port never vanished and the attachment was never dropped |
| Linux over 4G → Windows Server 2022 | real dongle | device enumerated on Windows with its real name; no COM port because Windows Server has no CP210x driver and Windows Update offered none (install the Silicon Labs VCP driver on Windows) |
| Raspberry Pi 5 arm64 as client (Raspberry Pi OS trixie) | virtual stick + FTDI serial from a Debian VM | serial echo match (0.7 ms), 64 MB integrity match |
| Raspberry Pi 5 as server, chained (VM → Pi → VM) | stick the Pi itself imported | 32 MB integrity match through two hops |
| Linux Mint (kernel 5.15) as client | virtual stick | 64 MB integrity match; waited while the device was busy and attached by itself when it was freed |
| Windows service mode | n/a | install, autostart, control API on the default socket, restart, recovery on crash and non-crash failure, state dir owned by Administrators with SYSTEM/Administrators-only ACL, clean uninstall |
| Linux release + install.sh (hardened systemd unit) | virtual stick | service binds the device for sharing and releases it through sysfs; clean uninstall |
| Arch Linux (kernel 7.2) as client, across two physical hosts | virtual stick + FTDI serial | 64 MB integrity match, serial echo match (0.9 ms) |
| Arch Linux as server | its own QEMU tablet, to a Debian VM | device appears on the Debian VM (lsusb) |
| Reverse connect, Linux → Linux, the device VM refuses all incoming connections (nftables, `test/lab/fw.sh`) | virtual stick | normal pairing towards it fails (proves the block); `pair --reverse` from it works; status shows the link on both sides; list and attach through the reverse link; 128 MB integrity match; 60 s full outage: stayed attached, 32 MB integrity match after; restart of either daemon: reattached by itself, integrity match; `reverse off`: list refused with advice |
| Home Assistant app, Home Assistant OS 18.5 VM (kernel 6.18.58) | virtual stick from a Linux VM; HA's own QEMU tablet | page and API through ingress (session cookie); pair HA → Linux and attach: HA lists the stick under Hardware with its by-id path; fresh install with Protection mode on and no full access works; reverse connect Linux → HA, attach over it; HA reboot: app starts and reattaches in 5 s; HA shares its tablet, Linux attaches it (lsusb) |
| Real hardware over USB 3: USB to SATA M.2 SSD on a Proxmox host, reverse connect to a Windows laptop | SanDisk 32 GB in an ASMedia AS2235 | wiped and formatted NTFS remotely; 1 GB copy at 23 MB/s, SHA-256 match |
| ESP32-S3 N16R8 (firmware/esp32), Wi-Fi -50 dBm, updated over the air only | its virtual test devices | HTTPS checks 15/15 (redirect, API refused on plain HTTP, certificate names, TLS 1.3, Secure cookie, pairing refused with the default password); two peers (the reverse one and one connecting in) each attach their own test device at once: loopback, 512 x 4 KiB bulk and 2 MB stream intact on both, 39 to 40 KiB/s each; the other peer is refused with "in use by home"; access limited to one peer hides the device from the other; unplug and plug: reattached by itself; 17/17, no reboot (internal RAM low point 40 KB); `usbbridge discover` finds the board; certificate from an internal CA installed with SetWebCert: `curl --cacert ROOT https://IP/` verifies, kept across a restart and an update; certificate switches without a reboot |
| ESP32 serial bridge mode, host build (`ubnode_host`, fake CDC ACM device) with a Go daemon, reverse connect | fake loopback serial port | `serial_test.py` over `rfc2217://`: 8 KiB of every byte value intact, 256 KiB stream intact, baud rate 57600, 9600 and 115200 and 7E2 accepted, DTR and RTS seen back as DSR, DCD and RI in all four combinations (12/12); over `socket://` (plain) the same data checks; unplugged with a client open: the client's connection ends, after replug the port works again; switched back to USB/IP on the node: the attachment moved to vhci by itself (ttyACM). Unit tests: line settings, CH341 and FTDI baud registers against the Linux values, the RFC 2217 codec, the driver on the fake device |
| ESP32-S3 serial bridge mode on the board (updated over the air), Wi-Fi, a Go daemon pairing in through the ESP's listener | test devices (CDC ACM loopback) | 10/10: `serial_test.py` over `rfc2217://` 12/12 (every byte value, baud and format changes, DTR and RTS seen back), plain the same data checks; stream 91 to 103 KiB/s against 36 KiB/s over USB/IP on the other test device at the same time of night, latency for 32 bytes median 16 to 18 ms either way (the Wi-Fi round trip); unplug with a client open: the client sees the close, the page shows unplugged, works again after plugging in; switched back to USB/IP on the page: the attachment moved to vhci by itself and the loopback works; page form in light and dark, phone and desktop width (Playwright, 22 checks) |
| ESP32-S3 wired network code on a board WITHOUT a W5500 (updated over the air) | none | no module chosen: nothing Ethernet runs, Wi-Fi, peers and page as before; module "GoouuuTech W5500" chosen with Network Auto, and then Wired: "no W5500 found" after looking for 111 ms, page back 7 to 8 s after the restart as without a module, Wi-Fi in use, reverse connect up; wired without a module and pin 19 refused; serial and USB/IP tests 10/10 and `usbbridge discover` after it; network card and status rows checked with Playwright on a mock of the API (light and dark, phone and desktop, 31 checks). A real W5500 is not tested |
| ESP32-S3 Home Assistant entities over MQTT, a TEST Home Assistant OS VM (core 2026.11.0) with the Mosquitto broker app 7.1.3 and the MQTT integration | test devices | 16/16 and a retained restart command that restarts once but never loops: bad settings and an address with credentials refused; logged out visitors see only on or off; connected; the overview never holds the MQTT password; 22 entities under one device (links, plugged in, attached by, mode, network, address, signal, firmware, two buttons); "attached by" turns to home on an attach and back to nobody; an unplugged test device turns off; Show pairing code makes a code the page shows; Restart restarts the device and the entities come back; page card in light and dark, phone and desktop (Playwright) and the Home Assistant device page checked by screenshot |
| Fedora 44 | n/a | usbip modules are in `kernel-modules-extra`, not installed by default; not tested further |

## User interfaces

| Interface | How tested | Result |
|---|---|---|
| TUI (`usbbridge tui`) | model tests with a fake API; `test/lab/tui-smoke.sh` drives the real TUI in tmux against a real node and checks the screen | share, unshare, bundled keys, pairing code, tabs, help, quit all pass |
| Linux GUI (Debian 13, WebKitGTK 4.1) | `test/lab/gui-shot.sh` under Xvfb as a desktop user in the `usb-bridge` group, against the installed service, with clicks and typing; screenshots checked | overview, device list with in-use status, pairing through the form, attach (real vhci attach), empty states |
| Windows GUI (Server 2022, WebView2) | autologon desktop on a throwaway VM, clicks and typing from a script inside the session, QEMU screendumps checked | overview, pairing through the form, peer device list, attach (Windows shows the USB disk), "In use" shown for a device another machine holds, device names in Attachments, detach with confirmation (disk gone) |
| Group access | `test/lab/group-test.sh` | a group member can use the control socket without sudo; another user is refused |

Lab scripts: `ub.sh` (isolated test node as a transient systemd unit),
`disk-integrity.sh`, `serial-echo.py`, `zstack-ping.py`, `link-drop.sh`,
`stock-usbipd.sh` (control experiment), `vfat-hash.sh`, `check-modules.sh`.
