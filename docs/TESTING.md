# Testing

This page records what is tested and how. Live tests ran on virtual machines
and a few real machines, for example a Linux machine on another site reaching a
server over 4G with WireGuard. Test scripts are in `test/lab`. Results come from the
development builds. Nothing here is a guarantee for your setup: if something
fails for you, see [Troubleshooting](manual/troubleshooting.md) and open an
issue.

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

## Live tests (test/lab, run on test machines)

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
| Linux machine on another site, over 4G with WireGuard → Linux server | real Sonoff ZBDongle-P (CC2652P, Z-Stack 2.7.1) | read-only SYS_VERSION and 100 × SYS_PING: no loss, RTT median 51 ms (5 ms local) |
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
| Real hardware over USB 3: USB to SATA M.2 SSD on a Linux server, reverse connect to a Windows laptop | SanDisk 32 GB in an ASMedia AS2235 | wiped and formatted NTFS remotely; 1 GB copy at 23 MB/s, SHA-256 match |
| ESP32-S3 N16R8 (firmware/esp32), Wi-Fi -50 dBm, updated over the air only | its virtual test devices | HTTPS checks 15/15 (redirect, API refused on plain HTTP, certificate names, TLS 1.3, Secure cookie, pairing refused with the default password); two peers (the reverse one and one connecting in) each attach their own test device at once: loopback, 512 x 4 KiB bulk and 2 MB stream intact on both, 39 to 40 KiB/s each; the other peer is refused with "in use by home"; access limited to one peer hides the device from the other; unplug and plug: reattached by itself; 17/17, no reboot (internal RAM low point 40 KB); `usbbridge discover` finds the board; certificate from an internal CA installed with SetWebCert: `curl --cacert ROOT https://IP/` verifies, kept across a restart and an update; certificate switches without a reboot |
| ESP32 serial bridge mode, host build (`ubnode_host`, fake CDC ACM device) with a Go daemon, reverse connect | fake loopback serial port | `serial_test.py` over `rfc2217://`: 8 KiB of every byte value intact, 256 KiB stream intact, baud rate 57600, 9600 and 115200 and 7E2 accepted, DTR and RTS seen back as DSR, DCD and RI in all four combinations (12/12); over `socket://` (plain) the same data checks; unplugged with a client open: the client's connection ends, after replug the port works again; switched back to USB/IP on the node: the attachment moved to vhci by itself (ttyACM). Unit tests: line settings, CH341 and FTDI baud registers against the Linux values, the RFC 2217 codec, the driver on the fake device |
| ESP32-S3 serial bridge mode on the board (updated over the air), Wi-Fi, a Go daemon pairing in through the ESP's listener | test devices (CDC ACM loopback) | 10/10: `serial_test.py` over `rfc2217://` 12/12 (every byte value, baud and format changes, DTR and RTS seen back), plain the same data checks; stream 91 to 103 KiB/s against 36 KiB/s over USB/IP on the other test device at the same time of night, latency for 32 bytes median 16 to 18 ms either way (the Wi-Fi round trip); unplug with a client open: the client sees the close, the page shows unplugged, works again after plugging in; switched back to USB/IP on the page: the attachment moved to vhci by itself and the loopback works; page form in light and dark, phone and desktop width (Playwright, 22 checks) |
| ESP32-S3 wired network code on a board WITHOUT a W5500 (updated over the air) | none | no module chosen: nothing Ethernet runs, Wi-Fi, peers and page as before; module "GoouuuTech W5500" chosen with Network Auto, and then Wired: "no W5500 found" after looking for 111 ms, page back 7 to 8 s after the restart as without a module, Wi-Fi in use, reverse connect up; wired without a module and pin 19 refused; serial and USB/IP tests 10/10 and `usbbridge discover` after it; network card and status rows checked with Playwright on a mock of the API (light and dark, phone and desktop, 31 checks). A real W5500 is not tested |
| ESP32-S3 Home Assistant entities over MQTT, a TEST Home Assistant OS VM (core 2026.11.0) with the Mosquitto broker app 7.1.3 and the MQTT integration | test devices | 16/16 and a retained restart command that restarts once but never loops: bad settings and an address with credentials refused; logged out visitors see only on or off; connected; the overview never holds the MQTT password; 22 entities under one device (links, plugged in, attached by, mode, network, address, signal, firmware, two buttons); "attached by" turns to home on an attach and back to nobody; an unplugged test device turns off; Show pairing code makes a code the page shows; Restart restarts the device and the entities come back; page card in light and dark, phone and desktop (Playwright) and the Home Assistant device page checked by screenshot |
| ESP32-S3 encrypted MQTT (`mqtts://`), a throwaway Mosquitto 2.0 on a Debian 13 VM with its own test CA, TLS on 8883, a certificate for another name on 8884 and plain 1883, all with a password (updated over the air) | none needed | 16/16: junk text, a key and an http address refused on save; pasted CA connects and the discovery topics arrive (read with `mosquitto_sub` over TLS); the page shows the CA only as subject and expiry; a different CA is refused with "not trusted"; a certificate for another name is refused with "not for the name in the address"; the built in public CA list refuses the private CA; TLS to the plain port gives "cannot make a secure connection"; plain `mqtt://` still connects and publishes; an empty CA box keeps the stored CA. A broker with a public CA certificate (the built in list accepting it) was not tested. Screenshots of the settings card in light and dark. Host unit tests for the CA check in `test_ubpair.c` |
| Paired only listener, three daemons on Debian 13 (`test/lab/paired-only-live.sh`) | USB serial gadget (dummy_hcd + g_serial) | 26/26: default on; pairing refused with no code, works inside the window, window closes on use, used code refused; unpaired key refused with a clear message; attach and data through the serial device; reverse connect into a paired only node; foreign TLS client gets `bad_certificate`, then its address is dropped before TLS; 300 connection flood: 1 log line; off: refused after TLS; saved across restart; web page in Home Assistant ingress mode shows the setting and issues a code |
| Linux packages (`scripts/packages.sh`, `test/lab/pkg-lxc-all.sh`), throwaway LXC containers | n/a | install 0.2.0, upgrade to 0.2.1 and remove: Debian 12, Debian 13, Ubuntu 24.04 29/29 each (purge removes state, options and group), Fedora 43 25/25, Arch Linux 25/25: service enabled and running, group, module list, options file kept on upgrade with the web page from it, same node key after upgrade, service restarted by the upgrade, state kept on remove |
| Linux arm64 packages (`test/lab/pkg-arm64-inside.sh`) | n/a | 12/12: package architectures, aarch64 binaries, the arm64 daemon under qemu-aarch64 pairs both ways with an amd64 node (including reverse connect) and refuses an unpaired one |
| `.deb` on a real kernel (Debian 13 VM) | n/a | modules found, service listening on 3241, status, purge |
| Windows setup program and MSI (WiX 3.14), throwaway full clone of a clean Windows 11 Pro 26H2 VM (Secure Boot, TPM) | g_serial gadget shared by a Debian 13 node | setup program interactive (opened from Explorer): usbip-win2 installed first (its VC++ runtime and Microsoft signed drivers, no test signing), then the MSI wizard with the web page option: 17/17 checks (service LocalSystem automatic and running, restart on crash and non-crash failures, firewall rules, PATH, Start menu entry, web page over HTTPS, paired only, can attach); the app opens from the Start menu; paired with the Debian node and attached the device as COM3, data both ways; uninstall from Apps 9/9 (service, files, rules, PATH, shortcut gone; state kept; usbip-win2 kept). Setup program silent: same results. MSI alone, silent with `WEBPAGE=1`: 17/17, then upgrade to the next version with no options: options, node key and pairing kept, 17/17; web page reachable from another machine; `msiexec /x` 9/9 |
| Windows sharing with usbipd-win from the setup program, throwaway full clone of the same Windows 11 VM with a QEMU USB stick (64 MB raw image) | Windows shares its stick, a Debian 13 node attaches it | setup program interactive with "Share this computer's USB devices": usbip-win2, usbipd-win 5.3.0 (signed MSI, Microsoft signed VBoxUSB driver, no test signing), MSI wizard; 11/11 checks (services, 3240 block rule, licence note, Apps entry, can share, stick listed). End to end 12/12 (twice, second on the final build): paired the Debian node with Windows over 3241, shared the stick, attached on Debian as /dev/sdb, 16 MiB written into the image on the host read back identical, 16 MiB written from Debian identical in the host image, in use shown on Windows, inbound 3240 from the network blocked while 3241 is open, detach. Live driver changes with no usb-bridge restart: usbipd service stopped shows the note and started again shares again; usbipd-win removed shows "Sharing needs usbipd-win" in `usbbridge status` and the app (the web page uses the same screens), added back by `/repair /quiet ShareDevices=1` shares again. Service stop unbinds the stick, start binds it again 4/4. MSI silent upgrade with the web page 17/17 + 11/11; web page screenshots over HTTPS from another machine. Bundle upgrade with the box unticked keeps usbipd-win. Uninstall from the setup program's page and quietly as Apps does: 13/13 each (no rule left, nothing left bound in usbipd-win, usbipd-win and usbip-win2 kept, the open desktop app closed). Quiet install where usbipd-win was there already (WSL case) 6/6: box pre-ticked, usbipd-win not reinstalled, no 3240 block, choice kept as off. The ARM64 setup program refuses to run on x64 (NativeMachine 34404) |
| Windows setup program "Change" (Modify page), new throwaway clone of the same Windows 11 VM with a QEMU USB stick | Windows stick to a Debian 13 node | install without sharing: service with `--no-share`, note "Sharing is turned off", 5/5; Modify page shows the box unticked from the saved choice; tick and Change: usbipd-win installed, block rule kept, service without `--no-share`, 6/6, then the end to end share test 12/12 (data both ways matched the host image, 3240 blocked, 3241 open); Change with the box unticked: service with `--no-share`, usbipd-win kept with nothing bound, the Debian node lists nothing, 6/6; quiet uninstall with the app open 13/13. No MSI dialog appears during Change |
| Windows ARM64 build (no ARM64 hardware) | n/a | built only, not run: `usbbridge.exe` and the desktop app are PE machine 0xAA64 with the icon and manifest resource; the MSI is platform Arm64 with ARM64 custom action DLLs (WixCA_A64, WixFirewallCA_A64); the setup program carries the Arm64 MSI, usbipd-win_5.3.0_arm64.msi (Arm64) and USBip-0.9.8.1-arm64.exe, hashes matching the pinned digests; refuses x64 Windows |
| usbip-win2 inside an MSI (first design) | n/a | fails: its vc_redist gets 1618 (another installation in progress) and devnode.exe cannot start without VCRUNTIME140_1.dll; hence the setup program |
| Fedora 44 | n/a | usbip modules are in `kernel-modules-extra`, not installed by default; not tested further |
| ESP32-P4 (Waveshare ESP32-P4-WIFI6-DEV-KIT, jumper on DEVICE), USB speed Mixed (TinyUSB), Ethernet, a Go daemon on Debian 13 (reverse connect) | real Sonoff ZBDongle-P, USB 2 thumb drive, CSR Bluetooth dongle | thumb drive at 480M read only: 300 MiB at 2.2 MB/s; Bluetooth adapter came up as hci0 and an inquiry found 2 devices (interrupt endpoint through the hub's split transactions); serial mode over `rfc2217://`: 50/50 Z-Stack requests, 10/10 reopens; all three at once; 5/5 restarts |
| ESP32-P4 hub stress test (the setup below), devices plugged in with none attached | 7 hubs, 16 devices | all listed and set up, no port "not set up"; device table 16 of 28, endpoint slots 30 of 140, host channels at most 1 of 16 busy |
| same, Sonoff Z-Stack SYS_PING over USB/IP from the Debian node, 300 per step | Sonoff plus 0, 3 and 7 other devices attached | median 6.1 ms in every step; p95 7.0, 7.1 and 7.7 ms; worst 7.6, 8.5 and 9.8 ms; no errors. With 4 attached and the thumb drive being read (100 MB at 1.8 MB/s): median 9.1 ms, p95 13.5 ms, worst 55 ms, no errors |
| same, hot plug | a second device into a dock hub that already has one; unplug and replug on the board hub; a powered USB-C dock on a plain hub | all picked up; before the 0.3.0 fixes the 14th device waited until another was unplugged (device table leak and an 8 device list cap) |
| same, limits | an 8th hub inside a Poly BT700 | with 6 hubs allowed it showed "too many devices or hubs" and nothing else was affected; with 10 allowed it is set up |
| same, two identical serial-less devices | two CSR dongles 0a12:0001 | each gets its own key (`0a12:0001@busid`); both attached at once from the Debian node as two Bluetooth controllers |
| ESP32-P4, hub limit lowered to 6 and the auto retry (`CONFIG_UB_USB_AUTO_RETRY_S`) at 60 s | the 7th hub's port | refused, switched off, switched on again every 60 s and refused again while the limit held |
| ESP32-P4, free internal RAM below 48 KB with the limit raised to 200 KB | a USB/IP import and a serial connection | both refused with "the board is short of memory: too many devices in use at once" |
| ESP32-P4, Ethernet, 8 devices in use, 40 new HTTPS connections to the page (20 rounds of 2 at once) | Sonoff Zigbee stick, CSR Bluetooth adapter, Poly Savi and BT700 headsets, Yealink CP700, three wireless HID receivers | free internal RAM about 59 KB with 8 in use and no lower than 47 KB during the connections; no restart, no device dropped; about 150 to 153 KB free with nothing in use |
| ESP32-P4, card readers in a USB-C dock | card readers in a FITFORT dock | not seen: the dock's USB 2 hub (VIA VL817, 4 ports) has all 4 ports in use by other devices, so the reader sits on the USB 3 lanes only, and the P4 has USB 2 only |
| ESP32-P4 soak, Ethernet, 8 devices in use, attached to a Linux node | Sonoff Zigbee stick, CSR Bluetooth adapter, Poly Savi and Poly BT700, Yealink CP700, three wireless HID receivers | 100 Z-Stack pings every 5 minutes for 35 minutes: 800 of 800 answered, median about 6.2 ms, worst 53 ms (while a USB drive was being read); free internal RAM about 59 KB; no restart, no device dropped |
| ESP32-P4 device check from a Linux node (Debian 13) | HID receivers (Logitech 046d:c548, Mosart 062a:4c01, a 2.4G mouse 1ea7:0064) | driver bound and input devices present: verified |
| same | Headsets and phone (Poly Savi 047f:ab0a, Poly BT700 047f:02e9, Yealink CP700 6993:b01b) | their HID part works; their audio did not at the time (no isochronous transfers before the rows below) |
| same | USB network adapters (Realtek RTL8153 0bda:8153, ASIX AX88179A 0b95:1790) | Linux picks configuration 2, which the board refuses (only the active configuration is supported); after `echo 1 > /sys/bus/usb/devices/BUSID/bConfigurationValue` the driver binds and the interface appears; not tested with a cable |
| same | TP-Link Wi-Fi adapter 2357:011f | no driver for it in the Debian 13 kernel |
| same | SATA bridge ASMedia AS2235 174c:225c with a SATA DOM | read only: 25 reads of 16 MiB all identical, about 1.9 MB/s (0.8 MB/s with 8 other devices in use) |
| same | No-name USB stick abcd:1234 | gave different data on repeated reads of the same place (single bit flips, about 2 in 10 reads, also with nothing else attached), while the SATA bridge never did: the stick is faulty |
| same | SanDisk MobileMate card reader | no card in it, not tested. Attached alone (10 December) it is listed as a removable disk with no medium and stays quiet; once, attached during an audio soak, Linux reset it in a loop (its bulk OUT stalled the first command after each reset); not seen again in 11 later attaches |
| ESP32-P4 restarts through the page API, heap poisoning build | n/a | with the Ethernet fix, 30 restarts showed no early heap damage (without the fix it failed at its first start); one rarer crash remains (about 1 in 30 starts, around 15 s after a start while USB devices are set up), being investigated |
| ESP32-P4 USB audio (isochronous, 10 December 2026), Mixed, Ethernet, Debian 13 node (Linux 6.12, snd-usb-audio, aplay and arecord) | Poly Savi 8200 base 047f:ab0a at 1-1.3.2, full speed behind a high speed hub: playback 48 kHz stereo (196 byte packets, split in two microframes), capture 16 kHz stereo (68 byte packets) | playback 10 s took 10.2 s, no xrun, all 1700 URBs status 0; capture 10 s, level not flat (noise floor of an idle headset); both at once 20 s, 12 of about 37,000 packets missed (-EXDEV); 20 start and stop rounds each way, 40 of 40, each a SET_INTERFACE to 1 and back to 0 (log: endpoint started and stopped every time) |
| same | detach in the middle of playback and capture, 3 rounds | aplay and arecord end within 0.1 s; attached again, it plays; no restart |
| same, gaps | 60 to 95 s both ways, headset alone, with and without page requests every 10 s | missed packets under 0.1%; largest gaps between completions about 210 ms, a few times a minute: Linux resending frames the board lost (about 1 in 3000 incoming frames lost while a stream runs; a ping flood lost 3 of 10,000 with audio, none without), the last one of a burst after the 200 ms minimum timeout. With `ip route add 192.168.0.95/32 dev eth0 rto_min 20ms` on the node: largest gaps 43 ms. 30 Ethernet receive buffers instead of 20 made no difference |
| same, other devices next to it | 60 s each: Sonoff with 50 Z-Stack pings a second; MOSART receiver; SATA DOM read continuously | Sonoff 3000 of 3000 pings (median 7.5 ms) and audio unaffected; MOSART unaffected; with the DOM being read (about 1.9 MB/s) 60 s of playback took 69 s (packets late) and largest gaps 40 ms |
| same, 30 minute soaks | headset both ways, with the Sonoff (100 pings a minute), the SATA DOM (16 MiB read each minute; in the first soak the empty card reader instead, in a reset loop) and the MOSART receiver attached, page polled every 10 s | capture ran the whole 30 minutes both times (second soak: 1.8 million packets, 3% late, none never ended); playback stopped after about 5 and 9 minutes with aplay "Input/output error" (a gap over ALSA's half second wait); Sonoff 100 of 100 every minute, DOM 25 of 25 reads identical at 1.8 MB/s, receiver inputs present; no restart. Free internal RAM 82 to 84 KB with 4 in use, lowest 47.7 KB (during a DOM read and a page request), about 100 to 104 KB with only the headset attached |
| same, another device attached in the middle of a stream | the empty card reader or the SATA DOM attached 8 s into a 40 s stream, 12 times | 11 of 12 without a gap over 25 ms when the board had been up for minutes. Within the first minute or two after a start it goes wrong often: with the board restarted, the headset attached and streaming, and the card reader attached at about 50 s, 2 of 4 times the board logged every USB device "gone" at once about 1.6 s after the reader's session started (no watchdog line before it, so the hub or root port itself dropped), both sessions ended, aplay and arecord ended with "Input/output error", and the devices came back and the node attached them again by itself. The card reader alone at the same moment after a start: 0 of 4. With a test build that logs root port events, 8 more restarts with the stream: no drop (and no root port event logged), but once the last playback URBs came back 12.8 s late at the end of the stream (aplay still ended normally). The board did not restart. Not explained yet; it needs a stream running, so the isochronous path is suspected |
| same, a high speed speakerphone | Yealink CP700 6993:b01b at 1-1.3.4.1, 480M (no split transactions): playback EP 0x02 OUT, capture EP 0x81 IN, both isochronous, adaptive sync, 192 byte packets, bInterval 4 (every 1 ms, so not refused); playback 8 to 48 kHz, capture 8 to 32 kHz, stereo S16_LE | playback 10 s took 10.15 s; capture at 32 kHz 10 s with real room sound (rms 161, peak 3176); both at once 20 s (the speakerphone mutes its microphone while it plays, so the capture has quiet stretches); 5080 OUT and 30,075 IN URBs all status 0, 14 packets missed; 20 start and stop rounds each way, 40 of 40; detach mid stream ends aplay and arecord in 0.03 s, attached again it plays; 5 minutes of playback took 300.14 s, no xrun, 50,420 URBs status 0 and 20 packets missed of the 252,080 usbmon shows; no restart. Nothing refused |
| same | Poly BT700 Bluetooth dongle 047f:02e9 at 1-1.3.4.3.1 (behind its own CSR hub), 12M | in this state it has one HID interface only (interrupt IN, 63 bytes), no audio interfaces, so no sound card: HID works, there was nothing isochronous to test |
| ESP32-P4 audio round 2 (10 December), where frames were lost | Savi playback and capture, 60 s, with a 500 per second ping flood from the node; test only `CONFIG_UB_NET_DIAG` (Ethernet DMA missed frame counters, lwIP counters) | on receive nothing was lost (DMA missed 0, overflow 0, lwIP mbox and memory errors 0); the transmit ring (10 buffers of 512 bytes) was full: about 30 TCP resends a minute from Linux, 8 of them after the 200 ms timeout, 4 of 25,000 pings lost, a 442 ms gap and aplay stopped. With 20 transmit buffers: no resend, 0 of 25,000 pings lost, largest gap 14 ms (30 buffers the same) |
| same, CPU | FreeRTOS run time stats per task (diag build) | audio alone: the audio session thread 86% of a core, TinyUSB task 30%, lwIP 15%; with a drive read too both cores were busy (idle 3% and 11%). Replies paced to one write per 3 ms while audio is pending: the session 65% |
| same, a drive next to the stream | Savi playback and capture with the SATA DOM read continuously (dd 16 MiB direct, in a loop), 60 s | without the bulk throttle: 60 s of playback took 66 to 69 s (11% of audio packets late), gaps up to 450 ms. With it: 60.6 to 60.9 s, largest gaps 20 ms, the drive at about 85 KB/s (1.8 to 1.9 MB/s without audio); no SCSI error or reset in dmesg. A higher TinyUSB task priority (19) instead: 66 s, not kept |
| same, 30 minute soak (the goal) | Savi playback and capture with the DOM read continuously, normal build, the node's 20 ms resend route | first try with the node's route not locked (so ignored by TCP): aplay stopped at 4 minutes, capture had 1.4 s gaps. With the locked route: 1,800 s of playback in 1,810.2 s (0.6%), no aplay error, largest gap 84 ms, the drive 10 x 16 MiB (91 KB/s, all reads identical), no SCSI error, 1,220 short (20 ms) resends from Linux; board internal RAM 91 KB free, lowest 78 KB; no restart |
| same, the node's resend timeout | Linux node on Debian 13 (6.12) attaching from the P4 | `TCP_RTO_MIN_US` refused by 6.12 (logged), host route added: `192.168.0.95 dev eth0 proto 201 scope link src 192.168.0.187 rto_min lock 20ms`; removed when the node stopped; the socket option path is coded, not run (no 6.15 kernel) |
| ESP32-P4 audio round 3 (11 December), resends and missed packets | Savi playback and capture, 2 minutes alone then 2 minutes with the DOM read continuously (1 MiB direct reads), diag builds; missed packets counted from the iso error counts in usbmon, resends from `ss` on the P4's connections | main (lwIP TCP timer 250 ms): 5 resends in 5 minutes with the plain node, 85 in 2 minutes with the node's 20 ms route (delayed ACKs answering after Linux's timeout). Timer 50 ms: 0 and 8. Timer 50 ms with lwIP and the EMAC on core 1: 0, 1 with 20 ms, 0 with 60 ms. Missed packets out/in: alone 0.10%, with the DOM 0.48/0.55% on one core, 0.26/0.27% with the network on core 1 (alone 0.08%). Using side: snd-usb-audio `lowlatency=0` and `--period-time=10000` leave capture at 1 packet per URB (about 990 a second); playback 6 per URB (167 a second), 5 with a 10 ms period |
| same, the bulk throttle | same, a build with the throttle off | the DOM read 1.5 MB/s next to the stream but audio missed 6.4% (out) and 7.5% (in) of its packets and 120 s took 123.9 s; with the throttle 93 KB/s and 0.27%: kept as it is |
| same, 30 minute soak | normal build (timer 50 ms, network on core 1, short transmit spins), plain node, Savi playback and capture with the DOM read continuously | 1,800 s of playback in 1,803.4 s (0.19%), no aplay error, 0.22% of packets missed each way, largest gap 24 ms, DOM 87 KB/s, 0 resends on the P4's connections, internal RAM low 89 KB, no restart (10 December: 0.57%, gap 84 ms, 1,220 timeouts) |
| same, regression | that build | Sonoff 1500 of 1500 pings with audio (median 7.0 ms), MOSART and DOM next to audio fine, DOM alone 1.56 to 1.66 MB/s, card reader no resets, CP700 5 s in 5.16 s |
| ESP32-P4 firmware updates, the update check (10 December) | 34 updates from the node in a row, alternating slots, the updater asking only the wired address for the first 150 s (then Wi-Fi too) | 34 of 34 kept, none rolled back, 17 to 289 s from upload to confirmed. After most restarts the cable link came up about 2 s after the start and dropped again within 2 s (PHY registers at the drop: BMCR 3100, BMSR 7849, ANAR 01e1, ANLPAR 0000, ANER 000f: the switch's advertisement gone); the board carried on over Wi-Fi and kept the build on its own health ("USB up and a network address for 30 s"), and the cable came back after an autonegotiation restart or a PHY reset, 6 to 200 s later. Before this change two good builds had rolled back that day. Not root caused: the switch side was not visible, and a cold power on was not compared (needs someone at the board) |
| same, a crash at restart | the first 22 of those updates | one restart panicked (core 1 store fault in emac_esp_dma_receive_frame, writing the EMAC receive poll demand register): the shutdown handler reset the MAC under the running receive task. Fixed (stop the driver instead); the 18 updates after the fix had no panic |
| same, the drop after a start (again) | 6 more restarts with the Savi streaming and the card reader attached mid stream, current build | 0 of 6 drops (2 of 18 in all). After most restarts the cable link dropped, so the headset was attached 70 to 240 s after the start, later than in the first tries; both earlier drops came about 53 s after the start, near the PHY reset the Ethernet manager does after 40 s without a link (a link to it is a guess, not shown) |
| same, regression after the round (final build) | Sonoff, MOSART receiver, SATA DOM, card reader, CP700 | with the Savi streaming: 1,500 of 1,500 Sonoff pings (median 7.4 ms), MOSART fine, 30 s of playback in 30.3 to 30.5 s; DOM alone 3 identical reads at 1.6 to 1.7 MB/s; card reader listed with no medium, no reset; CP700 5 s of playback in 5.15 s |
| same, limits and other backends | an S3 build | compiles; the ESP-IDF backend refuses isochronous URBs and other alternate settings with a log line (not run on an S3) |
| ESP32-S3 (GoouuuTech N16R8 style, USB-OTG pads bridged, Wi-Fi), USB stick in its own USB port, 11 December 2026 | Alcor 058f:6387 16 GB stick, full speed; rounds of attach, read 16 MiB direct, md5, detach, from the Debian 13 node; board console on its COM port | before: on two boards, rounds 1 and 2 good, then no disk in every later round (the board's console: from round 3 the stick did not even answer CLEAR_FEATURE on its control endpoint), and twice the board crashed after the third such round (assert `prvNotifyQueueSetContainer`, lwIP closing a connection). usbmon showed why the stick stopped: each bad round followed a session detached while Linux still had a command out (a 112 KiB READ under way; a TEST UNIT READY sent), and nothing ever resets the stick (the node's port reset never reaches the board). The crash: a session's end reported requests an earlier session had already given up on, writing into freed memory |
| same, with the fixes | same stick, 6 rounds; then 4 pairs of a read cut short on purpose (detach 10 s into it) followed by a whole read | 6 of 6 rounds good, identical data (two of them ended with a storage command cut short: port restarted at the end, "set up afresh", next round good); no crash. Cut short pairs: 4 of 4 whole reads good (disk in 2 to 4 s, identical data, no reset or error in the node's log), every cut session logged "a storage command was cut short" and restarted the port. An earlier build that only looked for transfers still out at the end missed a cut between a command's stages (nothing out, the drive still in the command): 1 of 2 whole reads found no disk, so the board now follows the Bulk-Only command and its status |
| same, SanDisk Ultra 0781:558a on the second S3 (12 December; no console on that board) | 6 rounds, then cut short pairs | rounds 1 and 2 good (identical data, no reset, unlike the 10 December build's 2 to 4 resets per attach), then from round 3 no disk: every session the stick takes INQUIRY's command block and never sends its 36 bytes of data; the second command then hangs. The board did restart its port at the end of such a session (the device list showed it go and come back), and a board restart did not help either: the stick needs its power cut (unplugged). Not explained; needs the console of the board it is on, and usbmon from the first round on |
| same SanDisk on the second S3, now with its console (12 December, after a replug), cut short pairs | first with the storage reset after the port restart: no help. Then the Reset Recovery at the session's end (storage reset, both halts cleared, leftover data drained) with the drain capped at 32 KiB: the drain hit the cap, the next INQUIRY got the old read's zeros (-EOVERFLOW), then the next drain finished it and the stick worked again, no power cut. Drain until nothing comes: 5 of 5 cut short pairs and 4 of 4 rounds, identical data, no reset; the cut sessions dropped 0, 4,109, 10,253, 90,893 and 114,445 bytes (old read plus its 13 byte status) and the port was never restarted. Reads took 78 to 95 s that night on both boards and on the earlier build too (98 s), so not this change |
| same, after review fixes (a drive gone during its recovery closed, the drain bounded to 3 s) | SanDisk on the second S3: 3 cut short pairs and 2 rounds; Alcor on the first S3: 2 cut short pairs and 2 rounds | SanDisk 3 of 3 and 2 of 2, identical data, every cut session took the Reset Recovery (dropped 0 to 114,701 bytes), no port restart. Alcor 2 of 2 and 2 of 2, identical data, no reset. Reads were slow (110 to 231 s for 16 MiB): pings from the node to both boards over Wi-Fi averaged 68 and 128 ms (up to 400 ms) that night, against 3 ms to the router on the cable |
| same, the ESP32-P4 (TinyUSB backend, Mixed) for comparison | SATA DOM 174c:225c, 3 pairs, detach 3 s into a 16 MiB read | 3 of 3 whole reads good; Linux reset the drive once each time and the reset reached it: no change needed there |
| ESP32-S3 board names (11 December) | second S3 board with the page password still admin; the node machine answering mDNS for `usb-bridge.local` (a test responder) | the board, unnamed, came up as `usb-bridge` and answered as `usb-bridge-2.local`; pairing code refused (password); `FirstSetup` with the name of the other S3 board refused ("already used by usb-bridge node esp-8966bc at 192.168.0.85 ... esp-8966bc-2 is free"); with `usb-bridge` refused ("a device at 192.168.0.187 (usb-bridge.local) ... usb-bridge-2 is free"); with a free name: restart, name and `NAME.local` in use, password set, pairing code given, still connected to its node. The first S3 board (set up before, no name stored) kept `esp-8966bc` and `usb-bridge-8966bc.local` |
| same, after review fixes | second S3 board named `usb-bridge` (the default, 10 characters, stored); a name ending in `-`; `FirstSetup` with a password once one is set; the first S3 board and the P4 (both set up before) on the new build | `usb-bridge` counts as chosen and a pairing code is given (before: a stored name of 8 or more characters was not read, so a board keeping the default stayed blocked); `bench-` refused; the password refused ("change it in Settings"); the first S3 board still answers as `usb-bridge-8966bc.local`, the P4 (named `p4-hub`) as `usb-bridge-d79017.local`. The Alcor stick on the first board with this build: 3 of 3 cut short pairs and 3 of 3 rounds, identical data, no reset |
| ESP32-P4 with this build (esp-usb 1.6.1 now in P4 builds too), Mixed, 12 December | update from the node, then the Savi 60 s both ways, with the Sonoff (50 pings a second) and with the SATA DOM read, then the DOM alone | update kept; audio: aplay 60.3 and 60.4 s for 60, largest gaps 24 ms playback, 16 ms capture; Sonoff 3,000 of 3,000 (median 7.1 ms); DOM alone 3 identical reads at 1.6 to 1.7 MB/s; no restart. Left on this build |

### ESP32-P4 hub stress setup

Used for the stress rows above (8 December 2026). Board hub = the board's
CH334F (1a86:8091). Bus ids as listed by the board.

| Bus id | Device | Speed |
|---|---|---|
| 1-1 | Board hub, CH334F 1a86:8091 | 480M |
| 1-1.1 | CSR Bluetooth dongle 0a12:0001 | 12M |
| 1-1.2 | General UDisk thumb drive | 480M |
| 1-1.3 | Plain 4 port hub, Genesys 05e3:0610 | 480M |
| 1-1.3.1 | FITFORT USB-C dock (own power supply), first hub 14cd:8601 (Super Top) | 480M |
| 1-1.3.1.1 | Dock billboard, VIA 2109:0102 (not shared) | 480M |
| 1-1.3.1.2 | Dock second hub, VIA 2109:2817 | 480M |
| 1-1.3.1.2.x | MOSART 2.4G receiver, Sonoff ZBDongle-P, Realtek 8153 network adapter, SanDisk MobileMate Micro card reader | 12M, 12M, 480M, 480M |
| 1-1.3.1.3 | Dock third hub 14cd:8601 (Super Top) | 480M |
| 1-1.3.1.3.x | Second CSR Bluetooth dongle, ASMedia AS2235 USB to SATA (DOM) | 12M, 480M |
| 1-1.3.1.3.y | Extra 5 port USB-C hub, VIA: Yealink CP700, 2.4G mouse, ASIX AX88179A network adapter, VIA PD3.0 controller (not shared) | 480M, 12M, 480M, 480M |
| 1-1.3.2 | Poly Savi 8200 base | 12M |
| 1-1.3.3 | TP-Link Realtek 802.11ac Wi-Fi adapter | 480M |
| 1-1.3.4 | Plantronics hub (CSR 0a12:4010) inside a Poly BT700, with the BT700 047f:02e9 behind it | 12M |
| 1-1.3.x | Logitech receiver 046d:c548 | 12M |

Positions changed during the test; the counts (7 hubs, 16 devices, 4 hubs in
the longest chain below the board hub) are what matter. Found and fixed with
this setup: TinyUSB stopping all setup when a hub or address limit was hit
(hathach/tinyusb #2177, #2212), TinyUSB's hub descriptor request refused by
the VIA 2109:2817 hub, our device table leak, the 8 device list cap, the 5
session limit, and internal RAM per attached device.

Not yet tested on hardware: the ESP32-S3 with radio sticks (USB storage on
the S3 is in the rows above; the ESP32-P4 rows cover real Zigbee, Bluetooth
and storage; 433 MHz and Z-Wave are untested on either), the ESP32-S3 wired
network with a real W5500 module,
Windows on ARM64, audio devices other than the Poly Savi 8200 (isochronous
rows above; no webcam or high speed audio device was at hand), USB network
adapters with a cable, and the Home Assistant app with a real Zigbee coordinator in
Zigbee2MQTT or ZHA.

## User interfaces

| Interface | How tested | Result |
|---|---|---|
| TUI (`usbbridge tui`) | model tests with a fake API; `test/lab/tui-smoke.sh` drives the real TUI in tmux against a real node and checks the screen | share, unshare, bundled keys, pairing code, tabs, help, quit all pass |
| Linux GUI (Debian 13, WebKitGTK 4.1) | `test/lab/gui-shot.sh` under Xvfb as a desktop user in the `usb-bridge` group, against the installed service, with clicks and typing; screenshots checked | overview, device list with in-use status, pairing through the form, attach (real vhci attach), empty states |
| Windows GUI (Server 2022, WebView2) | autologon desktop on a throwaway VM, clicks and typing from a script inside the session, QEMU screendumps checked | overview, pairing through the form, peer device list, attach (Windows shows the USB disk), "In use" shown for a device another machine holds, device names in Attachments, detach with confirmation (disk gone) |
| Group access | `test/lab/group-test.sh` | a group member can use the control socket without sudo; another user is refused |
| Web page with login (`--web :8443 --web-allow any`), Debian 13 | unit tests (`internal/ui`: login, cookie flags, default password refusals, cross site, password change ends other sessions, CLI reset ends sessions, rate limit, ranges, ingress mode, certificate names); live checks with curl and openssl; Playwright (Chromium) light and dark | login form, wrong password, banner, pairing code refused with the default password and issued after a change, change password dialog, log out, `web reset-password` logs the browser out; plain HTTP on the port refused; certificate SHA-256 equals the logged one; cross site login refused; locked out after 5 wrong passwords |
| `install.sh --web 8444 --web-allow 192.0.2.0/24` | install, checks, `--no-web`, uninstall on Debian 13 | service runs with the options from `/etc/default/usb-bridge`, page over HTTPS, certificate in the journal, login, `--no-web` removes the page, clean uninstall |

Serial mode on a Linux node (`test/lab/serial-live.sh`, Debian 13, three daemons):

| What | Device | Result |
|---|---|---|
| a shares in serial mode, b and c attach, pyserial over `rfc2217://` and `socket://` | CDC ACM gadget (dummy_hcd + g_serial) | 21/21 checks: every byte value both ways, 256 KiB each way and both at once (24 MiB/s to the device, 52 MiB/s back over a socket), 9600 7E2, 57600 8O1 and mark parity seen on the adapter, DTR and RTS on the wire (usbmon), modem lines match the adapter, takeover by the same node, another node refused then served, unplug (client told at once) and replug (attached again), `--usbip` binds usbip-host and `--serial` gives the device back to cdc_acm |
| the same through a second daemon sharing the Sonoff ZBDongle-P (CP210x) the ESP32-P4 shared over USB/IP | real Sonoff ZBDongle-P | `rfc2217://`: Z-Stack SYS_VERSION 2.7.1, 50 of 50 SYS_PING (median 6.1 ms), 10 of 10 reopens; `socket://`: 50 of 50, 5 of 5 (`test/lab/zstack-url.py`) |

Serial mode on a Windows node (09/12/2026, Windows Server 2022 VM, usbipd-win 5.3.0,
Silicon Labs CP210x driver 11.5.0.417 from the Microsoft Update Catalog). The
real Sonoff ZBDongle-P sits on the ESP32-P4, reaches a Debian VM over USB/IP,
and from there reaches the Windows VM through QEMU `usb-redir` (`usbredirect`
on the Debian side), so Windows sees a real CP210x on a virtual xHCI controller
and loads its real driver (COM3); this is not a direct pass through, and it adds
about 30 ms to every round trip. The Windows node shared it with `--serial`; two
Linux nodes (b and c) attached it. The echo device is Z-Stack's own MT
UTIL_LOOPBACK (`test/lab/zstack-loopback.py`), since the dongle cannot be wired
to loop back.

| What | Result |
|---|---|
| Z-Stack SYS_VERSION and SYS_PING (`zstack-url.py`) | `rfc2217://` 50 of 50 (median 31.7 ms), 10 of 10 reopens; `socket://` 50 of 50, 5 of 5 |
| every byte value, there and back, over `rfc2217://` and `socket://` | unchanged (1175 bytes in 8 frames each) |
| 400 frames of 249 random bytes both ways over `rfc2217://` | all identical (97 KiB each way; the dongle answers a loopback request in 400 ms, so this says nothing about speed) |
| baud rate 9600 and 57600 set over RFC 2217 | the dongle stops answering (115200 only), and answers again at 115200 |
| DTR and RTS | DTR off with RTS on holds the dongle in reset (no answer), both off runs it; the reset indication arrives |
| takeover by the same node, another node refused, then served | pass |
| unplug and replug the adapter (QEMU redirect removed and added) | the client is closed within seconds, a new connection while it is gone closes at once, the share and the client's attachment come back by themselves |
| `--usbip` then `--serial` again | usbipd-win binds then releases the device, the COM port is back, a USB/IP import turns into a serial port by itself |

Found and fixed: `share --serial` was refused for a device that usbipd-win held
for USB/IP, because Windows gives no device class and the COM port is not
there while the device is bound. A remembered COM port now counts as an adapter.

Also seen: on Windows the CP210x driver resets a Sonoff ZBDongle-P every time
its port is opened, with or without usb-bridge (a plain .NET SerialPort does it
too), so a request sent in the first moments after an open can be lost; clients
that ask again after a second or two are not affected.

Not run: Windows service mode with a serial share, a CH340 or FTDI adapter on
Windows, a composite CDC ACM device on Windows (the registry rule is unit tested
only), a direct pass through of a physical adapter, Windows 10 or 11 as the
node.

Test scripts: `ub.sh` (isolated test node as a transient systemd unit),
`serial-live.sh`, `serial-live.py`, `zstack-url.py`, `zstack-loopback.py`,
`disk-integrity.sh`, `serial-echo.py`, `zstack-ping.py`, `link-drop.sh`,
`stock-usbipd.sh` (control experiment), `vfat-hash.sh`, `check-modules.sh`.
