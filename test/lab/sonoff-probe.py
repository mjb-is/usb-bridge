#!/usr/bin/env python3
"""Does opening the port restart a Z-Stack stick? Read-only (SYS_PING only).

    sonoff-probe.py HOSTPORT [tries]

For each way of opening (rfc2217 with DTR and RTS on, the pyserial default;
rfc2217 with both off; a raw TCP socket), opens the port `tries` times,
listens 2.5 s for SYS_RESET_IND (the frame the stick sends after it
restarts) without clearing anything, then pings once.
"""
import sys, time
import serial

hp = sys.argv[1]
tries = int(sys.argv[2]) if len(sys.argv) > 2 else 5

def fcs(b):
    x = 0
    for v in b:
        x ^= v
    return x

def frames(data):
    out, i = [], 0
    while i < len(data):
        if data[i] != 0xFE or i + 4 >= len(data):
            i += 1
            continue
        n = data[i + 1]
        if i + 5 + n > len(data):
            break
        body = data[i + 1:i + 4 + n]
        if fcs(body) == data[i + 4 + n]:
            out.append((data[i + 2], data[i + 3]))
            i += 5 + n
        else:
            i += 1
    return out

PING = bytes([0xFE, 0, 0x21, 0x01, 0x20])

def listen(s, secs):
    end, buf = time.monotonic() + secs, bytearray()
    while time.monotonic() < end:
        buf += s.read(256)
    return buf

def one(kind):
    if kind == "rfc2217 lines on":
        s = serial.serial_for_url("rfc2217://" + hp, baudrate=115200, timeout=0.1)
    elif kind == "rfc2217 lines off":
        s = serial.serial_for_url("rfc2217://" + hp, baudrate=115200, timeout=0.1, do_not_open=True)
        s.dtr = False
        s.rts = False
        s.open()
    elif kind == "rfc2217 ZHA pulse":
        # zigpy-znp's default connect sequence (connect_rts_pin_states
        # [off, on, off], DTR off), which resets the chip on purpose
        s = serial.serial_for_url("rfc2217://" + hp, baudrate=115200, timeout=0.1, do_not_open=True)
        s.dtr = False
        s.rts = False
        s.open()
        for r in (False, True, False):
            s.rts = r
            time.sleep(0.15)
    else:
        s = serial.serial_for_url("socket://" + hp, timeout=0.1)
    got = frames(listen(s, 2.5))
    reset = (0x41, 0x80) in got
    s.write(PING)
    pong = (0x61, 0x01) in frames(listen(s, 1.5))
    s.close()
    time.sleep(0.5)
    return reset, pong

modes = ["rfc2217 lines on", "rfc2217 lines off", "socket"]
if len(sys.argv) > 3 and sys.argv[3]:
    modes = sys.argv[3].split(",")
for kind in modes:
    resets = pongs = fails = 0
    for _ in range(tries):
        try:
            r, p = one(kind)
        except Exception as e:
            fails += 1
            print(f"  {kind}: open failed: {str(e)[:90]}")
            time.sleep(1)
            continue
        resets += r
        pongs += p
    print(f"{kind:20s} opens {tries}: failed {fails}, restarted {resets}, answered ping {pongs}")
