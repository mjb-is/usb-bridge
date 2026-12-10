#!/usr/bin/env python3
"""Read-only Z-Stack check over a pyserial URL (rfc2217://, socket://).

    zstack-url.py URL [count] [reopens]

Sends SYS_VERSION once and SYS_PING `count` times (MT protocol over UNPI
framing), then closes and reopens the port `reopens` times and pings once each
time. Neither command changes the coordinator or any Zigbee network.
"""
import sys, time
import serial

url = sys.argv[1]
count = int(sys.argv[2]) if len(sys.argv) > 2 else 50
reopens = int(sys.argv[3]) if len(sys.argv) > 3 else 5

def fcs(b):
    x = 0
    for v in b:
        x ^= v
    return x

def frame(c0, c1, payload=b""):
    body = bytes([len(payload), c0, c1]) + payload
    return b"\xfe" + body + bytes([fcs(body)])

def read_frame(ser, timeout):
    end = time.monotonic() + timeout
    buf = bytearray()
    while time.monotonic() < end:
        d = ser.read(1)
        if not d:
            continue
        if not buf and d != b"\xfe":
            continue
        buf += d
        if len(buf) >= 5 and len(buf) >= 5 + buf[1]:
            n = buf[1]
            if fcs(bytes(buf[1:4 + n])) == buf[4 + n]:
                return buf[2], buf[3], bytes(buf[4:4 + n])
            buf.clear()
    return None

def request(ser, c0, c1, w0, w1, timeout=3.0):
    ser.write(frame(c0, c1))
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        f = read_frame(ser, timeout - (time.monotonic() - t0))
        if f is None:
            return None, None
        if f[0] == w0 and f[1] == w1:
            return f[2], (time.monotonic() - t0) * 1000
    return None, None

def open_port():
    ser = serial.serial_for_url(url, baudrate=115200, timeout=0.2)
    time.sleep(0.5)  # some dongles reset when the port opens
    ser.reset_input_buffer()
    return ser

ser = open_port()
ver, rtt = request(ser, 0x21, 0x02, 0x61, 0x02)
if ver is None:
    time.sleep(1.5)
    ver, rtt = request(ser, 0x21, 0x02, 0x61, 0x02)
if ver is None:
    print("ZSTACK FAIL: no answer to SYS_VERSION")
    sys.exit(1)
print(f"SYS_VERSION: transport {ver[0]}, product {ver[1]}, version {ver[2]}.{ver[3]}.{ver[4]} ({rtt:.1f} ms)")
rtts, lost = [], 0
for _ in range(count):
    p, r = request(ser, 0x21, 0x01, 0x61, 0x01, 2.0)
    if p is None:
        lost += 1
    else:
        rtts.append(r)
ser.close()
rtts.sort()
if rtts:
    print(f"SYS_PING x{count}: answered {len(rtts)}, lost {lost}, rtt min {rtts[0]:.1f} median {rtts[len(rtts)//2]:.1f} max {rtts[-1]:.1f} ms")
bad = 0
for i in range(reopens):
    s = open_port()
    p, _ = request(s, 0x21, 0x01, 0x61, 0x01, 3.0)
    if p is None:
        # The dongle resets when the port is opened or closed on some systems
        # (Windows with the CP210x driver does this even with no usb-bridge in
        # the way), and a ping sent while it restarts is lost: ask again.
        p, _ = request(s, 0x21, 0x01, 0x61, 0x01, 3.0)
    s.close()
    if p is None:
        bad += 1
print(f"reopens: {reopens - bad} of {reopens} answered")
ok = lost == 0 and bad == 0 and rtts
print("ZSTACK PASS" if ok else "ZSTACK FAIL")
sys.exit(0 if ok else 1)
