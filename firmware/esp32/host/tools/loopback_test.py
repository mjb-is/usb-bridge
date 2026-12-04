#!/usr/bin/env python3
"""Loopback tests through the fake CDC device once a usb-bridge node has
attached it (it appears as /dev/ttyACM0): bytes written come back through
vhci, the Go node, TLS, the ESP (or ubnode_host) and the fake device.

  sudo python3 loopback_test.py [/dev/ttyACM0]

Runs 50 short messages of varying length, then 2 MB of pseudo random data
in 4 KB blocks (each block waits for its echo: latency bound), then 2 MB
streamed (writing and reading at once: throughput bound), checking every
byte.
"""
import os
import random
import select
import sys
import termios
import threading
import time
import tty


def stream(fd, total):
    """Writes total bytes while a reader checks the echo. Returns (ok, KiB/s)."""
    data = random.Random(7).randbytes(total)
    got = bytearray()

    def reader():
        deadline = time.time() + 120
        while len(got) < total and time.time() < deadline:
            r, _, _ = select.select([fd], [], [], 0.5)
            if r:
                got.extend(os.read(fd, 65536))

    t = threading.Thread(target=reader)
    start = time.time()
    t.start()
    sent = 0
    while sent < total:
        sent += os.write(fd, data[sent:sent + 4096])
    t.join()
    el = time.time() - start
    return bytes(got) == data, total / el / 1024


def read_exact(fd, n, timeout):
    got = b""
    deadline = time.time() + timeout
    while len(got) < n and time.time() < deadline:
        r, _, _ = select.select([fd], [], [], 0.5)
        if r:
            got += os.read(fd, 65536)
    return got


def main():
    dev = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyACM0"
    fd = os.open(dev, os.O_RDWR | os.O_NOCTTY)
    tty.setraw(fd)  # no echo or line editing: the device echoes already
    attrs = termios.tcgetattr(fd)
    attrs[4] = attrs[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIOFLUSH)

    ok = total = 0
    start = time.time()
    for i in range(50):
        msg = (f"usb-bridge esp32 loopback {i:03d} " + "x" * (i * 7 % 300)).encode()
        os.write(fd, msg)
        got = read_exact(fd, len(msg), 5)
        total += len(msg)
        if got == msg:
            ok += 1
        else:
            print(f"mismatch at {i}: sent {len(msg)} got {len(got)}")
    print(f"loopback: {ok}/50 messages echoed intact, {total} bytes each way in {time.time() - start:.2f} s")

    rnd = random.Random(42)
    blocks, size, bad = 512, 4096, 0
    start = time.time()
    for _ in range(blocks):
        msg = bytes(rnd.getrandbits(8) for _ in range(size))
        os.write(fd, msg)
        if read_exact(fd, size, 10) != msg:
            bad += 1
    el = time.time() - start
    print(f"bulk: {blocks - bad}/{blocks} blocks of {size} bytes intact, {blocks * size / el / 1024:.0f} KiB/s each way")

    sok, rate = stream(fd, blocks * size)
    print(f"stream: {blocks * size} bytes {'intact' if sok else 'CORRUPT'}, {rate:.0f} KiB/s each way")
    os.close(fd)
    return 0 if ok == 50 and bad == 0 and sok else 1


if __name__ == "__main__":
    sys.exit(main())
