#!/usr/bin/env python3
"""Tests a device in serial bridge mode through the local port usb-bridge
offers for it, with a loopback device behind it (the ESP's test devices, or
the fake device of ubnode_host): integrity, latency, throughput and, over
RFC 2217, line settings and the DTR and RTS lines.

    serial_test.py rfc2217://127.0.0.1:7000      (needs pyserial)
    serial_test.py socket://127.0.0.1:7000       (plain stream)
    serial_test.py /dev/ttyACM0                  (the same over USB/IP, to compare)

The test devices are wired like a loopback plug: DTR drives DSR and DCD,
RTS drives RI (CDC ACM has no CTS).
"""
import os
import statistics
import sys
import time

import serial


def read_exact(s, n, timeout=10.0):
    out = bytearray()
    end = time.monotonic() + timeout
    while len(out) < n and time.monotonic() < end:
        out += s.read(n - len(out))
    return bytes(out)


def main():
    url = sys.argv[1]
    checks = {"pass": 0, "fail": 0}

    def check(name, ok, extra=""):
        checks["pass" if ok else "fail"] += 1
        print(("PASS " if ok else "FAIL ") + name + (" " + extra if extra else ""), flush=True)

    s = serial.serial_for_url(url, baudrate=115200, timeout=0.5)
    time.sleep(0.3)
    s.reset_input_buffer()

    # Integrity, every byte value including 0xFF (escaped in RFC 2217).
    data = bytes(range(256)) * 16 + os.urandom(4096)
    s.write(data)
    back = read_exact(s, len(data))
    check("loopback %d bytes intact" % len(data), back == data, "(got %d)" % len(back))

    # Latency: 32 byte messages, one at a time.
    times = []
    for i in range(100):
        msg = bytes([i]) * 32
        t0 = time.perf_counter()
        s.write(msg)
        got = read_exact(s, 32, 5)
        times.append((time.perf_counter() - t0) * 1000)
        if got != msg:
            check("latency message %d" % i, False)
            break
    times.sort()
    print("latency 32 bytes: median %.1f ms, p90 %.1f ms, max %.1f ms" % (
        statistics.median(times), times[int(len(times) * 0.9)], times[-1]), flush=True)

    # Throughput: write and read at once, in 1 KiB steps.
    total = 256 * 1024
    blob = os.urandom(total)
    got = bytearray()
    t0 = time.perf_counter()
    sent = 0
    s.timeout = 0.02
    while len(got) < total and time.perf_counter() - t0 < 120:
        while sent < total and sent - len(got) < 8192:
            s.write(blob[sent:sent + 1024])
            sent += 1024
        got += s.read(s.in_waiting or 1)
    dt = time.perf_counter() - t0
    check("stream %d bytes intact" % total, bytes(got) == blob, "%.1f KiB/s" % (len(got) / 1024 / dt))
    s.timeout = 0.5

    if url.startswith("rfc2217://"):
        # Line settings: the server must accept each change (pyserial raises
        # if the answer differs).
        for b in (57600, 9600, 115200):
            try:
                s.baudrate = b
                ok = True
            except serial.SerialException as e:
                ok = False
                print(e)
            check("baud rate %d accepted" % b, ok)
        try:
            s.bytesize, s.parity, s.stopbits = 7, serial.PARITY_EVEN, serial.STOPBITS_TWO
            s.bytesize, s.parity, s.stopbits = 8, serial.PARITY_NONE, serial.STOPBITS_ONE
            ok = True
        except serial.SerialException as e:
            ok = False
            print(e)
        check("7E2 and back to 8N1 accepted", ok)
        s.write(b"after changes")
        check("data after the changes", read_exact(s, 13) == b"after changes")
        # Modem lines through the loopback wiring.
        for dtr, rts in ((True, True), (False, True), (True, False), (False, False), (True, True)):
            s.dtr, s.rts = dtr, rts
            time.sleep(0.6)
            seen = (s.dsr, s.cd, s.ri)
            want = (dtr, dtr, rts)
            check("DTR %d RTS %d gives DSR, DCD, RI %s" % (dtr, rts, want), seen == want, "(saw %s)" % (seen,))
    s.close()
    print("passed %d, failed %d" % (checks["pass"], checks["fail"]))
    sys.exit(1 if checks["fail"] else 0)


if __name__ == "__main__":
    main()
