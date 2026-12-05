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
* Paired only listener: on by default and saved when turned off; unknown key
  refused in the handshake (and by the reply when off); paired and reverse
  peers unaffected; pairing only while a code is active, window closed by
  use, expiry and burning; an address dropped before TLS after a burst;
  block length, doubling, cap and the never-blocked addresses of paired
  nodes; bounded memory under many addresses; at most one log line a minute
  under a flood; status and settings API.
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
| Paired only listener, three daemons on Debian 13 (`test/lab/paired-only-live.sh`) | USB serial gadget (dummy_hcd + g_serial) | 26/26: default on; pairing refused with no code, works inside the window, window closes on use, used code refused; unpaired key refused with a clear message; attach and data through the serial device; reverse connect into a paired only node; foreign TLS client gets `bad_certificate`, then its address is dropped before TLS; 300 connection flood: 1 log line; off: refused after TLS; saved across restart; web page in Home Assistant ingress mode shows the setting and issues a code |
| Fedora 44 | n/a | usbip modules are in `kernel-modules-extra`, not installed by default; not tested further |

## User interfaces

| Interface | How tested | Result |
|---|---|---|
| TUI (`usbbridge tui`) | model tests with a fake API; `test/lab/tui-smoke.sh` drives the real TUI in tmux against a real node and checks the screen | share, unshare, bundled keys, pairing code, tabs, help, quit all pass |
| Linux GUI (Debian 13, WebKitGTK 4.1) | `test/lab/gui-shot.sh` under Xvfb as a desktop user in the `usb-bridge` group, against the installed service, with clicks and typing; screenshots checked | overview, device list with in-use status, pairing through the form, attach (real vhci attach), empty states |
| Windows GUI (Server 2022, WebView2) | autologon desktop on a throwaway VM, clicks and typing from a script inside the session, QEMU screendumps checked | overview, pairing through the form, peer device list, attach (Windows shows the USB disk), "In use" shown for a device another machine holds, device names in Attachments, detach with confirmation (disk gone) |
| Group access | `test/lab/group-test.sh` | a group member can use the control socket without sudo; another user is refused |
| Web page with login (`--web :8443 --web-allow any`), Debian 13 | unit tests (`internal/ui`: login, cookie flags, default password refusals, cross site, password change ends other sessions, CLI reset ends sessions, rate limit, ranges, ingress mode, certificate names); live checks with curl and openssl; Playwright (Chromium) light and dark | login form, wrong password, banner, pairing code refused with the default password and issued after a change, change password dialog, log out, `web reset-password` logs the browser out; plain HTTP on the port refused; certificate SHA-256 equals the logged one; cross site login refused; locked out after 5 wrong passwords |
| `install.sh --web 8444 --web-allow 192.0.2.0/24` | install, checks, `--no-web`, uninstall on Debian 13 | service runs with the options from `/etc/default/usb-bridge`, page over HTTPS, certificate in the journal, login, `--no-web` removes the page, clean uninstall |

Lab scripts: `ub.sh` (isolated test node as a transient systemd unit),
`disk-integrity.sh`, `serial-echo.py`, `zstack-ping.py`, `link-drop.sh`,
`stock-usbipd.sh` (control experiment), `vfat-hash.sh`, `check-modules.sh`.
