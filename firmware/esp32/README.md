# usb-bridge on the ESP32-S3

Firmware that turns an ESP32-S3 (N16R8: 16 MB flash, 8 MB octal PSRAM)
into a usb-bridge **sharing node**: a full speed USB stick (Zigbee, Z-Wave,
serial) plugged into the S3's OTG port is shared to one paired usb-bridge
node (Linux, Windows or the Home Assistant app), which attaches it with its
normal USB/IP client. Either the ESP connects out (reverse connect, so only
the other node needs to be reachable), or the other node connects to the
ESP's listener on port 3241.

Status: second stage. On the board (fake device): Wi-Fi, pairing both ways,
reverse connect and incoming connections, attach through vhci-hcd, serial
loopback, the web page, firmware update with rollback. The USB host backend
compiles but has not met a real stick yet.

## What works on the ESP32

The ESP32-S3 suits small, slow devices that talk in short messages. It turns
them into network devices: a Bluetooth, Zigbee, Thread, Matter or Z-Wave
dongle, or a serial adapter, plugged into a small, cheap board anywhere in
the house, used by Home Assistant or a PC as if it were plugged in there.

Devices that move a lot of data, or that need many endpoints, only really
work when shared from a PC, a Raspberry Pi or another full computer: Wi-Fi
adapters, network adapters, drives and card readers, webcams, sound cards,
and HDMI or display adapters on a hub or dock.

Why:

* **Full speed only.** The S3's USB port runs at full speed, 12 Mbit/s,
  whatever the device supports. A USB 2 or 3 drive falls back to full speed
  and crawls.
* **Wi-Fi sets the pace.** Measured on a board with a weak signal (-67 to
  -74 dBm): 42 to 71 KiB/s for bulk transfers. A Zigbee or Z-Wave stick at
  115200 baud needs about 12 KiB/s, so that is plenty for a dongle and far
  too little for storage or video.
* **8 host channels.** The S3's USB host has 8 channels. A hub takes 2, and
  each device takes 1 plus 1 for each endpoint it uses. That is one simple
  hub with 2 or 3 small devices at most. Devices that do not fit show as
  "unavailable: not enough USB channels".
* **Docks do not work.** A USB-C dock holds several internal hubs, a
  Billboard device, an Ethernet adapter and often HDMI, which use up all 8
  channels before anything plugged into the dock is reached.
* **5 V out.** The native USB port must supply 5 V to the device. On the
  GoouuuTech ESP32-S3 N16R8 board that means bridging the IN-OUT pads; on
  other boards use a powered OTG arrangement (an OTG Y cable or a powered
  hub that feeds the device). Without it a hub's light blinks and nothing
  is seen.

| Works well | Does not work, or barely |
|---|---|
| Zigbee, Thread and Matter coordinator sticks | Wi-Fi and Ethernet adapters |
| Bluetooth dongles (BLE best) | USB drives, card readers, SSDs |
| Z-Wave sticks | Webcams and capture cards (isochronous) |
| Serial adapters (CP210x, CH34x, FTDI, CDC ACM), 433/868 MHz radio sticks | HDMI and display adapters |
| One simple hub with 2 or 3 of the above | USB-C docks |

## Layout

| Path | What |
|---|---|
| `PROTOCOL.md` | the wire protocol, as the Go node speaks it, byte for byte |
| `components/ubproto` | USB/IP codec, the URB session (the stub's job), hello and reply lines, JSON, logging. Portable C. |
| `components/ubpair` | node key and certificate, fingerprints, pairing proofs and codes, TLS 1.3 client and server (mbedTLS) |
| `components/ubnode` | the node: pairing both ways, reverse connect slots, the listener, serving `list` and `usbip` |
| `components/ubfake` | a fake CDC ACM loopback device behind the backend interface |
| `components/ubusbhost` | the real backend on the ESP-IDF USB Host Library |
| `components/ubweb` | the web page and its API, captive portal DNS, password hashes (`ub_pwhash.c` is portable) |
| `main` | the ESP app: NVS, Wi-Fi and the setup network, light and button, update check, start |
| `host` | plain CMake build of the portable parts for Linux: unit tests and `ubnode_host` |

The device backend interface is `components/ubproto/include/ub_backend.h`
(list, open, submit, unlink, close).

## Building for the board

```
idf.py set-target esp32s3
idf.py menuconfig        # "usb-bridge": optional presets, light and button pins
idf.py build flash monitor
```

ESP-IDF 5.5. `sdkconfig.defaults` sets the flash size, octal PSRAM, the
partition table with two OTA slots and rollback, the mbedTLS options (TLS
1.3, threading) and the network buffers. `CONFIG_UB_FAKE_DEVICE` shares the
fake loopback serial device instead of the USB port.

## Setting up a board

1. Power it. With no Wi-Fi stored the light blinks blue and the device
   opens an open Wi-Fi network `usb-bridge-XXXXXX` (last digits of its MAC).
2. Join that network with a phone or laptop. The setup page opens by itself
   (captive portal); if not, browse to `http://192.168.4.1/`.
3. Log in with the default page password `admin`. Pick the home network
   (Scan), enter its password and optionally a name for the device. Save:
   the device restarts and joins the network. Routers list it under its
   name.
4. Open `http://ITS-ADDRESS/` from the home network and log in. An amber
   banner asks for a new page password while `admin` is in use: change it
   under Settings (8 characters or more). Then pair (Pairing tab):
   * **This device connects to the node** (works whenever the node is
     reachable from the ESP): run `usbbridge pair-code` on the node, enter
     the node's address and the code on the page.
   * **The node connects to this device**: press "Show a pairing code" and
     run the command shown (`usbbridge pair ESP-ADDRESS CODE`) on the node.
5. On the node: `usbbridge remote NAME`, `usbbridge attach NAME KEY`.

If the stored network cannot be joined within 30 seconds after a start, the
setup network comes up as well (and goes again once the device is on the
network and nobody uses the setup network).

Presets still work for scripted installs: values in NVS namespace `ubcfg`
(`wifi_ssid`, `wifi_pass`, `name`, and `pair_addr` with `pair_code` for a
first pairing; the code is erased after one try) or in menuconfig.

## The web page

The page has tabs (the URL hash keeps the tab across refresh and back):
**Status** (readable without logging in: name, address, Wi-Fi network and
signal, firmware and slot, key, the setup network, the shared device and
whether it is attached, the paired node with its key and connection state,
and Forget when logged in), **Pairing** (both ways), **Settings** (rename,
Wi-Fi, open the setup network for 10 minutes, page password) and
**Firmware** (update, restart). Logged out there are Status and **Log in**;
during button setup mode the pairing code shows on Status to devices on the
setup network. The header button cycles the theme (Auto follows the
system, Light, Dark); the choice is kept per browser.

The API follows the Go node's web page (`internal/ui/web.go`): `POST
api/<Method>`, arguments as a JSON array, header `X-Requested-With:
usbbridge`, answer `{"result":...}` or `{"error":"..."}`. `GetOverview`
and `GetLocal` return the Go shapes (the ESP's extras are under `esp`);
`PairCode`, `Pair(addr, code, reverse)` and `Unpair(name)` keep their names.
ESP only: `Setup(ssid, wifiPassword, pagePassword, name)`, `Login`,
`Logout`, `SetPassword(old, new)` (new `admin` goes back to the default),
`SetName`, `SetWifi(ssid, password)`, `ScanWifi`, `SetupMode`, `Reboot`,
and `POST api/ota` with the raw image. All but `GetOverview`, `GetLocal`,
`Login` and `Logout` need a login (`PairCode` also works for setup network
clients during button setup mode). `GetOverview` tells a logged in user
`esp.defaultPassword`.

Security: the page password is `admin` until changed; a changed one is
stored as PBKDF2-HMAC-SHA256 (10000 rounds, random salt), and "no hash
stored" means the default. A login gives an HttpOnly, SameSite=Strict
cookie (24 hours idle); 5 wrong passwords block logins for a minute. The
page is plain HTTP, so use it on a network you trust, and change the
default. The setup network is open: it is only up when no Wi-Fi is set,
after a failed join, or for 10 minutes on request, and it only offers the
page.

## Light and button

| Light | Meaning |
|---|---|
| blue, blinking | setup network on |
| amber, blinking | joining Wi-Fi, or reaching the paired node |
| white, slow blink | on the network, not paired |
| green | paired, ready |
| cyan | the paired node has the device attached |
| red, fast blink | cannot reach the paired node, or no USB backend |

Hold BOOT for 3 seconds (light turns blue): setup mode for 10 minutes, the
setup network plus a fresh pairing code that the page shows to devices on
the setup network without a login (they are next to the device). Hold for
10 seconds (light turns white): the page password also goes back to the
default, `admin`. Pins: `CONFIG_UB_LED_GPIO` (48; 38 on DevKitC-1
v1.1), `CONFIG_UB_BUTTON_GPIO` (0).

## Firmware update

Upload `build/usbbridge-esp32.bin` on the page (or `curl` it to `api/ota`
with a login cookie). It goes into the other slot and the device restarts
into it. The new image is on probation: it confirms itself 15 seconds after
it is on the network (or after 60 seconds when no network is set); a crash
or 3 minutes without the network makes the bootloader go back to the
previous image. Rollback needs the bootloader built with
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

`host/tools/loopback_test.py` measures two things: `bulk` writes 4 KiB and
waits for the echo before the next block (bound by round trips), `stream`
writes and reads at once (bound by how much the host driver keeps in
flight). Linux `cdc_acm` keeps 16 bulk IN URBs of 128 bytes queued for a
full speed device, so a serial stick moves at most about 2 KiB per network
round trip, whatever the firmware does.

On the test board (DevKitC clone, PCB antenna, RSSI -70 to -74 dBm, ping
times 1 to 100 ms, 20 to 30 ms on average) with the fake device:

| | bulk | stream |
|---|---|---|
| first hardware test | 20 to 23 KiB/s | (fake device dropped data) |
| replies batched, larger windows | 42 to 50 KiB/s | 65 KiB/s |

What changed: the session answers a burst of commands with one write (one
TLS record, one or two TCP segments) instead of a record per URB; it reads
everything already received before answering; lwIP windows are 32 KiB (were
5.7 KiB), the Wi-Fi block ack windows are larger, and Wi-Fi and lwIP buffers
may use PSRAM. Wi-Fi power save was already off. The rest is the radio
link: a Zigbee or Z-Wave stick at 115200 baud needs about 12 KiB/s, and a
board with a better signal gets proportionally more (the same code on Linux
over a wired link moves about 1.4 MB/s).
