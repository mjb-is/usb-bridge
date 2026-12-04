# usb-bridge on the ESP32-S3

Firmware that turns an ESP32-S3 (N16R8: 16 MB flash, 8 MB octal PSRAM)
into a usb-bridge **sharing node**: a full speed USB stick (Zigbee, Z-Wave,
serial) plugged into the S3's OTG port is shared to one paired usb-bridge
node (Linux, Windows or the Home Assistant app), which attaches it with its
normal USB/IP client. The ESP connects out (reverse connect), so only the
other node needs to be reachable.

Status: first stage. The protocol code is tested on Linux against a real Go
node (pairing, TLS 1.3, reverse connect, device list, attach through
vhci-hcd, serial loopback). The USB host backend compiles but has not met a
board yet.

## Layout

| Path | What |
|---|---|
| `PROTOCOL.md` | the wire protocol, as the Go node speaks it, byte for byte |
| `components/ubproto` | USB/IP codec, the URB session (the stub's job), hello and reply lines, JSON, logging. Portable C. |
| `components/ubpair` | node key and certificate, fingerprints, pairing proofs, TLS 1.3 client (mbedTLS) |
| `components/ubnode` | the node: pairing, reverse connect slots, serving `list` and `usbip` |
| `components/ubfake` | a fake CDC ACM loopback device behind the backend interface |
| `components/ubusbhost` | the real backend on the ESP-IDF USB Host Library |
| `main` | the ESP app: NVS, Wi-Fi, first pairing, start |
| `host` | plain CMake build of the portable parts for Linux: unit tests and `ubnode_host` |

The device backend interface is `components/ubproto/include/ub_backend.h`
(list, open, submit, unlink, close).

## Building for the board

```
idf.py set-target esp32s3
idf.py menuconfig        # "usb-bridge": Wi-Fi, node name, first pairing
idf.py build flash monitor
```

ESP-IDF 5.5. `sdkconfig.defaults` sets the flash size, octal PSRAM, the
partition table and the mbedTLS options (TLS 1.3, threading).

First pairing, until on device setup exists: on the other node run
`usbbridge pair-code`, then within 10 minutes give the ESP the peer address
and the code, either in menuconfig or in NVS (namespace `ubcfg`, keys
`pair_addr` and `pair_code`; the code is erased after use). Wi-Fi works the
same way (`wifi_ssid`, `wifi_pass`). `CONFIG_UB_FAKE_DEVICE` shares the fake
loopback serial device instead of the USB port.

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
