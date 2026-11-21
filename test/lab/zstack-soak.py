#!/usr/bin/env python3
"""Soak test for a remote Z-Stack coordinator: keep the serial port open (as a
Zigbee stack would) and send a read-only SYS_PING every second for MINUTES.

    zstack-soak.py /dev/serial/by-id/... MINUTES

Prints one summary line per minute: answered, slow (>1 s), lost, max RTT,
and whether the port vanished (a disconnect the application would see).
If the port vanishes it waits for it to come back and reopens it.
"""
import os, sys, termios, time, select

path = sys.argv[1]
minutes = float(sys.argv[2]) if len(sys.argv) > 2 else 30
PING = bytes([0xFE, 0x00, 0x21, 0x01, 0x20])

def open_port():
    # The device node can vanish again between the existence check and open
    # (another disconnect): keep trying until it opens.
    while True:
        try:
            fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
            break
        except OSError:
            time.sleep(0.5)
    a = termios.tcgetattr(fd)
    a[0] = 0; a[1] = 0; a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL; a[3] = 0
    a[4] = a[5] = termios.B115200
    a[6][termios.VMIN] = 0; a[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, a)
    time.sleep(0.5)
    termios.tcflush(fd, termios.TCIOFLUSH)
    return fd

def ping(fd, timeout=10.0):
    """Return RTT in ms, None on timeout. Raises OSError if the port vanished."""
    # Drop late replies to earlier pings (after a stall they arrive in a
    # burst); otherwise this ping would match a stale reply instantly.
    termios.tcflush(fd, termios.TCIFLUSH)
    os.write(fd, PING)
    t0 = time.monotonic()
    buf = bytearray()
    while time.monotonic() - t0 < timeout:
        r, _, _ = select.select([fd], [], [], 0.2)
        if r:
            chunk = os.read(fd, 64)
            if not chunk:
                raise OSError("port closed")
            buf += chunk
            i = buf.find(b"\xfe\x02\x61\x01")
            if i >= 0 and len(buf) >= i + 7:
                return (time.monotonic() - t0) * 1000
    return None

end = time.monotonic() + minutes * 60
fd = open_port()
totals = dict(ok=0, slow=0, lost=0, vanished=0)
while time.monotonic() < end:
    m_end = min(end, time.monotonic() + 60)
    ok = slow = lost = vanished = 0
    mx = 0.0
    while time.monotonic() < m_end:
        t = time.monotonic()
        try:
            rtt = ping(fd)
        except OSError:
            vanished += 1
            try: os.close(fd)
            except OSError: pass
            while not os.path.exists(path) and time.monotonic() < end:
                time.sleep(0.5)
            if time.monotonic() >= end:
                break
            time.sleep(1)
            fd = open_port()
            continue
        if rtt is None:
            lost += 1
        else:
            ok += 1
            mx = max(mx, rtt)
            if rtt > 1000:
                slow += 1
        time.sleep(max(0, 1 - (time.monotonic() - t)))
    for k, v in (("ok", ok), ("slow", slow), ("lost", lost), ("vanished", vanished)):
        totals[k] += v
    print(f"{time.strftime('%H:%M:%S')} answered {ok} slow {slow} lost {lost} port-vanished {vanished} max {mx:.0f} ms", flush=True)
print(f"TOTAL answered {totals['ok']} slow {totals['slow']} lost {totals['lost']} port-vanished {totals['vanished']}")
