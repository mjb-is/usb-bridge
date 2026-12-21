# Changelog

All notable changes are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/) from 1.0.

## [Unreleased]

## [0.4.3] - 2026-12-21

### Fixed
- ESP32-S3 and P4 boards: attaching a USB serial adapter in serial mode from
  another computer (`attach ... --serial`) restarted the board every time
  (assert in spi_flash, "esp_task_stack_is_sane_cache_disabled"). The board
  stored the new serial mode on a request thread whose stack is in PSRAM,
  and writing flash turns PSRAM off. The setting is now stored by the main
  loop a moment later; switching on the board page stores it at once, as
  before.
- ESP32 boards on Wi-Fi: a board that joined an access point which gave it
  an address but then passed no traffic stayed cut off until restarted
  (seen on a home network after a roam). The board now checks its router
  every 30 seconds (ping, and the router's ARP entry, so a router that
  ignores ping is fine); after 2 minutes without an answer it leaves that
  access point and joins another of the same network, avoiding the bad one
  for 10 minutes, as it already did for one that gives no address.
- Linux and macOS: with sharing off (`daemon --no-share`), status and the
  log told you to open Windows Settings. They now say to start the daemon
  without `--no-share`.

## [0.4.2] - 2026-12-18

### Added
- ESP32 board page: devices under "Not plugged in" can be forgotten: Forget
  on each row, or tick several (or Select all) and one Forget for them, with
  one question naming them. Their settings go too (who may use them, USB/IP
  or serial, their names, a twin's too), so one plugged in again shows as a
  new device. Devices plugged in now are never forgotten. API: ForgetDevices
  (a list, stored once) and ForgetUnplugged.
- ESP32 board page and desktop app: paired nodes (Peers in the app) have
  tick boxes and Select all, to forget or unpair several with one question;
  each keeps its own button too.
- ESP32-P4: Retry on a port whose device did not answer during setup. It
  switches the port off and on again and sets the device up from the start,
  so it no longer has to be unplugged and plugged in again. On a hub that
  switches all its ports together the power may not really go off.
- ESP32 board page: the pairing code box shows the code and the board's
  address as two fields to copy, for the "Pair with a machine" dialog on the
  other computer, with the command line below them. The code is smaller.

### Fixed
- ESP32 board page: after a rename, a page opened by the board's .local name
  now goes to the new name by itself. It reloaded at the old name, which
  kept working only while the browser remembered it.
- ESP32 board page: on a board using its Ethernet cable, the pairing address
  and command gave the address the page was opened by instead of the cable's.

## [0.4.1] - 2026-12-17

### Fixed
- ESP32 boards (S3 and P4) could restart with a crash ("crash" as the reset
  reason) on the first request after a start from power on, when a device
  with a saved name was plugged in. Reading the saved device names ran past
  the end of their buffer and damaged the board's memory, depending on what
  was left in RAM, so it came and went. Found on an ESP32-S3 with a 433 MHz
  receiver stick: 0.4.0 crashed on 5 of 5 such starts, 0.4.1 on none of 4.

## [0.4.0] - 2026-12-15

ESP32 boards need the 0.4.0 firmware for the board side of these changes
(the attach mode choice and "only shares"). Older nodes and boards keep
working with 0.4.0, without the new choices.

### Added
- The computer that uses a USB serial adapter now chooses how: plugged in
  there over USB/IP, or as a network serial port. Attach asks in the desktop
  app, the web page and the tray menu; `attach PEER DEVICE --serial` or
  `--usbip` on the command line; `m` in the terminal UI. The sharing machine
  or ESP32 board switches over by itself, unless another node is using the
  device. The choice is kept: if the sharing side changes the mode later, the
  next attach changes it back. Both machines need this version; with an older
  one the device is used as it is offered, as before.
- Pairing one way or both ways is now a clear choice when pairing. One way
  (the default): this machine may use the other one's devices. Both ways: the
  other one may also use the devices shared here. `pair ... --both-ways`, and
  `both-ways PEER on|off` for an existing peer. It works through reverse
  connect, so `--reverse` does the same.
- An ESP32 board now tells the computers it is paired with that it only
  shares its own devices and can never use theirs. They remember it: both ways
  is not offered for a board, the board is given no access to the computer's
  own devices, and it is shown the right way round while it is offline. Boards
  that are already paired need the new firmware but not pairing again.
- A tray icon for Windows and Linux (`usbbridge-tray`): paired machines and
  their devices, attach and detach, machines on the network that are not
  paired yet, and the desktop app. The Windows installer includes it and
  starts it at login, with no prompt (`TRAY=0` or its menu turns that off; the
  choice is kept on updates). For Linux it is a separate download, tried on
  Linux Mint 21.3 (Cinnamon) and Raspberry Pi OS (Debian 13, labwc, Pi 5):
  right click for the menu, left click opens the desktop app.
- Control API: `POST /both-ways`, `mode` in `POST /attach`, `modes` in
  `/remote`, `uses` in the links of `/status`.
- `test/lab/mode-live.sh`: both features end to end, with two Go nodes and
  the ESP32 node code on one Linux machine.

### Changed
- The Reverse button and tick box in the desktop app, web page and terminal
  UI are now "Both ways". Off also withdraws the trust and ends what the peer
  is using, where Reverse off left both.
- The Peers view shows "Both ways" for a computer that paired with this one
  both ways. Before, it was drawn one way, like an ESP32 board.
- The desktop app opens once: starting it again (from the tray, the Start
  menu or a shortcut) brings the open window to the front, and the tray's
  "Pair with ..." opens the pairing dialog in it. Before, each start opened
  another window.

### Fixed
- Windows: a serial adapter can be attached as a serial port without
  usbip-win2. It was refused, though only USB/IP needs that driver.
- `usbbridge remote` and the terminal UI said "free" for a device attached
  here as a serial port while no program had the port open. They now say "in
  use (by you)".
- ESP32 page: a browser that connected and then went silent kept everybody
  else waiting for up to 20 seconds; now 10. On the setup network an upload
  that was cut off could stop the page until a restart.
- Tray icon on Raspberry Pi OS (and other panels that use libdbusmenu-gtk,
  such as XFCE): the submenu of each device stayed empty until the panel was
  restarted. The tray now answers the panel's requests in order (a one line
  change to its copy of godbus, see `tray/third_party/README.md`).
- Desktop app and web page: the pairing dialog ran off the top and bottom of
  a small window (1280 by 800 with several machines on the network), with no
  way to reach the Pair button. It now scrolls. Its list of machines on the
  network no longer shows this computer itself or machines already paired.

## [0.3.4] - 2026-12-14

### Fixed
- ESP32-S3: after a hub was unplugged, nothing plugged straight into the
  board was seen until a restart (new in 0.3.3). The board kept the old hub
  open, and the ESP-IDF USB host library (esp-usb 1.6.1) does not tell its
  users that a hub has gone. The board now asks each hub for its descriptor
  every 2 seconds and lets go of one that does not answer. A device plugged
  in afterwards is seen within about 2 seconds.
- ESP32-S3 (and the P4 at USB speed Full or High): a device plugged into a
  hub that was already running could be missed until the next restart. The
  library resets the port the moment a device connects, without the 100 ms
  settle time USB asks for, and tries only once. The board now resets such a
  port again about 2 seconds later, at most 3 times per plug in, without
  touching the hub's other ports. Seen with a CSR Bluetooth adapter: 0 of 8
  hot plugs before, 3 of 3 after. The P4 in Mixed (the default) uses another
  USB driver and is unchanged.

### Changed
- ESP32-S3: hub ports get the same delays as on the P4 (500 ms after power
  on, 100 ms after a reset) before the first request.

## [0.3.3] - 2026-12-12

### Fixed
- ESP32-S3 (and the P4 at USB speed Full or High): every device behind a
  hub had the bus id 1-1, so devices on a hub could not be told apart and
  attaching by bus id could pick the wrong one. The ESP-IDF USB host
  library (esp-usb 1.6.1) does not record which hub a device is on
  (Espressif's TODO IDF-10023), only the port number on it. The board now
  asks the hubs which port each new device is on and lists a device once
  its bus id is known: for example 1-1.2, 1-1.3 and 1-1.4 on a 4 port hub.
  Tested on an S3 with a hub holding a headset base, a Bluetooth adapter and
  a USB stick, each attached by its bus id. The P4 in Mixed (the default)
  already named them correctly and is unchanged.

## [0.3.2] - 2026-12-12

### Fixed
- ESP32 board page: the firmware Update button did nothing, and the Save
  button on the "Name this device" card ran the firmware upload instead
  ("Choose the firmware file first"). The two cards shared element ids; the
  name card now has its own. Firmware updates from the page work again.
- ESP32 board page: a named board showed the "Name this device" card on every
  login, and the S3 showed the P4 only "USB speed" card. Cards with a rule of
  their own now stay hidden when the rule says so.

## [0.3.1] - 2026-12-12

### Added
- Quick resends to ESP32 boards on the Linux node: when it attaches a device
  from a peer on a private IPv4 address, the node shortens TCP's minimum
  retransmit timeout for that connection to 60 ms (the kernel's is 200 ms;
  60 ms stays above the board firmware's 50 ms delayed ACK timer, so a board
  that is only slow to ACK is not resent to), so
  a frame the board drops at the end of a burst is resent at once instead of
  being heard as a gap in USB audio. It uses the socket option
  `TCP_RTO_MIN_US` on kernel 6.15 and later; on older kernels (Debian 13 has
  6.12) it adds a /32 host route with the `rto_min` metric for the peer's
  address while the device is attached, copying the existing interface and
  gateway. The routes are marked with routing protocol 201 and recorded in
  `rto-routes.json`, and only those are ever deleted: at the end of the last
  session, when the daemon stops, at the next start after a crash, and by
  `usbbridge rto-cleanup`, which the package removal scripts and
  `install.sh uninstall` run. A /32 route that already exists is left alone,
  and without root the node logs one line and skips the route. Set the value
  with `rto_min_ms` in `config.json` or `daemon --rto-min MS|off|default`.
  Pure Go (rtnetlink through golang.org/x/sys), so the Linux build stays
  static. Windows has no per connection setting, see docs/windows-tcp-rto.md.
- Desktop app for Linux arm64 (Raspberry Pi 4 and 5 with a 64 bit desktop):
  release asset `usbbridge-gui-VERSION-linux-arm64`, built natively on an
  arm64 runner because the app needs cgo (GTK 3 and WebKitGTK 4.1). Tested on a
  Raspberry Pi 5 with Debian 13. Like the x86-64 app it is a separate
  download, not part of the packages.
- Serial mode on the Linux, Raspberry Pi and Windows nodes: `usbbridge share
  KEY --serial` shares a USB serial adapter (CDC ACM, CP210x, CH34x, FTDI) as
  a network serial port instead of over USB/IP, with the same protocol as the
  ESP32 serial bridge mode, so a node that attaches an ESP32 serial device
  attaches this one the same way (`tcp://`, `socket://`, `rfc2217://` on
  127.0.0.1:7000). The node opens the tty (Linux) or COM port (Windows,
  found through the registry) itself and serves RFC 2217: baud rate, format,
  DTR, RTS, break and the modem lines. One program at a time: the same node
  taking over, another node refused. USB/IP stays the default; `--usbip`
  switches back, and a device in serial mode is not bound to usbip-host or
  usbipd-win. The mode shows in `status`, `local` and `remote`, and can be
  chosen in the desktop app, the web page and the Home Assistant app (a
  Serial port option in the share dialog, Change on a shared device) and in
  the TUI (`m`). Pure Go (golang.org/x/sys only), so the Linux build stays
  static. Windows is built and unit tested, not yet tested on a Windows
  machine.
- `test/lab/serial-live.sh`: serial mode end to end with a g_serial gadget
  and pyserial.
- ESP32-P4, USB speed Mixed: isochronous transfers, so USB audio devices
  work. SET_INTERFACE now reaches the device and opens and closes the
  alternate setting's endpoints; each packet of an isochronous URB is
  reported with its own length and status, a packet that missed its frame as
  -EXDEV. Limits: 4 isochronous endpoints on the board, 24 URBs per endpoint,
  512 KB queued (PSRAM), no high bandwidth or sub millisecond high speed
  endpoints, and a stream starts only with 56 KB of internal RAM free; a
  refusal is logged and the using machine sees a stall. A packet that never
  ends is dropped after 50 ms so the stream goes on. Tested with a Poly Savi
  8200 headset base (playback, capture, both, 40 stream starts, detach mid
  stream); gaps under network resends and heavy traffic on other devices,
  see the firmware README. The ESP32-S3 and the P4 at Full or High speed
  still refuse isochronous transfers, now with a log line.
- ESP32-P4: while USB audio streams, bulk transfers (a drive next to it) are
  limited by a control loop (halve on late audio packets or a dropped network
  send, plus 5% each 100 ms when clean, at least 64 KB/s), so the audio stays
  on time; without audio bulk runs at full speed. `CONFIG_UB_USB_BULK_THROTTLE`
  turns it off. Measured: 30 minutes of playback next to a drive being read,
  0.6% slow and no stop (the drive got about 90 KB/s meanwhile); before, 10 to
  15% slow and stopped after a few minutes.
- ESP32 firmware: test only `CONFIG_UB_NET_DIAG` logs the Ethernet DMA's
  missed frame counters, lwIP's drop counters (with LWIP_STATS), the waiting
  sends and, with FreeRTOS run time stats, the CPU per task every 10 s.

### Changed
- ESP32 firmware: a new board is called `usb-bridge` and answers as
  `usb-bridge.local` (before: `esp-xxxxxx` and `usb-bridge-xxxxxx.local`, with
  digits from the MAC that nobody could know). If another device on the
  network has that name, mDNS answers as `usb-bridge-2.local` (then `-3`, and
  so on). The first login asks for a name of the board's own together with
  the new page password (`FirstSetup`); pairing is refused until both are
  done. Saving a name (also Settings, Device name, `SetName`) looks for
  usb-bridge boards and the host name on the network first and refuses one
  another device has, offering a free one. The mDNS host name follows the
  name. Boards set up before keep `usb-bridge-xxxxxx.local` (and
  `esp-xxxxxx` if they never had a name) until renamed.
- ESP32 firmware: while isochronous URBs (audio) are pending on a session, its
  replies go out at most every 3 ms, several to a TLS record: the audio
  session's CPU fell from 86% to about 65% of a core on the P4.
- ESP32-P4: a hub port whose device was not set up for lack of room (too many
  devices or hubs, or a too long configuration descriptor) is switched on
  again by itself every 5 minutes (`CONFIG_UB_USB_AUTO_RETRY_S`, 300 s), so
  the device is set up once room has come free, and a device unplugged from a
  port without power is noticed. Retry on the page still switches it on at
  once. Tested with the hub limit at 6 and the retry at 60 s: the 7th hub's
  port was refused, switched off and on every 60 s, and refused again while
  the limit held.
- ESP32 firmware: a new serial mode session is refused, with the reason "the board
  is short of memory: too many devices in use at once", when less than 48 KB
  of internal RAM is free, as USB/IP sessions already were. Tested with the
  limit raised to 200 KB: a USB/IP import and a serial connection were both
  refused with that reason.

### Fixed
- ESP32 boards: needless resends from the using machine on quiet sessions.
  lwIP sends a delayed ACK from its TCP timer, which ran every 250 ms, later
  than Linux's resend timeout (200 ms, or the node's 20 ms): a storage
  read held back while audio streams was resent and its window shrunk. The
  timer now runs every 50 ms. With the Savi 8200 streaming next to a drive
  read on the P4: resends on the board's connections 5 in 5 minutes before,
  none after; with a 20 ms minimum, 85 in 2 minutes before, 1 after (none
  with the node's new 60 ms default). lwIP counts its zero window probes in
  timer ticks, so a board now gives up on a peer that keeps its receive
  window closed after about 90 s instead of about 7.5 minutes; resend timing
  itself is unchanged.
- ESP32-P4: storage traffic made USB audio miss packets, because the network
  tasks (above TinyUSB's in priority) ran on TinyUSB's core. lwIP's task and
  the Ethernet interrupt and receive task now run on the other core, and a
  full transmit ring is waited out in short spins before whole ticks. Audio
  packets missed next to a drive read: 0.5% before, 0.27% after (0.08% with
  audio alone).
- ESP32 firmware (ESP-IDF backend, the S3): a crash in the network stack
  (assert in `prvNotifyQueueSetContainer`, from lwIP closing a connection)
  after a few sessions with a device that had stopped answering. A session's
  end reported every request still out, including ones an earlier session
  had already given up on, whose memory had been freed and reused since (here
  by the next session's network semaphore). Requests from earlier sessions
  are now left alone, and a session's end no longer waits 3 s for them.
- ESP32 firmware (ESP-IDF backend): a USB stick detached while the using
  machine still had a command out (a read under way, or the regular "is a
  disk in" check) stayed in that command, and the next session's first
  command never got through: no disk until it was unplugged. The using
  machine's port reset never reaches the board, so when a session ends with
  a storage command cut short the board now does the Bulk-Only Reset
  Recovery (storage reset, both bulk halts cleared, the old read's leftover
  data read and dropped) while the interface is still claimed; if that
  fails, or a session ends with requests never answered, it switches its
  USB port off and on (a real bus reset), as it also does when a
  device does not answer at all at the start of a session (the session then
  goes on with the fresh device). Only while no other device is in use, at
  most 3 times in a row. A command counts as cut short from its Bulk-Only
  command block until its status has been read, so a detach between a
  command's stages is caught too. Each session's start and end are logged in
  one line each. Tested on the S3 with an Alcor stick: 6 of 6 rounds, and 4
  of 4 whole reads after a read cut short on purpose (before: no disk from
  the third round on, and two crashes).
- ESP32 firmware (ESP-IDF backend): data toggles set back at the start of a
  session and when a stall is cleared, with esp-usb 1.6.1's
  `usb_host_endpoint_reset_data_toggle` (ESP-IDF 5.5 could not), so the
  first transfer after an earlier session or a cleared stall is not lost.
- ESP32-P4: Ethernet frames (ACKs, ping replies) were lost when the transmit
  ring (10 buffers of 512 bytes, 3 full frames) was full, as it often was with
  a USB audio stream's many small replies; the peer then waited 200 ms to
  resend, a gap in the sound. Now 20 buffers, and a send waits up to 10 ms
  for room. With a stream and a 500 per second ping flood: no resend, no ping
  lost (before: about 30 resends a minute).
- ESP32-P4: a good firmware update could roll back when the cable link
  dropped right after the restart (it came up and fell 1 s later) while
  Wi-Fi carried on: the new image confirms itself also on its own health
  (after a minute, USB up and a network address for 30 s), goes back only
  after 5 minutes without that, and the PHY is reset again every minute while
  there is no link. The log now shows the PHY's registers when the link
  drops.
- ESP32 firmware: an isochronous URB for an endpoint not in the current
  alternate setting left its packet descriptors unread and the USB/IP stream
  out of step; they are read and the URB fails with -EPIPE.
- ESP32-P4 (Mixed): a device could be attached only once per restart of the
  board. The using machine's SET_CONFIGURATION was answered on the board and
  never reached the device, so after a session the device's data toggles no
  longer matched and the first bulk transfer of the next session was lost; a
  USB storage device was then reset again and again. SET_CONFIGURATION to the
  active configuration now goes to the device, which sets every endpoint's
  toggle to DATA0, and the board does the same. Tested: a SATA bridge attached,
  read three times and detached, three rounds in a row, all reads identical.
- ESP32-P4: about one start in 25 crashed ("block must be free"), and a
  firmware update could roll back. A restart resets only the CPU; the Ethernet
  controller kept writing received frames into memory the new firmware had
  already given to its heap. The Ethernet controller is now reset before every
  restart and first thing at every start.

## [0.3.0] - 2026-12-08

### Added
- Docs: "Flashing a release" in the firmware README (the full image at
  0x0 with esptool or a browser flasher), the ESP32-P4 in the main README's
  tables, and the Add to Home Assistant button there too.
- ESP32 firmware for the ESP32-P4, on the Waveshare ESP32-P4-WIFI6-DEV-KIT
  (chip revision 3.x): the board's USB hub with three USB-A sockets, Wi-Fi
  from its ESP32-C6 (esp_hosted), and its own Ethernet port (IP101), chosen
  by default. One source tree for both chips (`sdkconfig.defaults` plus
  `sdkconfig.defaults.esp32s3` and `.esp32p4`). Release assets
  `usb-bridge-esp32p4-VERSION-full.bin` and `-ota.bin`; the ESP32-S3 assets
  keep their names.
- ESP32-P4: Settings, USB speed. In the ESP-IDF backend the port runs at full
  speed by default (Mixed, below, is the default for new boards), so
  full speed sticks behind the board's high speed hub work (ESP-IDF has no
  transaction translator); high speed is for a drive on its own.
- ESP32 firmware: menuconfig option to log the USB host library at debug
  level (`UB_USB_DEBUG_LOG`).
- ESP32-P4: USB speed "Mixed", the default for new boards: a TinyUSB based
  USB backend with split transactions, so a high speed hub carries high,
  full and low speed devices together. Full and High speed (ESP-IDF) stay
  as fallbacks.
- ESP32-P4: the Wi-Fi co-processor's (ESP32-C6) firmware version shows on
  the page and can be updated from it; esp_hosted 2.13.1 on both sides.
- ESP32-P4: BOOT works as a button for 3 seconds after a start, before the
  built in Ethernet takes its pin.

### Changed
- ESP32 firmware: the setup network also comes up after 2 minutes without
  any network while running (before: only in Wired mode). It always has its
  WPA2 password; only the 10 second BOOT hold opens it.
- ESP32 firmware: on Auto with the cable in use, Wi-Fi shows as "standby
  (cable in use)" (new `wifi.standby` in `GetOverview`) instead of
  "connecting", and the page's state badge follows the network in use.
- ESP32 firmware: the page header's single state badge is now a row of
  pills: Wired, Wi-Fi, the setup network and the paired nodes, each shown
  only when it applies (new `wifi.failedJoins` in `GetOverview`).
- ESP32 firmware page: a save that restarts the device shows a "Restarting"
  overlay, waits for the device and reloads the page; it says when the
  device comes back at another address and where to find it, and after 90
  seconds what to try. Questions use the page's own dialog instead of the
  browser's.
- ESP32 firmware: the self-signed web certificate is made once and kept in
  NVS, so restarts, address changes and firmware updates no longer change
  its fingerprint (before, every start made a new one and the browser
  warned again). Logins last across a restart (session token hashes in
  NVS).
- ESP32-P4 (Mixed): at first up to 6 hubs and 16 devices (raised to 10 hubs
  and 24 devices, see below), configuration
  descriptors up to 2 KB, 64 open endpoints; a USB-C dock on a hub works.
  The Status card shows the hubs as a tree with each port that is not set
  up and why (`usb.hubs` in `GetOverview`). A port that does not answer
  during setup is switched off and on before the whole USB stack is
  restarted, and only if other ports wait too. USB-C billboard devices are
  listed greyed out and never shared. Over-current on a hub port is logged.
- ESP32 firmware page: the USB devices card is a tree of hubs and devices
  with connector lines, an icon and a plain name per row, a status chip on
  the right, and the ids, sharing and controls behind a tap. It replaces
  the flat device list and the separate text tree; unplugged devices are
  listed below it. A device's own product name is shown unless it is
  missing or generic; devices with a stored share keep their name in NVS,
  so an unplugged one still shows it after a restart.
- ESP32 firmware: Ethernet logs each link with speed, duplex,
  autonegotiation, the switch's offer and how long it was down, counts
  drops (shown under Wired), and when there is no link for 20 s restarts
  autonegotiation, then resets the PHY once.
- ESP32 firmware page: each row of the USB tree shows its link speed
  (1.5M, 12M, 480M) as a small pill, hubs too, and a hub's detail shows
  what the hub reports for each port (`usb.hubs[].speed` and
  `portStatus`).
- ESP32-P4: the vendored TinyUSB is now upstream master e163495 with the
  maintainers' pull request 4608 (a device that cannot be set up no
  longer stops later enumerations), replacing our own fix, plus five
  small patches kept in `components/tinyusb/patches` (hub descriptor
  type, over-current callback, the reason an enumeration was given up,
  `tuh_enum_busy`, DWC2 pool counts). A port refused for too many
  devices or hubs, or a too long descriptor, shows that reason and is
  never power cycled. Its power is switched off (some devices reconnect
  by themselves after the port is disabled and would be set up and
  refused every 2.5 s); Retry on the page (`RetryUsbPort`) or a restart
  switches it on.
- ESP32-P4: up to 14 sessions at once (devices in use plus lists), was
  6, and one eventfd per session: a 6th device attached at the same time
  was refused with status 5 because the default eventfd pool holds 5.
- ESP32-P4 (Mixed): room for 24 devices and 10 hubs (hubs inside devices,
  such as the one in a Poly BT700 headset dongle, count too); at most 5
  hubs and 8 devices in use at once are advised (measured, see the
  firmware README). A session's reply buffer is kept in PSRAM, and a new
  device session is refused with a reason when internal RAM runs low.
  `usb.pools` in `GetOverview` counts the device table, DWC2 endpoints,
  host channels, hubs and devices, with the build's limits. Under the USB
  tree the page shows "X of 10 hubs in use" and "Y of 24 devices plugged
  in, Z in use", amber above the advised number, and notes a hub or
  device deeper than USB allows (more than 5 hubs in a chain), which is
  still set up.
- ESP32-P4 (Mixed): one device setup that never ends (it holds every
  other setup and every plug and unplug) restarts the USB stack after
  30 s, and the watchdog no longer switches off a port in the middle of
  its setup.
- ESP32 firmware page: an open page reloads itself when the device runs
  another firmware build (`esp.build`), so a tab left open over an update
  never shows the old page.
- Twin devices (0.3.0): two or more plugged in devices of the same model
  without a serial number (two CSR Bluetooth dongles) each get their own
  key, `vid:pid@busid`, on the ESP32 and on Linux and Windows nodes, so
  each can be attached, limited to some peers or put in serial mode on its
  own. A device alone of its model keeps `vid:pid`. When a twin is plugged
  in, the settings stored under `vid:pid` stay with the one that was there
  first (on the ESP32; on a computer a share by `vid:pid` covers every
  such device, as before), and they apply again under `vid:pid` once it is
  alone. Older nodes still attach a twin by bus id or by the plain
  `vid:pid` (which picks one of them), but do not understand the new key.
- ESP32 firmware: after a start from power on or a power dip, the log and
  the Status card ("Started") say a USB device may have drawn too much
  power.

### Fixed
- ESP32-P4 (Mixed): with many hubs, devices past the 11th or so waited,
  unlisted, until another device was unplugged: every hub, and every
  device whose setup failed, kept an entry in the backend's device table
  for good. Hubs take no entry now, and failed setups give theirs back.
  Device lists were also capped at 8 (a 9th device was set up but never
  listed): now 20, with up to 24 devices remembered while unplugged (8
  with their own settings), the lists in PSRAM, and the list reply up to
  16 KB.
- ESP32 firmware: Wi-Fi that joined an access point which never handed
  out an address stayed there for good (no disconnect, so no new join).
  After 20 seconds without an address it now leaves and joins another
  access point of the same network, avoiding the silent one for 10
  minutes. Found on a mesh node that answered no DHCP.
- ESP32-P4 (Mixed): a hub or device past TinyUSB's limits no longer stops
  every later device from being set up, and hubs that refuse a hub
  descriptor request without its type (the VIA hub in a USB-C dock) now
  serve their ports. Both are patches to the vendored TinyUSB, listed in
  `components/tinyusb/VENDORED.md`.
- ESP32 firmware page: the restart overlay never noticed a restarted device
  in a browser that had accepted the old certificate; it now counts any
  answer after a gap, and after 30 seconds offers a real reload.

### Security
- ESP32 firmware: a pairing code is only ever shown behind a login, on any
  network and in any mode. Button setup mode no longer shows the code to
  devices on the setup network without a login, and `PairCode` needs a
  login there too. Status says "Log in with the page password to pair. A
  new board uses admin." instead, the same words whatever the password is.

## [0.2.1] - 2026-12-05

### Fixed
- Linux command line binaries (`usbbridge-<version>-linux-amd64` and
  `-arm64`) are now statically linked (`CGO_ENABLED=0`). The amd64 build was
  linked against glibc, so it failed with "not found" on Alpine, which broke
  the Home Assistant app on amd64. CI now fails if either Linux binary has a
  dynamic loader.

### Added
- ESP32 firmware: optional encrypted MQTT (`mqtts://`) with a pasted CA
  certificate or the built in public CAs.

## [0.2.0] - 2026-12-05

### Fixed
- Linux: devices attached from another machine are no longer listed as local
  devices that could be shared (sharing one would loop it back).

### Changed
- Node keys are ECDSA P-256 (were Ed25519), so small devices such as an
  ESP32-S3 can take part. Other key types are refused. A node started with an
  old Ed25519 key replaces it automatically (kept as `node.key.old`); its
  peers must pair with it again.

### Added
- Windows: sharing can be turned on or off later in Settings > Apps >
  usb-bridge > Modify (tick or untick "Share this computer's USB devices",
  then Change). Off runs the service with the new `daemon --no-share`, which
  gives shared devices back; usbipd-win stays installed. The MSI property
  `SHARING` and the saved choice carry it across updates. The setup page
  says that 3240 stays open when usbipd-win was there already (WSL) and how
  to block it.
- Windows sharing from the setup program: "Share this computer's USB
  devices" (or `ShareDevices=1` on the command line) installs usbipd-win
  5.3.0 (its own signed MSI, pinned by SHA-256, GPL-3.0, licence and source
  link installed); a usbipd-win that is already installed is left as it is.
  The MSI blocks plain USB/IP on inbound TCP 3240 (`BLOCKUSBIP`), since
  usbipd-win listens there on every interface; usb-bridge reaches it on
  127.0.0.1. On by default, except on a first install where usbipd-win was
  already there (WSL). The Options page says which drivers are installed.
- Windows: usbipd-win and usbip-win2 are found while the service runs (no
  restart after installing them). When one is missing or its service is not
  running, `usbbridge status`, the desktop app, the web page and the terminal
  UI say so and how to add it (`share_note` and `attach_note` in
  `GET /status`). The service gives back the shared devices that are plugged
  in when it stops, so they do not stay open in usbipd-win after usb-bridge
  is removed.
- Windows on ARM64: `usbbridge.exe`, the desktop app, the MSI and the setup
  program (with the ARM64 usbip-win2 and usbipd-win installers) are built for
  arm64 too, locally and in CI. Not yet run on ARM64 hardware.
- Packages: `.deb`, `.rpm` and Arch packages for amd64 and arm64
  (`scripts/packages.sh`, nfpm) with the systemd service, module loading,
  the `usb-bridge` group and `/etc/default/usb-bridge` for options such as
  the web page. Windows: `usb-bridge-setup-<version>-x64.exe` (installs the
  usbip-win2 client driver when missing, then usb-bridge) and
  `usb-bridge-<version>-x64.msi` (service, command line on PATH, desktop app
  in the Start menu, firewall rule, optional web page; options remembered on
  updates). CI builds them.
- Paired only listener, on by default: only paired keys finish the TLS
  handshake, and new keys only while a pairing code is active (the pairing
  window, closed when the code is used or expires). Other keys get a TLS
  alert before sending anything; an address that keeps trying is dropped
  before TLS for 1 to 15 minutes; refusals are summarised in the log at most
  once a minute. `usbbridge paired-only on|off`, `daemon --paired-only`,
  "Who can connect" in the desktop app and web page, `o` in the terminal UI,
  `paired_only` and the counters in `GET /status`, `POST /settings`.
- Web page for headless machines (Raspberry Pi, thin client, NUC): HTTPS with
  a certificate made from the node key (or `--web-cert`/`--web-key`), a
  password (default `admin`, hashed; pairing, sharing and reverse connect
  refused from the page until it is changed, with a banner), sessions in
  HttpOnly, Secure, SameSite=Strict cookies, rate limited logins, same origin
  checks. `--web-allow` takes ranges and `any`. `usbbridge web
  reset-password` and `web set-password`. `install.sh --web [PORT]
  [--web-allow LIST]` (options in `/etc/default/usb-bridge`), and on Windows
  `service install --web ...`. Behind Home Assistant ingress the page keeps
  running without its own login or HTTPS ([Headless installs](docs/manual/headless.md)).
- Web interface: `daemon --web ADDR [--web-allow IP,..]` serves the desktop
  app's screens in a browser (only to loopback and the allowed addresses).
  The desktop app and the web page share one front end (`internal/ui`).
- Home Assistant app (separate repository `usb-bridge-ha`): the node runs in
  Home Assistant OS, with its page in the sidebar through ingress. It loads
  the USB/IP drivers and remounts `/sys` writable, so it works with
  Protection mode on and without full access.
- Reverse connect, for a machine with devices that cannot accept connections
  (4G/CGNAT, no port forward): `pair HOST CODE --reverse` and
  `reverse PEER on|off`. It keeps two idle TLS connections open to the peer,
  which uses them exactly like connections it opened itself. Same pinning,
  access checks and link timeout; status, TUI (`v`, tick box in the pair
  form) and desktop app (Reverse button and tick box) show the link state.
  Control API: `POST /reverse`, `reverse` in `POST /pair`, `links` in
  `GET /status`.
- Licensed under GPL-3.0-or-later.
- ESP32-S3 firmware (`firmware/esp32`): shares USB devices over Wi-Fi, in
  USB/IP mode or serial mode, with its own HTTPS web page, pairing and
  reverse connect. See the [ESP32 guide](firmware/esp32/README.md).
- `usbbridge discover` and mDNS announcements (`daemon --no-mdns` turns them
  off).
- Desktop app `usbbridge-gui` for Windows and Linux (Wails): overview, local
  devices with share/unshare, peers with remote devices and attach,
  attachments with detach, pairing dialogs, light and dark themes.
- `usbbridge tui`: full-screen terminal interface (overview, local devices
  with share/unshare, peers with remote device lists and attach, attachments
  with detach, pairing code and pairing form). Works over SSH.
- `internal/client`: one control API client used by the CLI, TUI and GUI.
- Unix group `usb-bridge`: its members can use the control socket without
  sudo (for the GUI and TUI). `install.sh` creates it and adds the installing
  user.
- Full manual under `docs/manual/`, control API reference, roadmap.

## [0.1.0-dev] - 2026-11-21

First working version, built and tested on test machines.

### Added
- `usbbridge` daemon and command line: `local`, `share`, `unshare`,
  `pair-code`, `pair`, `unpair`, `remote`, `attach`, `detach`, `status`.
- Linux sharing through `usbip-host` and attaching through `vhci-hcd`
  (x86-64 and arm64, including Raspberry Pi 5).
- Windows attaching through usbip-win2 and sharing through usbipd-win.
- Pairing with one-time 60 bit codes bound to both machines' TLS keys;
  per-address attempt limits; one-way trust (only the machine that issued
  the code grants access).
- TLS 1.3 tunnel with mutual authentication and pinned keys on TCP 3241.
- Per-device allow lists, devices identified by vendor, product and serial.
- Automatic reattach after outages, restarts and unplug/replug; a peer that
  reconnects is handed its device back immediately.
- Configurable link timeout (`link_timeout`, default 120 s) for mobile links.
- Windows service (`usbbridge service install`), Linux systemd unit with
  hardening, Linux installer, release script for linux/amd64, linux/arm64 and
  windows/amd64.
- Unit tests, in-process two-node tests and a set of live test scripts (`test/lab`).
