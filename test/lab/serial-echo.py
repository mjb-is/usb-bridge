#!/usr/bin/env python3
"""Echo test for a remote serial dongle whose far end loops data back.

    serial-echo.py /dev/ttyUSB0 [bytes] [chunk]

Writes random data in chunks, reads the echo back, compares, and reports the
round trip time per chunk (a proxy for what a Zigbee stack sees).
"""
import os, sys, termios, time, select

dev = sys.argv[1]
total = int(sys.argv[2]) if len(sys.argv) > 2 else 65536
chunk = int(sys.argv[3]) if len(sys.argv) > 3 else 64

fd = os.open(dev, os.O_RDWR | os.O_NOCTTY)
attrs = termios.tcgetattr(fd)
attrs[0] = 0                      # iflag: raw
attrs[1] = 0                      # oflag
attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
attrs[3] = 0                      # lflag: no echo, non canonical
attrs[4] = attrs[5] = termios.B115200
attrs[6][termios.VMIN] = 0
attrs[6][termios.VTIME] = 0
termios.tcsetattr(fd, termios.TCSANOW, attrs)
termios.tcflush(fd, termios.TCIOFLUSH)

sent = bytearray()
got = bytearray()
rtts = []
start = time.monotonic()
while len(sent) < total:
    data = os.urandom(min(chunk, total - len(sent)))
    t0 = time.monotonic()
    os.write(fd, data)
    sent += data
    want = len(sent)
    deadline = t0 + 5
    while len(got) < want:
        r, _, _ = select.select([fd], [], [], max(0, deadline - time.monotonic()))
        if not r:
            print(f"TIMEOUT after {len(got)} of {want} bytes")
            sys.exit(1)
        got += os.read(fd, 4096)
    rtts.append((time.monotonic() - t0) * 1000)
elapsed = time.monotonic() - start
rtts.sort()
p = lambda q: rtts[min(len(rtts) - 1, int(q * len(rtts)))]
print(f"{len(sent)} bytes in {elapsed:.1f}s, chunk {chunk}: rtt median {p(0.5):.1f} ms, p95 {p(0.95):.1f} ms, max {rtts[-1]:.1f} ms")
if bytes(got[:len(sent)]) == bytes(sent):
    print("SERIAL ECHO PASS")
else:
    bad = next(i for i in range(len(sent)) if got[i] != sent[i])
    print(f"SERIAL ECHO FAIL: first mismatch at byte {bad}")
    sys.exit(1)
