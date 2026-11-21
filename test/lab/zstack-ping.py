#!/usr/bin/env python3
"""Read-only health check for a TI Z-Stack Zigbee coordinator (e.g. Sonoff
ZBDongle-P / CC2652P) over a serial port, local or attached through usb-bridge.

    zstack-ping.py /dev/ttyUSB0 [count]

Sends SYS_VERSION once and SYS_PING `count` times (MT protocol over UNPI
framing at 115200 baud) and reports the firmware version and round trip times.
Neither command changes the coordinator or any Zigbee network.
"""
import os, sys, termios, time, select

dev = sys.argv[1]
count = int(sys.argv[2]) if len(sys.argv) > 2 else 50

def fcs(b):
    x = 0
    for v in b:
        x ^= v
    return x

def frame(cmd0, cmd1, payload=b""):
    body = bytes([len(payload), cmd0, cmd1]) + payload
    return b"\xfe" + body + bytes([fcs(body)])

fd = os.open(dev, os.O_RDWR | os.O_NOCTTY)
a = termios.tcgetattr(fd)
a[0] = 0
a[1] = 0
a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
a[3] = 0
a[4] = a[5] = termios.B115200
a[6][termios.VMIN] = 0
a[6][termios.VTIME] = 0
termios.tcsetattr(fd, termios.TCSANOW, a)
time.sleep(0.5)  # some dongles reset when the port opens
termios.tcflush(fd, termios.TCIOFLUSH)

buf = bytearray()

def read_frame(timeout):
    """Return (cmd0, cmd1, payload) of the next valid frame, or None."""
    deadline = time.monotonic() + timeout
    while True:
        while buf and buf[0] != 0xFE:
            buf.pop(0)
        if len(buf) >= 5 and len(buf) >= 5 + buf[1]:
            n = buf[1]
            body = bytes(buf[1:4 + n])
            ok = fcs(body) == buf[4 + n]
            cmd0, cmd1, payload = buf[2], buf[3], bytes(buf[4:4 + n])
            del buf[:5 + n]
            if ok:
                return cmd0, cmd1, payload
            continue
        left = deadline - time.monotonic()
        if left <= 0:
            return None
        r, _, _ = select.select([fd], [], [], left)
        if r:
            buf.extend(os.read(fd, 256))

def request(cmd0, cmd1, want0, want1, timeout=3.0):
    os.write(fd, frame(cmd0, cmd1))
    t0 = time.monotonic()
    while True:
        f = read_frame(timeout - (time.monotonic() - t0))
        if f is None:
            return None, None
        if f[0] == want0 and f[1] == want1:
            return f[2], (time.monotonic() - t0) * 1000

# SYS_VERSION: SREQ 0x21 0x02 -> SRSP 0x61 0x02
ver, rtt = request(0x21, 0x02, 0x61, 0x02)
if ver is None:
    # The first request after open can be lost while the chip boots: retry once.
    time.sleep(1.5)
    ver, rtt = request(0x21, 0x02, 0x61, 0x02)
if ver is None:
    print("ZSTACK FAIL: no answer to SYS_VERSION")
    sys.exit(1)
info = f"transport {ver[0]}, product {ver[1]}, version {ver[2]}.{ver[3]}.{ver[4]}"
if len(ver) >= 9:
    info += f", build {int.from_bytes(ver[5:9], 'little')}"
print(f"SYS_VERSION: {info} ({rtt:.1f} ms)")

rtts = []
lost = 0
for _ in range(count):
    p, rtt = request(0x21, 0x01, 0x61, 0x01, timeout=2.0)  # SYS_PING
    if p is None:
        lost += 1
    else:
        rtts.append(rtt)
if not rtts:
    print("ZSTACK FAIL: no answers to SYS_PING")
    sys.exit(1)
rtts.sort()
q = lambda f: rtts[min(len(rtts) - 1, int(f * len(rtts)))]
print(f"SYS_PING x{count}: lost {lost}, rtt min {rtts[0]:.1f} median {q(0.5):.1f} p95 {q(0.95):.1f} max {rtts[-1]:.1f} ms")
print("ZSTACK PASS" if lost == 0 else "ZSTACK PARTIAL")
