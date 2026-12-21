# usb-bridge on the ESP32-S3 and ESP32-P4

Firmware that turns an ESP32-S3 (N16R8: 16 MB flash, 8 MB octal PSRAM), or
the Waveshare ESP32-P4-WIFI6-DEV-KIT (see [ESP32-P4](#esp32-p4-waveshare-esp32-p4-wifi6-dev-kit)),
into a usb-bridge **sharing node**: USB sticks (Zigbee, serial and similar)
plugged into the board's USB host port are shared to up to 4 paired
usb-bridge nodes (Linux, Windows or the Home Assistant app), on both boards,
which attach them with their normal USB/IP client. On the S3 the port is
full speed only and takes one simple hub; the P4 has a high speed port with
its own hub for three sockets and room for more hubs behind it. Each
device is used by one node at a time and can be limited to chosen nodes.
For each node, either the ESP connects out (reverse connect, so only the
other node needs to be reachable), or the other node connects to the ESP's
listener on port 3241.

This is not ESPHome firmware; it runs alongside ESPHome devices.

The board only shares: it cannot use a device that another machine shares.

Status: early. On the ESP32-S3, with its built-in test devices, these are
tested: Wi-Fi, pairing started from either side, several peers, reverse connect and
incoming connections, attach through vhci-hcd, serial loopback, the HTTPS web
page and firmware update with rollback. Real devices have been used through
the S3 end to end: a Sonoff ZBDongle-P (USB/IP and serial mode), a CSR
Bluetooth adapter, USB sticks, hubs, and in a field test an ESP32 with a
CC1101 868 MHz radio, from a house on a 4G router (see docs/TESTING.md). Wired Ethernet (W5500) on the S3 is built but untested with
a real module. On the ESP32-P4 real hardware has been tested end to end: a
Sonoff Zigbee stick (USB/IP and serial mode), a CSR Bluetooth adapter, a USB 2
thumb drive, a USB-C dock, 7 hubs with 16 devices, Ethernet and Wi-Fi, and
firmware updates (see [Tested on the board](#esp32-p4-waveshare-esp32-p4-wifi6-dev-kit)).
Not tested on either board: 433 MHz, Z-Wave, Thread and Matter sticks.

## What works on the ESP32

Both boards suit small, slow devices that talk in short messages. They turn
them into network devices: a serial adapter or a Zigbee coordinator, plugged
into a small, cheap board anywhere in the house, used by Home Assistant or a
PC as if it were plugged in there. A 433 or 868 MHz stick, Thread, Matter and
Z-Wave dongles are expected to work too, but are not yet tested on hardware
on either board. Bluetooth dongles are tested on the P4 (a CSR adapter) and
expected to work on the S3.

The limits below are those of the ESP32-S3. The ESP32-P4 has a high speed
port, an Ethernet port of its own and room for hubs and docks, so it also
handles a USB 2 drive and a USB-C dock (see the P4 section). Even so, devices
that move a lot of data, or that need isochronous transfers, only really work
when shared from a PC, a Raspberry Pi or another full computer: webcams, sound
cards, and HDMI or display adapters. A full speed USB headset does work from
the P4 in USB speed Mixed, with limits (see [USB audio](#usb-audio-esp32-p4-usb-speed-mixed)).

Why, on the ESP32-S3:

* Full speed only. The S3's USB port runs at full speed, 12 Mbit/s,
  whatever the device supports. A USB 2 or 3 drive falls back to full speed
  and crawls. (The P4's port is high speed, 480 Mbit/s.)
* Wi-Fi sets the pace. Measured over Wi-Fi, USB/IP mode moves about 36 to 48
  KiB/s and serial mode about 91 to 103 KiB/s. A Zigbee or Z-Wave stick at
  115200 baud needs about 12 KiB/s, so that is plenty for a dongle and far too
  little for storage or video. The P4 has a 100 Mbit Ethernet port, used by
  default.
* 8 host channels. The S3's USB host has 8 channels. A hub takes 2, and
  each device takes 1 plus 1 for each endpoint it uses. That is one simple
  hub with 2 or 3 small devices at most. Devices that do not fit show as
  "unavailable: not enough USB channels". A device that fits alone can
  still be refused while another busy device holds the channels: tested
  with a hub holding a headset base, a Bluetooth adapter and a USB stick,
  the Bluetooth adapter attached only once the headset was detached, and
  the node reported only "device in error state". (The P4 has 16 channels.)
* Docks do not work on the S3. A USB-C dock holds several internal hubs, a
  Billboard device, an Ethernet adapter and often HDMI, which use up all 8
  channels before anything plugged into the dock is reached. (On the P4 a
  USB-C dock works: tested with a FITFORT dock. Its card readers were not
  seen: the dock's USB 2 hub (VIA VL817, 4 ports) has all 4 ports in use by
  other devices, so a card reader sits on the dock's USB 3 lanes only. The
  P4 has USB 2 only, so a USB 3 only card reader is never seen.)
* 5 V out. The native USB port must supply 5 V to the device. On the
  GoouuuTech ESP32-S3 N16R8 board that means bridging the USB-OTG pads on
  the underside (the IN-OUT pads only bypass the diode on the 5 V input
  pin, and do not feed the port); on other boards use a powered OTG
  arrangement (an OTG Y cable or a powered hub that feeds the device).
  Without it a hub's light blinks and nothing is seen. With USB-OTG bridged
  the board's 5 V points are joined: power it from one place only.

| Suits (both boards) | Does not work, or barely on the S3 (the P4 does better, see its section) |
|---|---|
| Serial adapters (CP210x, CH34x, FTDI, CDC ACM) | Wi-Fi and Ethernet adapters |
| Zigbee coordinator sticks (tested on the P4) | USB drives, card readers, SSDs (a USB 2 drive works on the P4) |
| 433/868 MHz radio sticks, Thread and Matter sticks, Z-Wave sticks (expected to work, not tested on either board); Bluetooth dongles (tested on both) | Webcams and capture cards (isochronous; the P4 in Mixed carries a full speed headset, with limits) |
| S3: one simple hub with 2 or 3 of the above. P4: hubs and docks | HDMI and display adapters; S3: USB-C docks |

### A device that stops answering (ESP-IDF backend: the S3, and the P4 at full or high speed)

The using machine's own port reset never reaches the board over USB/IP, so
a device keeps whatever state the last session left it in. A USB stick
detached while the using machine still had a command out (a read under
way, or the regular "is a disk in" check) stays in that command, and the
next session's first command never gets through: no disk appears. So when
a session ends with a storage command cut short, the board does the
storage class's own Reset Recovery before letting the drive go: a
Bulk-Only Mass Storage Reset, the halt of both bulk endpoints cleared, and
whatever the drive still holds of the old read read and dropped (log: "a
storage command was cut short: storage reset ok, N bytes of the old
command dropped"). If the drive does not take that, or a session ends with
requests the device never answered, the board switches its USB port off
and on and the device is set up afresh, with a real bus reset (log:
"restarting the USB port so it is set up afresh"). The same happens when a
device does not answer at all at the start of a session; the session then
goes on with the fresh device. Every device on the port goes and comes
back, so a restart is only done while no other device is in use, and at
most 3 times in a row; else the log says to unplug the device and plug it
in again. (A SanDisk Ultra cut in a read and then restarted this way would
not send data again until its power was cut; the Reset Recovery comes
first for that reason. With USB-OTG bridged the board cannot cut the
port's power itself.)

### Plugging hubs and devices in and out (ESP-IDF backend)

The board looks at its hubs every 2 seconds. A hub that no longer answers is
let go of (log: "hub at address N does not answer: let go of it"), so the
port is free for the next device. A device plugged into a running hub that
misses its first request is tried again: the board resets that one hub port
(log: "did not answer when it was plugged in: resetting that hub port"), at
most 3 times per plug in. Allow a few seconds before deciding a device is not
seen. Plugging an unpowered hub into an S3 can restart the board: the hub's
power up draws more than the board's 5 V can give for a moment. A powered hub
avoids that.

## Suitable boards

Any ESP32-S3 board with the right parts will do, and the Waveshare ESP32-P4
board below. Here is what to look for in an S3 board, and some boards to
start from.

What a board needs:

* An ESP32-S3 chip. Not a plain ESP32, ESP32-C3 or ESP32-C6: they have no USB
  host.
* The S3's native USB port brought out as a connector (often labelled USB or
  OTG, not the one marked UART or COM), so a dongle can plug into it. A USB-C
  socket needs a USB-C to USB-A OTG adapter.
* 5 V on that port for the dongle. Some boards have a solder bridge for it
  (the USB-OTG pads on the GoouuuTech board), some have a switch, and otherwise
  a powered hub or an OTG Y cable does the job.
* 16 MB of flash and 8 MB of octal PSRAM, which is the N16R8 module. This is
  what the firmware is built and tested for.
* Optional: a WIZnet W5500 Ethernet chip on the SPI pins, for a network cable
  instead of Wi-Fi.

| Board | Status | Key points |
|---|---|---|
| GoouuuTech ESP32-S3 N16R8 | Tested | 16 MB flash, 8 MB octal PSRAM. Two USB-C sockets, one marked UART and one marked USB for the native port. Bridge the USB-OTG pads on the underside for 5 V on the native socket. Needs a USB-C to USB-A OTG adapter. Sold by several shops as a generic "ESP32-S3-N16R8" board. The firmware was developed on it. |
| [Espressif ESP32-S3-DevKitC-1](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/index.html) (N16R8) | Expected to work, not yet tested | Same layout as the tested board. Choose the N16R8 or 1U-N16R8 version, as other versions have less flash or no PSRAM. Espressif's page does not say the native port supplies 5 V, so expect to need a powered hub or an OTG Y cable. The light is on pin 38 on board version 1.1, not 48: set it under menuconfig. |
| [Espressif ESP32-S3-USB-OTG](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-usb-otg/user_guide.html) | Expected to work, not yet tested | ESP32-S3-MINI-1 with 8 MB flash and no PSRAM, which is below the N16R8 the firmware is built for, so it may need a build with a smaller partition table and less memory. A full size USB-A host socket with 5 V at up to 500 mA, switched by the board, so no adapter cable. A small screen and buttons that the firmware does not use. |
| [Waveshare ESP32-S3-ETH](https://docs.waveshare.com/ESP32-S3-ETH) | Expected to work, not yet tested | ESP32-S3R8 with 16 MB flash, 8 MB PSRAM and a W5500 Ethernet chip on the board. The firmware has a ready made profile for its pins. One USB-C port, and the page does not say it can supply 5 V, so expect to need a USB-C to USB-A OTG adapter and a powered arrangement for the dongle. |
| [Waveshare ESP32-P4-WIFI6-DEV-KIT](https://docs.waveshare.com/ESP32-P4-WIFI6-DEV-KIT) (Rev 1.2) | Tested | ESP32-P4 build, not S3. High speed USB, three USB-A sockets on a hub, 100 Mbit Ethernet, Wi-Fi 6 from an ESP32-C6. Jumper on DEVICE for the hub. See [ESP32-P4](#esp32-p4-waveshare-esp32-p4-wifi6-dev-kit). |

Of the S3 boards, only the first has been used with this firmware. The others are chosen
from their makers' specifications, and the 5 V and USB details in particular
should be checked on your own board before you rely on it.

### ESP32-P4: Waveshare ESP32-P4-WIFI6-DEV-KIT

The same firmware also builds for the ESP32-P4 (`idf.py set-target
esp32p4`), for the Waveshare ESP32-P4-WIFI6-DEV-KIT (Rev 1.2 tested: ESP32-P4
chip revision 3.2, 32 MB PSRAM in the package, 16 MB flash). The board has
a USB hub with three USB-A sockets on the P4's USB port, a 100 Mbit
Ethernet port and Wi-Fi 6 from an ESP32-C6 on the board, so it makes a small
networked USB hub for several sticks at once.

What differs from the S3 boards:

* USB: set the jumper marked HOST and DEVICE to DEVICE (jumper on the
  middle pin and the DEVICE end). That connects the P4's high speed USB port
  to the board's hub (a CH334F). With the jumper on HOST the P4 drives one
  socket directly instead, at high speed, and the hub is off. From
  Waveshare's schematic and the bus ids seen on the board:

  | Socket | Jumper on DEVICE | Jumper on HOST |
  |---|---|---|
  | Double USB-A next to the jumper (J2), both sockets | hub ports 1 and 2 (bus ids 1-1.1, 1-1.2) | not connected |
  | Double USB-A next to the speaker connector (J8), one socket | hub port 3 (1-1.3) | not connected |
  | J8, the other socket | not connected | the P4 directly (1-1), high speed |
  | USB-C marked USB | the P4's separate full speed USB 1.1 port, not used by this firmware | same |

  The hub's fourth port goes only to two test pads (TP1, TP2) on the board.
  Which of the two J8 sockets is which is not marked; try a stick in each.
  For more than three devices, plug a USB hub into one of the hub sockets
  and use USB speed Mixed, which handles a hub behind the hub and mixed
  speeds. All the devices then share the one 480 Mbit/s link.
* USB speed, Full and High (ESP-IDF's USB host): ESP-IDF cannot reach
  full or low speed devices behind a high speed hub (it has no transaction
  translator), and most sticks are full speed. Full speed runs the port,
  and the hub with it, at full speed: every full speed stick works, and a
  USB 2 drive runs at full speed too. High speed makes high speed devices
  behind the hub run at 480 Mbit/s, and the full speed ones are then not
  seen (the page says so). With the jumper on HOST and nothing but one device in the
  direct socket, high speed suits a drive.
* USB speed, Mixed (the default for new boards): a second USB host stack,
  TinyUSB (vendored in `components/tinyusb`, see its `VENDORED.md`), which
  does the split transactions ESP-IDF cannot. The hub runs at high speed
  and every device at its own speed behind it: a drive at 480 Mbit/s next
  to full speed sticks. Full speed and High speed (above, ESP-IDF) stay as
  the fallbacks under Settings, USB speed; a board keeps the speed it has
  stored. Menuconfig: `UB_USB_TINYUSB`, `UB_USB_MIXED_DEFAULT`.
  Isochronous transfers (USB audio) work in Mixed only, with limits (see
  "USB audio" below); Full and High speed refuse them. Tested on the
  board in Mixed: the Sonoff, the drive at 480 Mbit/s (2.2 MB/s read over
  the cable) and the Bluetooth dongle, alone and all at once, USB/IP and
  serial mode, 5 of 5 restarts.
* 16 USB host channels instead of 8, so several devices at once. Up to 14
  sessions at once (devices in use plus lists). Up to 4 paired nodes, as on
  the S3.
* Wi-Fi comes from the ESP32-C6 over SDIO (esp_hosted 2.13.1 and
  esp_wifi_remote; the page and the setup network work as on the S3). The
  firmware reads the radio's signal and channel every 5 seconds rather than
  on every status request (each is a message to the C6), and keeps
  allocations up to 16 KB in internal RAM, as esp_hosted's buffers are DMA
  targets; with them in PSRAM the link failed under traffic.
* Ethernet: the built in port (IP101) is chosen by default, so on Network
  Auto a cable takes over from Wi-Fi as soon as it is plugged in. Each
  link up is logged with its speed, duplex, autonegotiation, what the
  switch offered and how long the link was down; the Status card shows the
  speed and how many times the link dropped. With no link for 20 s after
  the start or a drop, autonegotiation is restarted, and 20 s later the
  PHY is reset once (also for a W5500 on the ESP32-S3).
* No RGB light. The BOOT button (GPIO 35) is also the Ethernet's data pin
  TXD1, so once the built in Ethernet runs it is not a button. At each
  start the firmware watches BOOT for 3 seconds before it starts Ethernet
  (so a start takes about 3 seconds longer; the serial console says so).
  Pressed in that window, Ethernet stays off for this start and BOOT works
  as on the S3: held 3 s, setup mode; held 10 s, the page password goes
  back to `admin` and the setup network is open for 10 minutes. Not
  pressed, Ethernet starts as usual. GPIO 35 is also a strapping pin: BOOT
  held during reset puts the chip in its download mode. So the steps are:
  press RST, release it, then immediately press and hold BOOT for 10 s,
  then release. If BOOT is held through reset by mistake, press RST again.
  With Network set to Wi-Fi only (or module None) BOOT works all the time.
  After the 10 s hold the network settings go back to their defaults,
  which on this board are Auto with the built in Ethernet: from the next
  start a cable is used again.
* Setup: a device on a hub port that does not answer while it is being set
  up would leave the hub's other ports dark (the host library has no
  timeout there and sets up one device at a time). A watchdog notices a
  port with a device but nothing set up for 6 seconds and starts the USB
  port again; the log says "did not answer during setup". On the test
  board a USB 2 drive did this on about half of all starts, and the restart
  brought everything up within 15 seconds of boot. That is the ESP-IDF
  backend (Full and High speed). In Mixed (TinyUSB) the watchdog asks every
  hub for its ports' status every 2 seconds. A port with a device that is
  not set up after 10 seconds is switched off and on (that port only, also
  on hubs that switch all ports together), at most twice; only if other
  ports wait too is the USB stack started again (at most 4 times), and a
  port that still fails on its own is given up ("giving up on the device on
  1-1.3 port 2"). The USB devices card on Status shows the hubs and what
  is on them as a tree, with each port that is not set up and why.
* Hubs and docks (Mixed): we advise at most 5 hubs in total, counting the
  board's own hub and hubs built into devices (some headsets and docks
  contain hubs), and at most 8 devices in use at once (attached by a
  peer). The firmware supports up to 10 hubs and 24 devices plugged in,
  and the USB card shows how many hubs are in use and how many devices are
  plugged in and in use (amber above the advised number). Hubs are always
  polled; a device only costs bus time and memory while it is in use. With
  many hubs and busy devices the USB controller's 16 channels are shared
  between more polling, so devices can respond more slowly and setups are
  less reliable. USB also allows at most 5 hubs in a chain; deeper chains
  are listed with a warning.
* How the advice was measured (8 Dec 2026, firmware on Ethernet, 940 as
  the peer, 7 hubs including one inside a Poly BT700 and 16 devices
  plugged in): a Sonoff Zigbee 3.0 Dongle Plus attached over USB/IP
  answered 300 Z-Stack SYS_PING requests per step. Sonoff alone: median
  6.1 ms, p95 7.0 ms, worst 7.6 ms. With 3 HID receivers in use too: 6.1,
  7.1 and 8.5 ms. With 8 in use (HID receivers, BT700, CSR Bluetooth, Poly
  Savi, Yealink CP700): 6.1, 7.7 and 9.8 ms, no errors. With 4 in use and
  a flash drive being read (100 MB at 1.8 MB/s): 9.1, 13.5 and 55 ms, no
  errors. Host channels in use never passed 3 of 16. Latency hardly moves
  with plugged in or idle devices; bulk traffic and internal RAM set the
  limit: each device in use takes about 12 KB of internal RAM (156 KB free
  with none, 55 KB with 8), so a new device session is refused, with a
  reason, when less than 48 KB is free. Measured with Ethernet and 8
  devices in use (a Sonoff Zigbee stick, a CSR Bluetooth adapter, Poly Savi
  and BT700 headsets, a Yealink CP700 and three wireless HID receivers), free
  internal RAM was about 59 KB. 40 new HTTPS connections to the board's page
  (20 rounds of 2 at once) took it no lower than 47 KB, with no restart and no
  device dropped. The short dips seen after a start are HTTPS handshakes of
  the page in the web server task, not start up itself. Steady free internal
  RAM with nothing in use is about 150 to 153 KB.
* Configuration descriptors up to 2 KB. A device
  past those limits is not set up: its port is switched off, the log and
  the tree say which limit, and the other ports carry on. The port is
  switched on again by itself every 5 minutes (`CONFIG_UB_USB_AUTO_RETRY_S`,
  300 s), so the device is set up once room has come free, and a device
  unplugged from a port without power is noticed. Retry on the page still
  switches it on at once. Tested with the hub limit lowered to 6 and the
  retry at 60 s: the 7th hub's port was refused, switched off, switched on
  again every 60 s, and refused again while the limit held. Over-current on a
  hub port is logged. A USB-C dock on a USB-A port shows a "billboard"
  device (its display mode is not available there): it is listed greyed
  out and never shared. Tested with a FITFORT USB-C dock (two VIA hubs and
  a Realtek RTL8153 LAN inside) on a 4 port hub with four devices on the
  board's hub: every device came up, 5 hubs and 8 devices. A bus powered
  dock pulled the board down (a restart from power on): give docks, drives
  and hubs their own power. After a start from power on or a power dip the
  log and the Status card say that a USB device may have drawn too much.
* Firmware files: `usb-bridge-esp32p4-VERSION-full.bin` (serial flash at
  0x0; the bootloader sits at 0x2000 on the P4, the full image takes care
  of that) and `-ota.bin` (update from the page). The P4 build runs only on
  chip revision 3.x.
* The ESP32-C6 on the board runs esp_hosted firmware of its own, which
  should match the version in this firmware (2.13.1). Waveshare ships an
  early 2.x that reports no version. The Firmware tab shows the C6's
  version and takes an update for it: build the esp_hosted 2.13.1 slave for
  the ESP32-C6 (`idf.py create-project-from-example
  "espressif/esp_hosted==2.13.1:slave"`, `idf.py set-target esp32c6`,
  `idf.py build`) and upload `build/network_adapter.bin`, preferably over
  the cable (API: `POST api/coproc-ota` with the image). The C6 writes it
  into its other slot, so a failed transfer leaves its firmware as it was.
  The C6's own serial port is only on the 4 pin header next to it (RX, TX,
  IO9 and GND), for recovery with a USB serial adapter.

Tested on the board (Rev 1.2, chip revision 3.2), against a Linux node:

| Test | Result |
|---|---|
| Start, Wi-Fi, page, setup network name, mDNS, pairing (first pairing preset) | works |
| Ethernet: cable in, address, Wi-Fi steps aside on Auto | works |
| Update from the page | works over the cable (1.58 MB in 12 s) and over Wi-Fi (5 of 5, 10 to 11 s, with the C6 on esp_hosted 2.13.1) |
| C6 firmware update from the page | Waveshare's C6 firmware to esp_hosted 2.13.1 over the cable in 16 s |
| Sonoff Zigbee 3.0 Dongle Plus (CP2102N, Z-Stack) over USB/IP | `/dev/ttyUSB0`, Z-Stack answers, 50 of 50 requests in one session, 10 of 10 open and close cycles |
| The same stick in serial mode (CP210x driver on the ESP) | rfc2217: 50 of 50, 10 of 10 cycles |
| USB 2 thumb drive, read only | 822 kB/s at full speed; 2.2 MB/s at high speed through the hub (full speed sticks then refused, as described) |
| CSR Bluetooth 2.0 dongle | `hci0` on the Linux node, inquiry finds devices |
| All three at once | all work together (drive 751 kB/s while the others are in use) |
| Restarts | all three devices after 5 of 5 resets and 3 of 3 restarts |

Devices (a Linux node, Debian 13):

* HID receivers and the HID part of headsets work. Audio works in Mixed,
  with the limits below.
* USB network adapters whose Linux driver picks another configuration need
  it set to 1 by hand on the using machine:
  `echo 1 > /sys/bus/usb/devices/BUSID/bConfigurationValue`.
* Storage works at about 2 MB/s (read only tested).

### USB audio (ESP32-P4, USB speed Mixed)

Isochronous transfers, which audio devices use for their sound, are carried
in Mixed (TinyUSB) only, on the wired network. Tested with a Poly Savi 8200
headset base (full speed, behind a hub; 48 kHz stereo playback in 196 byte
packets, 16 kHz stereo capture) and a Yealink CP700 speakerphone (high
speed, a packet every 1 ms) attached to a Debian 13 node (snd-usb-audio). See [docs/TESTING.md](../../docs/TESTING.md) for the
figures. What to expect:

* Playback and capture work, alone and at once, and the stream starts and
  stops cleanly (40 of 40 starts). Detaching the device in the middle of a
  stream ends it on the using machine at once, and it plays again when
  attached again.
* With the board otherwise quiet, under 0.1% of packets are missed. Each
  missed packet is reported as missed to the using machine (a 1 ms gap in
  the sound), never as a failed transfer.
* Linux keeps only about 18 ms of audio in flight to the device, so a
  network resend that waits Linux's minimum timeout of 200 ms is heard as
  a gap, and a gap over about half a second makes ALSA give up on the
  stream (aplay: "Input/output error"). Two things keep resends rare and
  short. The board's Ethernet has 20 transmit buffers (the default 10 hold
  3 full frames: a stream's many small replies filled them and ACKs were
  lost) and waits up to 10 ms for room rather than dropping a frame. And the
  usb-bridge Linux node shortens the minimum resend timeout for its
  connections to boards to 60 ms: with the socket option `TCP_RTO_MIN_US`
  on kernel 6.15 and later, otherwise with a host route to the board
  (`rto_min lock 60ms`, routing protocol 201) added while a device is
  attached and removed afterwards. It is on by default; see `rto_min_ms`
  and `--rto-min` in docs/manual/configuration.md. On another machine,
  `ip route add BOARD_IP/32 dev ETH rto_min lock 60ms` (as root) does the
  same by hand. The board sends its delayed ACKs within 50 ms (lwIP's TCP
  timer, `CONFIG_LWIP_TCP_TMR_INTERVAL`; 250 ms by default), so a quiet
  session (a drive waiting for the throttle) is not resent needlessly: 1
  resend in 2 minutes with a 20 ms minimum (85 with the old 250 ms timer),
  none with the default 60 ms or Linux's own 200 ms.
* The P4 runs lwIP's task and the Ethernet interrupt and receive task on
  core 1 and TinyUSB on core 0: on one core, network bursts above TinyUSB's
  priority made audio packets miss their frame.
* While audio streams, replies on its session go out at most every 3 ms
  (several URBs per TLS record), which took the session's CPU from 86% to
  about 65% of a core.
* A drive next to the stream: while any isochronous stream runs, bulk
  transfers (drives, network adapters) are limited by a control loop that
  backs off when audio packets come late or the network is short of room,
  and recovers slowly when all is clean (CONFIG_UB_USB_BULK_THROTTLE, on
  by default; the log shows the limit every 10 s). Without audio bulk runs
  at full speed. Measured with a SATA drive read continuously next to the
  Savi playing and recording: 30 minutes of playback in 30 min 10 s (0.6%
  slow), no aplay error, largest gap 84 ms; the drive got about 90 KB/s
  meanwhile (1.8 to 1.9 MB/s without audio). Without the throttle the same
  playback ran 10 to 15% slow and stopped after a few minutes. With the
  network on core 1 (above): 0.27% of audio packets missed at the
  throttle's floor (0.08% with audio alone); without the throttle the drive
  read 1.5 MB/s but audio missed 6 to 7% of its packets, so the throttle
  stays. A Zigbee
  stick and HID receivers next to the stream made no difference.
* Limits: at most 4 isochronous endpoints on the board at once (a headset
  uses 2), no high bandwidth endpoints (more than one packet per
  microframe), no high speed endpoints polled more often than every 1 ms
  (many USB 2 audio class devices and webcams), and a stream starts only
  with 56 KB of internal RAM free. A refused setting is logged and the
  using machine sees a stall.
* Known problem: in the first minute or two after the board starts,
  attaching another device while a stream runs twice made every USB device
  on the board drop and come back (2 of 18 tries with a card reader, none
  in the last 14); sessions end and the using machine attaches them again.
  Both drops came about 53 s after the start, near the time the Ethernet
  manager resets the PHY when the cable link has not come up; whether that
  is the cause is not proven.
* The using machine's kernel logs "Not yet implemented" (vhci_hcd has no
  frame number) many times a second while snd-usb-audio runs; it is
  harmless.
* The ESP32-S3, and the P4 at Full or High speed (ESP-IDF's host library),
  refuse isochronous transfers, with a log line once per session.

## Serial bridge mode

Each serial adapter can be shared in one of two ways (Status tab, "USB/IP
or serial", or `SetSerial(key, on, "115200 8N1")`):

* **USB/IP** (the default): the computer attaches the USB device and its own
  driver runs it (`/dev/ttyUSB0`, a COM port). Every USB request crosses the
  network.
* **Serial port**: the ESP drives the adapter itself and sends only the
  serial data, the line settings and the DTR and RTS lines. Supported
  adapters: CDC ACM (most sticks with native USB, CH343, CH9102), Silicon
  Labs CP210x (CP2102, as on the Sonoff ZBDongle-P and many 433 MHz
  sticks), WCH CH340/CH341 and FTDI FT232R style chips. The computer needs
  no USB/IP driver at all, so this also works where vhci-hcd or usbip-win2
  is missing.

On the computer, `usbbridge attach ESP-NAME KEY` offers a device in serial
mode as a network serial port, `127.0.0.1:7000` by default (`usbbridge
status` shows it; `--listen HOST:PORT` to choose). Zigbee2MQTT opens it as
`tcp://127.0.0.1:7000`, ZHA and zigpy as `socket://127.0.0.1:7000`, pyserial
tools as `rfc2217://127.0.0.1:7000`. A program that starts with a Telnet
command gets RFC 2217 and sets its own baud rate, format and DTR and RTS
lines; any other program gets the plain stream at the baud rate and format
chosen on the page (default 115200 8N1). One program at a time: a new
connection takes over from the old one. Switching the mode on the page
ends the current session; an attached computer comes back in the new mode
by itself.

A new serial session is refused, with the reason "the board is short of
memory: too many devices in use at once", when less than 48 KB of internal
RAM is free, as a USB/IP session is (see the ESP32-P4 section). Tested with
the limit raised to 200 KB: a USB/IP import and a serial connection were both
refused with that reason.

Why it helps: fewer round trips per byte (one write instead of a USB/IP
URB exchange), no 2 KiB `cdc_acm` window, and the adapter's own polling
stays on the ESP. Measured on the S3 over Wi-Fi with the test devices:
91 to 103 KiB/s streaming in serial mode against 36 KiB/s over USB/IP at
the same time; the time for one short message and its answer is the same
(16 to 18 ms median, the Wi-Fi round trip). On the S3 it is tested with the
test devices (CDC ACM) only. On the P4 the CP210x code is tested with a real
Sonoff ZBDongle-P over rfc2217 (50 of 50 Z-Stack requests, 10 of 10
reopens); the CH34x and FTDI code follows the Linux drivers and is untested
on hardware on both boards. The protocol is in [PROTOCOL.md](PROTOCOL.md)
section 7.

## Wired network (W5500)

The ESP32-S3 has no Ethernet of its own; a WIZnet W5500 on SPI gives it a
cable connection (ESP-IDF's `esp_eth` driver, lwIP on top, as on Wi-Fi). The
ESP32-P4 board has its own Ethernet port (IP101, tested), used by default;
the modes below apply to both. Settings, Network:

* **Auto** (the default): the cable carries the traffic while it is
  plugged in and has an address. Wi-Fi then leaves its network (otherwise
  traffic to the local network would still go out over Wi-Fi) and joins
  again when the cable goes; the cable takes over again when it returns.
  The wired interface also has the higher route priority.
* **Wired**: Wi-Fi stays off. If no W5500 answers at start, Wi-Fi is used
  anyway, so the device stays reachable; with no wired network for 2
  minutes the setup network comes up.
* **Wi-Fi**: the module, if any, is not started.

Ethernet module: **None** (default; nothing of the Ethernet code runs),
**Waveshare ESP32-S3-ETH** (its built in W5500: SCLK 13, MOSI 11, MISO 12,
CS 14, INT 10, RST 9, from Waveshare's "ESP32-S3-ETH Development
Environment Setup ESP-IDF" page, docs.waveshare.com/ESP32-S3-ETH),
**W5500 module on the GoouuuTech board** (wire SCLK 12, MOSI 11, MISO 13,
CS 10, INT 4, RST 5, 3.3 V and GND: the SPI2 pins of the IO MUX plus two
free pins, clear of USB 19 and 20, flash and octal PSRAM 26 to 37, the
strapping pins 0, 3, 45 and 46, the console UART 43 and 44 and the light
48), or **other pins** (`SCLK,MOSI,MISO,CS,INT,RST`, INT and RST may be
-1; the page refuses the pins above). Saving restarts the device.

The Status tab shows the module and its state (no W5500 found, no cable,
cable in, connected), each address, and which network is in use. The
listener, the web page and mDNS answer on every interface; reverse connect
follows the default route; the self-signed web certificate names the
addresses known when it was made and is kept after that, so it does not
change with the address (your own certificate is left as it is).

Without a W5500 the start fails in about 0.1 s (111 ms, tested on the
board with both profiles' pins unconnected: the page was back as fast as
with no module, Wi-Fi unchanged). If the Ethernet start crashes or hangs
(15 s) three starts in a row, the next start leaves it off (a power cycle
or a normal restart tries again), and holding BOOT for 10 seconds sets the
network back to Wi-Fi with no module, so a wrong module or wiring cannot
lock out a board without a serial cable. Wired mode is untested with a real
W5500.

## Home Assistant entities (MQTT)

Settings, Home Assistant: with a broker address (`mqtt://HOST:1883`, for
example the Mosquitto broker app), a user and a password, the device
publishes Home Assistant MQTT discovery entities and they appear under one
device in the MQTT integration (opt in; off by default). The password is
stored on the device like the other secrets and never shown again (the
page only says whether one is stored; leave the field empty to keep it).
API: `SetMqtt(on, uri, user, password)`; turning it off keeps the settings,
unless the address, user and password are all empty: then the broker, its
password and any CA certificate are forgotten.
For an encrypted connection see "Encrypted MQTT" below.

| Entity | What |
|---|---|
| Link to NODE (binary sensor, connectivity) | one per paired node: connected (it connects here) or the reverse link is up |
| DEVICE plugged in (binary sensor) | one per device plugged in or seen before |
| DEVICE attached by (sensor) | the node using it, or nobody |
| DEVICE mode (sensor, diagnostic) | USB/IP, or serial port with its line settings |
| Network, IP address, Wi-Fi signal, Firmware (diagnostic) | Wi-Fi or Ethernet, the address in use, dBm, version |
| Restart (button) | restarts the device |
| Show pairing code (button) | makes a pairing code, which shows only on the device's own page (never in Home Assistant); refused while the page password is the default |

Topics: `homeassistant/<component>/usbbridge_xxxxxx/<object>/config`
(retained; object ids end in a short hash of the node name or device key,
so any name fits), `usb-bridge/usbbridge_xxxxxx/state` (JSON, retained, on
every change and every minute), `usb-bridge/usbbridge_xxxxxx/status`
(online, or offline as the last will) and `usb-bridge/usbbridge_xxxxxx/cmd`
(button presses; a retained message there is ignored, so it cannot restart
the device over and over). Device names in entities stay the same while a
device is unplugged (the product name is remembered from when it was last
seen since the last start) and two of the same kind are told apart by
serial number. The broker address and state show only to a logged in
user; an address with a user or password in it is refused. Entities of a
node or device that went while the device was off stay in Home Assistant
until deleted there. Plain `mqtt://` is the default; `mqtts://` is optional
(see below).
Memory: the lists live in PSRAM and only while MQTT is on.

### Using the Mosquitto broker app in Home Assistant (alongside Zigbee2MQTT)

The Mosquitto broker app is the usual broker in Home Assistant OS. The board
works with it, and with Zigbee2MQTT running on the same broker.

1. Make a separate Home Assistant user for the board: Settings, People,
   Users, Add user. Call it for example `usb-bridge`, turn on "Can only log
   in from the local network", and do not make it an administrator. The
   Mosquitto app accepts Home Assistant users. Do not reuse the login that
   Zigbee2MQTT uses, so that each can be changed or removed on its own.
2. On the board's page, Settings, Home Assistant, enter the broker address as
   `mqtt://HA_IP:1883`, using Home Assistant's IP address (for example
   `mqtt://192.0.2.20:1883`), not `homeassistant.local`. Enter the new user
   name and password and turn it on.
3. The MQTT integration in Home Assistant must have discovery turned on. It is
   on by default, with the prefix `homeassistant`.
4. It sits happily next to Zigbee2MQTT. The board uses the topics
   `usb-bridge/...` and `homeassistant/...`, and Zigbee2MQTT uses
   `zigbee2mqtt/...`, so they do not clash. If you gave the Mosquitto app a
   custom ACL file, allow the board's user to read and write those two topic
   trees.
5. If the Zigbee stick is plugged into the board, Zigbee2MQTT does not reach
   it through MQTT. It reaches it through serial mode: attach the stick on the
   computer that runs Zigbee2MQTT, which offers it
   as a local network serial port, and point Zigbee2MQTT at
   `tcp://127.0.0.1:7000` (or the port `usbbridge status` shows). MQTT only
   carries the board's own status entities.
6. To remove it, turn MQTT off on the board's page first, then delete the
   device in Home Assistant (Settings, Devices and services, MQTT). The
   discovery messages are retained, so the entities stay until you delete
   them there.
7. Security: `mqtt://` on 1883 is not encrypted, so the password travels
   unencrypted on the local network. Use a dedicated user and keep this to
   your home network, or turn on TLS as described below. Pairing codes never
   go over MQTT.

Optional: TLS on 8883 with the Mosquitto app. Plain 1883 stays the usual
choice at home and keeps working alongside this. If you want the board to
use an encrypted connection anyway:

1. Put a server certificate and its key in Home Assistant's `/ssl` folder
   (for example with the Samba or SSH app), for instance `mosquitto.crt`,
   `mosquitto.key` and the certificate of the CA that signed it, `ca.crt`.
   The server certificate must contain the name or IP address you will type
   on the board's page.
2. In the Mosquitto app's configuration, set `certfile: mosquitto.crt` and
   `keyfile: mosquitto.key` (and `cafile: ca.crt` if you use your own CA),
   and restart the app. The app then also listens on 8883. Port 1883 stays
   open, so Zigbee2MQTT and everything else keep working unchanged.
3. On the board's page enter `mqtts://HA_IP:8883`, choose "A CA certificate
   I paste here" and paste the text of `ca.crt`. Save.

### Encrypted MQTT (mqtts://)

Encryption is optional. Plain `mqtt://` to port 1883 is the default, and is
what you use for Home Assistant with the Mosquitto broker app and Zigbee2MQTT
on your own network. `mqtts://` is for a broker reached across
networks you do not control, such as a cloud MQTT service (these usually
require TLS), or a broker set to encrypted only. The port is 8883 unless the
address names another. Rules:

- The broker's certificate is always checked. There is no option to skip the
  check.
- The host in the address must be one of the names (or IP addresses) in the
  certificate. A certificate made for `broker.example` does not work for
  `mqtts://192.168.1.10`.
- Trust comes from one of two places, chosen on the page. Either a CA
  certificate in PEM pasted on the page (your own CA, or the broker's own
  certificate if it is self signed; up to 6 KB, a few certificates at most),
  or the public CAs built into the firmware (the Mozilla list that ships with
  ESP-IDF, for brokers whose certificate comes from a public CA).
- A pasted CA is checked when you save (it must be PEM, only certificates,
  none expired) and is stored on the device. The page shows it back only as
  its subject and expiry date.
- Dates are checked, so the board's clock must be right. It sets itself from
  the network (SNTP) soon after it connects.
- When the connection fails the page says why under "Now": the certificate
  is not trusted (not signed by the chosen CA, expired, or the clock is
  wrong), the certificate is not for the name in the address, or the port is
  not a TLS port.

API: `SetMqttTrust(trust, caPem)` first (trust is `bundle` or `ca`; an empty
`caPem` keeps the stored certificate), then `SetMqtt(on, uri, user,
password)`, which restarts the connection with both.

## Layout

| Path | What |
|---|---|
| `PROTOCOL.md` | the wire protocol, as the Go node speaks it, byte for byte |
| `components/ubproto` | USB/IP codec, the URB session (the stub's job), hello and reply lines, JSON, logging. Portable C. |
| `components/ubpair` | node key and certificate, fingerprints, pairing proofs and codes, TLS 1.3 client and server (mbedTLS) |
| `components/ubnode` | the node: pairing started from either side, reverse connect slots, the listener, serving `list` and `usbip` |
| `components/ubfake` | fake CDC ACM loopback devices behind the backend interface, and the mux that adds them to the real USB port as test devices |
| `components/ubusbhost` | the real backend on the ESP-IDF USB Host Library |
| `components/ubserial` | serial bridge mode: the CDC ACM, CP210x, CH34x and FTDI drivers on the backend interface, and the RFC 2217 server. Portable C. |
| `components/ubweb` | the web page and its API, captive portal DNS, password hashes (`ub_pwhash.c` is portable) |
| `main` | the ESP app: NVS, Wi-Fi and the setup network, the W5500 wired network (`eth_mgr.c`), Home Assistant over MQTT (`ha_mqtt.c`), mDNS, light and button, update check, start (`idf_component.yml` pulls `espressif/mdns`) |
| `host` | plain CMake build of the portable parts for Linux: unit tests and `ubnode_host` |

The device backend interface is `components/ubproto/include/ub_backend.h`
(list, open, submit, unlink, close).

## Flashing a release

Each [release](https://github.com/mjb-is/usb-bridge/releases) has two files
per chip:

| Board | First flash, over USB | Update from the page |
|---|---|---|
| ESP32-S3 | `usb-bridge-esp32-VERSION-full.bin` | `usb-bridge-esp32-VERSION-ota.bin` |
| ESP32-P4 (Waveshare ESP32-P4-WIFI6-DEV-KIT) | `usb-bridge-esp32p4-VERSION-full.bin` | `usb-bridge-esp32p4-VERSION-ota.bin` |

The full image holds the bootloader, partition table and firmware, and is
written at address 0x0 on both chips. Connect the board's serial (UART) USB
port to a computer with Python and run, for example on the P4:

```
pip install esptool
python -m esptool --chip esp32p4 write_flash 0x0 usb-bridge-esp32p4-0.4.3-full.bin
```

Use `--chip esp32s3` and the `usb-bridge-esp32-...` file for the S3. If
esptool cannot connect, hold BOOT, press and release RST, then release BOOT,
and run it again. A browser flasher such as
[ESP Tool](https://espressif.github.io/esptool-js/) (Chrome or Edge) works
too: add the full image at address 0x0. Then set the board up as below.
Later versions go on from the page (Firmware tab) with the `-ota.bin` file;
settings and pairings are kept.

## Building for the board

```
idf.py set-target esp32s3
idf.py menuconfig        # "usb-bridge": optional presets, light and button pins
idf.py build flash monitor
```

ESP-IDF 5.5 (built and tested with 5.5.6). `sdkconfig.defaults` sets what
every board shares: the flash size, PSRAM, the partition table with two OTA
slots and rollback, the mbedTLS options (TLS 1.3, threading) and the network
buffers. ESP-IDF then reads `sdkconfig.defaults.esp32s3` or
`sdkconfig.defaults.esp32p4` for the chip: octal PSRAM and the W5500 on the
S3; chip revision 3.x, the ESP32-C6 Wi-Fi (esp_hosted, pulled in only for
the P4 by `main/idf_component.yml`), the built in Ethernet and the hub port
timing on the P4. For the P4:

```
idf.py set-target esp32p4
idf.py build flash monitor
```

To build both from one tree, give each its own build directory and
sdkconfig, as the release workflow does:
`idf.py -B build-esp32p4 -D SDKCONFIG=sdkconfig.esp32p4 -D IDF_TARGET=esp32p4 build`.

## Test devices

Every build can share up to 4 virtual test devices next to whatever is
plugged in: loopback serial ports (CDC ACM, what is written comes back) on
their own bus 9, with keys `1209:0001:FAKE0001` to `FAKE0004`. They use no
USB host channels and do not touch real devices, and each one can be
attached by a different node at the same time. Turn them on under Settings,
Test devices (or `SetTestDevice(count)`, 0 for off); `TestPlug(n, false)`
and `TestPlug(n, true)` unplug and plug device n, to test reattaching. They
are off on a new board and stay on across a restart only while on; Status
shows an amber note while they are. `host/tools/loopback_test.py` measures
the link through one (see Throughput).

## Setting up a board

1. Power it. With no Wi-Fi stored the light blinks blue and the device
   opens its setup network `usb-bridge-XXXXXX` (last digits of its MAC),
   protected by WPA2 with the device's own setup password (see
   [The setup network password](#the-setup-network-password)).
2. Join that network with a phone or laptop. The setup page opens by itself
   (captive portal); if not, browse to `http://192.168.4.1/`.
3. Log in with the default page password `admin`. Pick the home network
   (Scan), enter its password and optionally a name for the device. Save:
   the device restarts and joins the network. Routers list it under its
   name.
4. Open `https://ITS-ADDRESS/` (or `https://usb-bridge.local/`, see
   [Finding the board](#finding-the-board-mdns)) from the home network
   (plain `http://` is sent on to HTTPS) and accept the browser's warning
   about the self-signed certificate (see [HTTPS](#https)). Log in. Status
   then asks for a name for the device and a new page password (8
   characters or more; `admin` cannot stay), in one form. The name is
   offered already filled in (`usb-bridge`, or `usb-bridge-2` when another
   device on the network has that), and is refused while another device on
   the network uses it. Pairing is refused until both are done. Then pair
   (Pairing tab):
   * **This device connects to the node** (works whenever the node is
     reachable from the ESP): run `usbbridge pair-code` on the node, enter
     the node's address and the code on the page.
   * **The node connects to this device**: press "Show a pairing code" and
     run the command shown (`usbbridge pair ESP-ADDRESS CODE`) on the node.
5. On the node: `usbbridge remote NAME`, `usbbridge attach NAME KEY`.
6. Repeat 4 for more nodes, up to 4. Each USB device is used by one node at
   a time: another node that asks for it gets "in use by NAME" and waits.
   Under Status, "Who may use it" limits a device to chosen nodes (others
   do not see it); the default is every paired node.

If the stored network cannot be joined within 30 seconds after a start, the
setup network comes up as well, and the same happens when the device has
had no network at all (no Wi-Fi and no cable) for 2 minutes while running.
It goes again once the device is on a network and nobody uses the setup
network. The setup network always uses its WPA2 password; the only way to
an open setup network is the button (below).

Wi-Fi keeps trying for as long as it is not on its network, also while the
setup network is up (every 30 seconds while someone is joined to it). A
join where the access point never hands out an address (DHCP) counts as
failed after 20 seconds: the log says which access point and channel, the
device leaves it, and the next join takes the strongest other access point
of the same network, avoiding up to four that gave no address for 10
minutes (or using them still when nothing else is heard). The Wi-Fi pill
says "no address, retrying"; `GetOverview` has `wifi.noAddress`,
`noAddressCount`, `failedJoins`, `bssid` and `lastChannel`.

An access point can also give an address and then pass nothing (seen on a
home network after a roam). Once it has an address the station checks its
router every 30 seconds: three pings, and if none answer, whether the
router's ARP entry is still resolved (a router that ignores ping still
counts as reachable). After 2 minutes without either, the log says so, the
device leaves that access point and avoids it as above. The test option
`UB_WIFI_TEST_GW_DEAD_ROUNDS` counts the first checks as unanswered.

To start again from the setup network with the default page password (for
example a moved board or a forgotten password), hold BOOT for 10 seconds.
On the ESP32-P4 board: press RST, release it, then immediately press and
hold BOOT for 10 s, then release. If BOOT is held through reset by mistake,
press RST again. The setup network `usb-bridge-XXXXXX` is then open (no
password) for 10 minutes and the page password is `admin`.

Presets still work for scripted installs: values in NVS namespace `ubcfg`
(`wifi_ssid`, `wifi_pass`, `name`, and `pair_addr` with `pair_code` for a
first pairing; the code is erased after one try) or in menuconfig.

## The web page

Under the name, a row of pills shows only what applies to the board, each
with a dot and words: Wired (connected with its address, disconnected, not
present, or off), Wi-Fi (connected, connecting, standby while the cable is
in use, disconnected after failed joins, not set up, or off), the setup
network while it is up (open in red), and the paired nodes (ready, in use,
or the worst problem with a count of the others, such as "Cannot reach
lab940 +1").

A save that restarts the device (network, Wi-Fi, name, USB speed, firmware,
Restart) covers the page with "Restarting", asks the device every 2 seconds
until it answers (any answer after it went away), then reloads the page.
After 30 seconds without an answer it adds that the browser may need to
accept the certificate again, with a Reload button. When the device comes back on
another network or address, the overlay says so and points to its mDNS name
or the router; after 90 seconds without an answer it lists what to try. A
new web certificate reloads only the page, not the device.

The USB devices card is a tree: each hub (the board's own first) with what
is plugged into it, drawn with connector lines and folded away with its
arrow. Each row has an icon for its kind (hub, storage, radio or Zigbee,
Bluetooth, keyboard or mouse, network, audio, display), a plain name
(known devices by what they are, such as "Bluetooth adapter (CSR)",
otherwise the device's own name) and a chip: free, in use by a node, not
shared (a USB-C billboard), unavailable, or for a hub port "not set up".
Tap a row for the detail: bus id, vendor and product id, class, speed,
the device's own name, who may use it and how it is shared, with the
"Who may use it" and "USB/IP or serial" controls; on a hub its power
switching. Devices seen before and unplugged now are listed below the
tree. Without hub information (the ESP32-S3, or Full and High speed on
the ESP32-P4) the devices are listed without the hubs.

The page has tabs (the URL hash keeps the tab across refresh and back):
**Status** (readable without logging in: name, address, Wi-Fi network and
signal, firmware and slot, key and certificate, the setup network, the
USB devices card, the paired nodes with their
keys and connection state; logged in also Forget and "Who may use it"),
**Pairing** (the paired nodes, and pairing from either side), **Settings** (rename,
Wi-Fi, the setup network and its password, test devices, page password) and
**Firmware** (update, restart). Logged out there are Status and **Log in**;
during button setup mode Status says to log in to pair (a pairing code is
only ever shown after a login). The header button cycles the theme (Auto follows the
system, Light, Dark); the choice is kept per browser.

The API follows the Go node's web page (`internal/ui/web.go`): `POST
api/<Method>`, arguments as a JSON array, header `X-Requested-With:
usbbridge`, answer `{"result":...}` or `{"error":"..."}`. `GetOverview`
and `GetLocal` return the Go shapes (the ESP's extras are under `esp`);
`PairCode`, `Pair(addr, code, reverse)` and `Unpair(name)` keep their names.
ESP only: `Setup(ssid, wifiPassword, pagePassword, name)`, `Login`,
`Logout`, `SetPassword(old, new)` (new `admin` goes back to the default),
`SetName`, `SetWifi(ssid, password)`, `ScanWifi`, `SetupMode`, `Reboot`,
`SetNetwork(mode, module, pins)` (restarts), `SetMqtt(on, uri, user,
password)`, `SetTestDevice(count)`,
`TestPlug(n, present)`, `SetAccess(key, all,
names)` and `SetSerial(key, on, line)` (both refused while the password is
`admin`), `ForgetDevices([keys])` and `ForgetUnplugged()` (forget devices
that are not plugged in, the listed ones or all of them, with their
settings, stored once; listed keys plugged in now are skipped; the result is
`{"forgot": n, "skipped": n}`), `RetryUsbPort(hubBusid, port)` (P4: switch a
port that was switched off after a limit on again, or switch one whose
device did not answer off and on), `SetWebCert(cert, key)`,
`ClearWebCert`, and `POST api/ota` with
the raw image. All but `GetOverview`, `GetLocal`, `Login` and `Logout` need
a login, `PairCode` included. A pairing code is only ever shown behind a
login: `GetOverview` gives `esp.pairCode` to a logged in user only, on every
network and in every mode, button setup mode included. `GetOverview` tells
a logged in user `esp.defaultPassword` and `esp.setupPassword`; everyone gets `esp.https`, `esp.certSHA256`, `esp.testDevices` and the
internal heap figures.

## Security

Page password. It is `admin` until changed; a changed one is stored as
PBKDF2-HMAC-SHA256 (10000 rounds, random salt), and "no hash stored" means
the default. A login gives an HttpOnly, SameSite=Strict cookie (Secure over
HTTPS; 24 hours idle, and at most 24 hours from the login); 5 wrong
passwords block logins for a minute. A login lasts across a restart: only
the SHA-256 of each session token is kept in NVS, never the token itself.
Logging out, changing the password and the 10 second BOOT hold end the
sessions. While
the password is `admin`, the page refuses to pair (from either side: `Pair` and
`PairCode`) with "change the page password from admin first", and shows a
banner. Pairings made before keep working, so a device that was paired
under the default password goes on sharing. A pairing code is never shown
without a login, on any network or in any mode. During button setup mode
the Status page tells anyone not logged in "Log in with the page password
to pair. A new board uses admin.", the same words whatever the password is,
so it says nothing about the password's state. Someone at the device who logs in that way can pair with the default
password during button setup mode. The `pair_addr`/`pair_code` presets
written with the firmware pair with the default password too. Changing who may use a device
(`SetAccess`) is refused with the default password too.

### HTTPS

The page is served over HTTPS on port 443 with a self-signed certificate
signed by the node's own P-256 key (the key the paired nodes pin), so there
is no second key to store. It is made once, when the device first has an
address on the network, and kept in NVS: restarts, address changes and
firmware updates keep the same certificate and fingerprint, so a browser
that accepted it once does not warn again. Only a new device name or
erased NVS makes a new one. The certificate names the device (`NAME` and
its mDNS host name, `NAME.local`) and the addresses known when it
was made (on the home network, and `192.168.4.1` on the setup network) and
is valid for server use only. Browsers warn once, because no authority
signed it; the Status tab shows the certificate's SHA-256 so it can be
compared with what the browser shows.

Your own certificate stops the warning: Settings, Web page certificate,
paste a certificate for the device's name or address from an authority your
computers trust (for example your own internal CA), the device's
certificate first and then the chain, and its key, both PEM, the key without
a password (API: `SetWebCert(certPEM, keyPEM)`, and `ClearWebCert()` to go
back). They are checked before they are stored (both parse, the key belongs
to the certificate, and it is in date when the clock is set; the device
sets it by SNTP from `pool.ntp.org`), then HTTPS restarts with them within
a second, without a reboot. They live in NVS (`web_cert`, `web_key`). If a
stored certificate ever fails to load, the page uses the self-signed one
and Settings says why. The page shows which certificate is in use, who
issued it and until when. The same choice exists on the headless web page
of the other nodes (`--web-cert`, `--web-key`).

Plain HTTP on port 80 stays for two jobs only:

* On the home network it answers every request with a redirect to
  `https://` (and refuses API calls, which carry passwords).
* On the setup network it serves the page itself. Phones check for a
  captive portal over plain HTTP and their sign-in windows do not accept a
  self-signed certificate, so HTTPS there would break first setup. That
  network has its own WPA2 password and only reaches the device.

If HTTPS cannot start (for example out of memory), port 80 serves the page
everywhere and the page shows a banner, so the device can still be updated.

### The setup network password

The setup network uses WPA2 with a password derived from the node key
(HMAC-SHA256, shown as `xxxx-xxxx-xxxx`). It stays the same across restarts
and updates and is different on every device. To find it:

* **Serial console**: it is printed each time the setup network starts
  (115200 baud on the UART port, for example `idf.py monitor`), in the line
  `setup network usb-bridge-XXXXXX on, password ...`.
* **The page**: Settings, Setup network, Show (logged in).
* **Without either**: hold BOOT for 10 seconds. The page password goes back
  to `admin` and the setup network opens without a password for 10
  minutes, then needs its password again. On the ESP32-P4 board: press RST,
  release it, then immediately press and hold BOOT for 10 s, then release.
  If BOOT is held through reset by mistake, press RST again.

A new board is flashed over its serial port, so the console is at hand for
first setup.

## Finding the board (mDNS)

The board answers as `NAME.local`, its name with any `.` or `_` made a
`-`, and advertises two services: `_usb-bridge._tcp` on port 3241 (its
listener; TXT `name`, `fp` the key fingerprint, `role=share`, `ver`,
`web=https`) and `_https._tcp` on 443 (its page). So `https://NAME.local/`
opens the page from a phone or PC that resolves `.local` names, and
`usbbridge discover` on a node lists the board with the address to pair
with. The certificate names this host name too.

A new board is called `usb-bridge`, so the first one is at
`https://usb-bridge.local/` without knowing anything about it. If another
device on the network already answers to that name, the board answers as
`usb-bridge-2.local` instead (then `-3`, and so on: mDNS asks before it
takes a name). The first login asks for a name of the board's own (see
[Setting up a board](#setting-up-a-board)), offered filled in with the name
it answers to now. Saving looks for usb-bridge boards and for that host
name on the network (about 3 seconds) and refuses a name another device
has, with a free one to use instead; the board then restarts under the
new name. Renaming later (Settings, Device name, or `SetName(name)`) does
the same check. API: `FirstSetup(name, newPassword)`; GetOverview gives
`esp.mdnsNow` (the name answered to now) and, logged in,
`esp.nameChosen`. Checking only covers devices that are on when the name
is saved; one that comes later with the same name is answered with `-2`
by whichever starts second.

A name starts and ends with a letter or digit (the host name may not end
in `-`). `FirstSetup` sets the page password only while it is still
`admin`; after that the password is changed under Settings, which asks for
the current one.

Boards set up before this (the page password changed when they first
start this firmware) keep the mDNS name they had, `usb-bridge-xxxxxx.local`
(last six hex digits of the MAC), even if they have a name of their own,
so peers and bookmarks still find them; one that never had a name keeps
`esp-xxxxxx` as well. Renaming moves the host name to the new name.

## Light and button

| Light | Meaning |
|---|---|
| blue, blinking | setup network on |
| amber, blinking | joining Wi-Fi, or reaching a paired node |
| white, slow blink | on the network, not paired |
| green | paired, ready |
| cyan | a paired node has a device attached |
| red, fast blink | cannot reach a paired node, or no USB backend |

Hold BOOT for 3 seconds (light turns blue): setup mode for 10 minutes, the
setup network plus a fresh pairing code that the page shows only after a
login (the Status page says to log in to pair). Hold for
10 seconds (light turns white): the page password also goes back to the
default, `admin`, the setup network is open (no password) for those 10
minutes, and from the next start the network is Wi-Fi with no Ethernet
module. Pins: `CONFIG_UB_LED_GPIO` (48; 38 on DevKitC-1
v1.1; none on the ESP32-P4 board), `CONFIG_UB_BUTTON_GPIO` (0; 35 on the
ESP32-P4 board, where it is a button in the first 3 seconds after a start
and whenever the built in Ethernet is off: see the ESP32-P4 section).

## Firmware update

Upload `build/usbbridge-esp32.bin` on the page (or `curl` it to `api/ota`
with a login cookie). It goes into the other slot and the device restarts
into it. The new image is on probation: it confirms itself once it has been
on the network for 15 seconds and its page has answered an API call (the
page keeps asking after an upload, so the way to the next update is proven
to work); or, on its own health, after a minute with the USB stack up and
a network address (cable or Wi-Fi) held for 30 seconds; or after 60
seconds when no network is set. A crash, or 5 minutes without any of
these, makes the device go back to the previous image. The health rule is
there for the P4, whose cable link sometimes came up and dropped again
1 second after a restart: the board then carried on over Wi-Fi, but the
page was never asked there and a good build was rolled back. With `curl`,
call `api/GetOverview` once after the restart. Rollback needs the bootloader built with
`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` (in `sdkconfig.defaults`), so a
board flashed before that needs one serial flash of the bootloader.

## Testing on Linux

```
cmake -S host -B build-host -G Ninja -DIDF_PATH=$IDF_PATH
cmake --build build-host
ctest --test-dir build-host
```

mbedTLS comes from the ESP-IDF tree, so it is the same version as on the
board. The tests compare against bytes and strings produced by the Go
packages themselves (`host/tests/go_vectors.txt`).

Against a real Go node (as root for the attach):

```
usbbridge --dir /tmp/home daemon --name home --listen :3251 &
usbbridge --dir /tmp/home pair-code
build-host/ubnode_host --dir /tmp/esp --name espfake pair 127.0.0.1:3251 CODE
build-host/ubnode_host --dir /tmp/esp --name espfake run &
usbbridge --dir /tmp/home remote espfake
usbbridge --dir /tmp/home attach espfake 1209:0001:FAKE0001   # appears as /dev/ttyACM0
sudo python3 host/tools/loopback_test.py /dev/ttyACM0
```

`kill -USR1` on `ubnode_host run` unplugs or plugs the fake device, to test
the session ending and the peer attaching again.

The other direction (the Go node pairs with a code the C node issued, then
dials it):

```
build-host/ubnode_host --dir /tmp/espin --name espin run --listen 3299 --code &   # prints a code
usbbridge --dir /tmp/home pair 127.0.0.1:3299 CODE
usbbridge --dir /tmp/home attach espin 1209:0001:FAKE0001
```

## Throughput

The figures below are development measurements on the ESP32-S3 with the test
devices, over Wi-Fi. The S3 build moves about 36 to 48 KiB/s in USB/IP mode
and about 91 to 103 KiB/s in serial mode. On the ESP32-P4 a USB 2 thumb drive
at 480M read at about 2.2 MB/s over USB/IP (Ethernet).

`host/tools/loopback_test.py` measures two things: `bulk` writes 4 KiB and
waits for the echo before the next block (bound by round trips), `stream`
writes and reads at once (bound by how much the host driver keeps in
flight). Linux `cdc_acm` keeps 16 bulk IN URBs of 128 bytes queued for a
full speed device, so a serial stick moves at most about 2 KiB per network
round trip, whatever the firmware does.

On the S3 test board (DevKitC clone, PCB antenna, RSSI -70 to -74 dBm, ping
times 1 to 100 ms, 20 to 30 ms on average) with the fake device:

| | bulk | stream |
|---|---|---|
| first hardware test | 20 to 23 KiB/s | (fake device dropped data) |
| replies batched, larger windows | 42 to 50 KiB/s | 57 to 67 KiB/s |
| same, 3 m from the access point, -49 to -50 dBm | 45 to 48 KiB/s | 43 to 45 KiB/s |

What changed: the session answers a burst of commands with one write (one
TLS record, one or two TCP segments) instead of a record per URB; it reads
everything already received before answering; lwIP windows are 32 KiB (were
5.7 KiB), the Wi-Fi block ack windows are larger, and Wi-Fi and lwIP buffers
may use PSRAM. Wi-Fi power save is off (set again after every join; the
page reports it as `esp.wifi.powerSave`).

A 20 dB better signal gave no more speed: the limit is the round trip
time, not the signal. At -50 dBm the ping times from a wired machine were
2.6 ms (10th percentile), 11 ms (median) and 36 ms (90th percentile),
against 0.8 ms to the router; another ESP32-S3 on the same Wi-Fi (an
ESPHome device) showed the same spread, so it comes from the Wi-Fi network,
not the firmware. With about 2 KiB in flight per round trip, a serial stick
gets 40 to 50 KiB/s. A Zigbee or Z-Wave stick at 115200 baud needs about 12
KiB/s, so that is plenty (the same code on Linux over a wired link moves
about 1.4 MB/s).

USB mass storage sends much larger transfers than `cdc_acm`'s 2 KiB (up to
120 KiB or more per command), so a thumb drive should do better per round
trip than these serial figures; on the S3 it is still capped by full speed
USB and Wi-Fi, and has not been measured there. On the P4 a thumb drive was
measured: about 2.2 MB/s at 480M (see the P4 section).
