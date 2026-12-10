#!/usr/bin/env python3
"""Live checks of a shared serial port against a Z-Stack coordinator (Sonoff
ZBDongle-P style: CP210x in front of a CC2652 running Z-Stack 3.x), for a
share where the far end cannot be a gadget, for example a Windows node.

    zstack-loopback.py ADDR_B [ADDR_C]

ADDR_B is HOST:PORT of the local serial port of the node that attached the
share; ADDR_C the same for a second peer (optional). Uses MT UTIL_LOOPBACK
(0x27 0x10), which returns the payload it is given, as the echo device, so
every byte value and a good amount of data can be checked both ways. Also
reads the effects of the line settings and of DTR and RTS on the dongle
(baud rate mismatch stops it answering; this adapter's reset circuit reacts to
DTR and RTS), takeover by the same peer, and refusal of another peer. Nothing
here changes the coordinator or any Zigbee network.

The dongle resets when its port is opened or closed on some systems (the DTR
and RTS edges), so each open waits for it to settle.
"""
import random, socket, sys, time
import serial

fails = 0

def check(name, cond, extra=""):
    global fails
    print(("PASS  " if cond else "FAIL  ") + name + (f": {extra}" if extra and not cond else ""), flush=True)
    if not cond:
        fails += 1

def fcs(b):
    x = 0
    for v in b:
        x ^= v
    return x

def frame(c0, c1, payload=b""):
    body = bytes([len(payload), c0, c1]) + payload
    return b"\xfe" + body + bytes([fcs(body)])

class Z:
    """A byte stream (pyserial port or socket) speaking Z-Stack MT frames."""
    def __init__(self, port):
        self.p = port
        self.buf = bytearray()

    def read_some(self, timeout):
        if isinstance(self.p, socket.socket):
            self.p.settimeout(timeout)
            try:
                return self.p.recv(4096)
            except (socket.timeout, ConnectionResetError):
                return b""
        self.p.timeout = timeout
        return self.p.read(1024)

    def write(self, data):
        if isinstance(self.p, socket.socket):
            self.p.settimeout(30)
            self.p.sendall(data)
        else:
            self.p.write(data)

    def frame(self, timeout):
        """The next valid frame (c0, c1, payload) or None."""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            while self.buf and self.buf[0] != 0xFE:
                del self.buf[0]
            if len(self.buf) >= 5 and len(self.buf) >= 5 + self.buf[1]:
                n = self.buf[1]
                if fcs(bytes(self.buf[1:4 + n])) == self.buf[4 + n]:
                    out = (self.buf[2], self.buf[3], bytes(self.buf[4:4 + n]))
                    del self.buf[:5 + n]
                    return out
                del self.buf[0]
                continue
            self.buf += self.read_some(min(0.2, max(0.01, end - time.monotonic())))
        return None

    def request(self, c0, c1, payload=b"", want=None, timeout=3.0):
        self.write(frame(c0, c1, payload))
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            f = self.frame(end - time.monotonic())
            if f is None:
                return None
            if f[0] == (c0 | 0x40) and f[1] == c1:
                return f[2]
        return None

    def ping(self, timeout=3.0):
        return self.request(0x21, 0x01, timeout=timeout) is not None

    def settle(self, total=12.0):
        """Wait until the dongle answers a ping (it may be rebooting after an open)."""
        end = time.monotonic() + total
        while time.monotonic() < end:
            if self.ping(1.5):
                return True
        return False

    def drain(self, t):
        end = time.monotonic() + t
        self.buf.clear()
        while time.monotonic() < end:
            self.read_some(0.1)
        self.buf.clear()

def host_port(addr):
    h, p = addr.rsplit(":", 1)
    return h, int(p)

def rfc(addr):
    return serial.serial_for_url(f"rfc2217://{addr}", baudrate=115200, timeout=0.2)

def sock(addr):
    return socket.create_connection(host_port(addr), timeout=10)

def loopback(z, payload):
    # The first byte of a UTIL_LOOPBACK request is a repeat count (nonzero would
    # make the dongle send the payload again and again), so it is sent as 0 and
    # the rest is the data under test. The reply carries the same bytes back.
    r = z.request(0x27, 0x10, b"\x00" + payload, timeout=3.0)
    return None if r is None or r[:1] != b"\x00" else r[1:]

def all_bytes(z, kind):
    allb = bytes(range(256))
    rng = random.Random(11)
    chunks = [allb[0:120], allb[120:240], allb[240:256] + allb[0:100], allb[::-1][0:150], b"\xfe" * 100, b"\xff\xfb\x2c" * 40,
              b"\x00" * 200, bytes(rng.randrange(256) for _ in range(249))]
    ok = True
    for c in chunks:
        r = loopback(z, c)
        if r != c:
            ok = False
            check(f"{kind}: {len(c)} bytes there and back unchanged", False, f"got {None if r is None else r.hex()[:60]}")
    if ok:
        check(f"{kind}: every byte value and {sum(len(c) for c in chunks)} bytes there and back unchanged", True)

def volume(z, kind, frames=400):
    rng = random.Random(5)
    t0 = time.monotonic()
    good = 0
    for _ in range(frames):
        c = bytes(rng.randrange(256) for _ in range(249))
        if loopback(z, c) == c:
            good += 1
        else:
            break
    dt = time.monotonic() - t0
    kb = good * 249 / 1024
    check(f"{kind}: {frames} frames of 249 random bytes both ways ({kb:.0f} KiB each way, {kb / dt:.1f} KiB/s each way)", good == frames, f"{good} good")

def main():
    addr_b = sys.argv[1]
    addr_c = sys.argv[2] if len(sys.argv) > 2 else None

    cl = rfc(addr_b)
    z = Z(cl)
    check("rfc2217: the dongle answers a ping after the open", z.settle())
    all_bytes(z, "rfc2217")
    volume(z, "rfc2217")
    cl.close()
    time.sleep(0.5)

    s = sock(addr_b)
    z = Z(s)
    check("socket: the dongle answers a ping after the open", z.settle())
    all_bytes(z, "socket")
    s.close()
    time.sleep(0.5)

    # Line settings: the dongle talks 115200 8N1, so a wrong baud rate silences it.
    cl = rfc(addr_b)
    z = Z(cl)
    z.settle()
    cl.baudrate = 9600
    time.sleep(0.5)
    z.drain(0.3)
    check("baud rate 9600 reaches the adapter (the dongle no longer answers)", not z.ping(1.5))
    cl.baudrate = 57600
    time.sleep(0.5)
    z.drain(0.3)
    check("baud rate 57600 reaches the adapter (still no answer)", not z.ping(1.5))
    cl.baudrate = 115200
    time.sleep(0.5)
    z.drain(0.3)
    check("back at 115200 the dongle answers again", z.ping(3.0))

    # DTR and RTS: on this adapter DTR low with RTS high holds the CC2652 in reset;
    # both low runs it (with a reset on the way).
    cl.dtr = True
    cl.rts = True
    time.sleep(0.5)
    check("DTR and RTS on: the dongle answers", z.ping(3.0))
    cl.dtr = False
    time.sleep(0.6)
    z.drain(0.2)
    check("DTR off with RTS on reaches the adapter (reset held, no answer)", not z.ping(1.5))
    cl.rts = False
    time.sleep(0.5)
    check("DTR and RTS off: the dongle runs and answers again", z.settle(8))
    cl.dtr = True
    cl.rts = True
    time.sleep(0.5)
    z.settle(8)
    check("modem lines read without error", isinstance(cl.cts, bool) and isinstance(cl.dsr, bool))
    cl.close()
    time.sleep(0.5)

    # Takeover by the same peer.
    a = sock(addr_b)
    za = Z(a)
    check("takeover: first connection works", za.settle())
    b = sock(addr_b)
    zb = Z(b)
    check("takeover: second connection takes over and works", zb.settle())
    a.settimeout(5)
    try:
        closed = a.recv(10) == b""
    except ConnectionResetError:
        closed = True
    except socket.timeout:
        closed = False
    check("takeover: the first connection was closed", closed)

    # Another peer is refused while this one holds the device, and gets it afterwards.
    if addr_c:
        c = sock(addr_c)
        try:
            c.sendall(frame(0x21, 0x01))
            c.settimeout(3)
            d = c.recv(64)
        except (socket.timeout, ConnectionResetError, BrokenPipeError):
            d = b""
        check("another peer is refused while the device is in use", d == b"", d.hex())
        c.close()
        b.close()
        time.sleep(2)
        c = sock(addr_c)
        zc = Z(c)
        check("the other peer gets the device once it is free", zc.settle())
        c.close()
    else:
        b.close()
    return fails

if __name__ == "__main__":
    sys.exit(1 if main() else 0)
