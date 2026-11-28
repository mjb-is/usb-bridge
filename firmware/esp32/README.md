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
