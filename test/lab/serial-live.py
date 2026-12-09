#!/usr/bin/env python3
"""Client side of test/lab/serial-live.sh: pyserial over rfc2217:// and socket://
against a USB CDC ACM gadget (g_serial on dummy_hcd) shared in serial mode.

    serial-live.py GADGET_TTY ADDR_B [ADDR_C BUSID]    full tests
    serial-live.py GADGET_TTY ADDR_B --after-replug     quick data check
    serial-live.py GADGET_TTY ADDR_B --while-gone       the port must close at once

GADGET_TTY is the gadget side of the device (/dev/ttyGS0): what the "device"
sends and receives. Must run as root (stty on a port the daemon holds).
"""
import fcntl, hashlib, os, random, select, socket, struct, subprocess, sys, termios, threading, time, tty
import serial

fails = 0

def check(name, cond, extra=""):
    global fails
    print(("PASS  " if cond else "FAIL  ") + name + (f": {extra}" if extra and not cond else ""), flush=True)
    if not cond:
        fails += 1

class Gadget:
    """The device side: raw reads and writes on /dev/ttyGS0."""
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        tty.setraw(self.fd)
        self.buf = bytearray()
        self.lock = threading.Lock()
        self.stop = False
        self.t = threading.Thread(target=self._read, daemon=True)
        self.t.start()

    def _read(self):
        while not self.stop:
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if r:
                try:
                    d = os.read(self.fd, 65536)
                except OSError:
                    d = b""
                with self.lock:
                    self.buf += d

    def take(self, n, timeout=20):
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                if len(self.buf) >= n:
                    out = bytes(self.buf[:n]); del self.buf[:n]
                    return out
            time.sleep(0.01)
        with self.lock:
            out = bytes(self.buf); self.buf.clear()
        return out

    def drain(self, wait=0.3):
        time.sleep(wait)
        with self.lock:
            self.buf.clear()

    def write(self, data):
        view = memoryview(data)
        while view:
            _, w, _ = select.select([], [self.fd], [], 5)
            if not w:
                raise TimeoutError("gadget write stuck")
            try:
                n = os.write(self.fd, view[:4096])
            except BlockingIOError:
                continue
            view = view[n:]

def host_tty(busid):
    import glob
    names = [os.path.basename(p) for p in glob.glob(f"/sys/bus/usb/devices/{busid}:*/tty/tty*")]
    return "/dev/" + names[0]

class UsbMon:
    """Follows the control transfers of one USB bus through usbmon."""
    def __init__(self, bus):
        self.lines = []
        self.p = subprocess.Popen(["cat", f"/sys/kernel/debug/usb/usbmon/{bus}u"], stdout=subprocess.PIPE, text=True, bufsize=1)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.p.stdout:
            self.lines.append(line)

    def last_line_state(self):
        """wValue of the last SET_CONTROL_LINE_STATE submitted, or None."""
        for line in reversed(list(self.lines)):
            f = line.split()
            # tag time S Co:bus:dev:ep s bmRequestType bRequest wValue ...
            if len(f) > 9 and f[2] == "S" and f[3].startswith("Co:") and f[4] == "s" and f[5] == "21" and f[6] == "22":
                return int(f[7], 16)
        return None

    def stop(self):
        self.p.kill()

def host_modem(tty_path):
    """The modem lines of the adapter's tty, read through a second open."""
    fd = os.open(tty_path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        return struct.unpack("I", fcntl.ioctl(fd, termios.TIOCMGET, struct.pack("I", 0)))[0]
    finally:
        os.close(fd)

def stty(tty_path):
    return subprocess.run(["stty", "-F", tty_path, "-a"], capture_output=True, text=True).stdout

def open_url(url, **kw):
    return serial.serial_for_url(url, baudrate=115200, timeout=10, **kw)

def sha(b):
    return hashlib.sha256(b).hexdigest()[:16]

def main():
    addr_b = sys.argv[2]
    mode = sys.argv[3] if len(sys.argv) > 3 else ""

    if mode == "--while-gone":
        s = socket.create_connection((addr_b.split(":")[0], int(addr_b.split(":")[1])), timeout=5)
        s.sendall(b"x")
        s.settimeout(8)
        try:
            d = s.recv(10)
        except (ConnectionResetError, socket.timeout) as e:
            d = b"" if isinstance(e, ConnectionResetError) else None
        check("while the device is gone the port closes at once (no data, no hang)", d == b"", repr(d))
        return fails

    gs = Gadget(sys.argv[1])
    if mode == "--after-replug":
        cl = open_url(f"rfc2217://{addr_b}")
        gs.drain()
        cl.write(b"after replug \x00\xff\xfe")
        check("after replug: client to device", gs.take(16) == b"after replug \x00\xff\xfe")
        gs.write(b"device says hi")
        check("after replug: device to client", cl.read(14) == b"device says hi")
        cl.close()
        return fails

    addr_c = sys.argv[3] if len(sys.argv) > 4 else None
    busid = sys.argv[4] if len(sys.argv) > 4 else None
    htty = host_tty(busid)
    mon = UsbMon(busid.split("-")[0])
    time.sleep(0.3)

    # 1. Every byte value, both ways, over rfc2217 and over a plain socket.
    for url in (f"rfc2217://{addr_b}", f"socket://{addr_b}"):
        kind = url.split(":")[0]
        cl = open_url(url)
        time.sleep(0.5)
        gs.drain()
        allb = bytes(range(256))
        for payload in (allb, allb[::-1], b"\xff" * 300, b"\xff\xfb\x2c" * 50):
            cl.write(payload)
            check(f"{kind}: {len(payload)} bytes to the device unchanged", gs.take(len(payload)) == payload)
            gs.write(payload)
            got = cl.read(len(payload))
            check(f"{kind}: {len(payload)} bytes from the device unchanged", got == payload)
        cl.close()

    # 2. 256 KiB each way, then both at once.
    rng = random.Random(7)
    big = rng.randbytes(256 * 1024)
    big2 = rng.randbytes(256 * 1024)
    for url in (f"rfc2217://{addr_b}", f"socket://{addr_b}"):
        kind = url.split(":")[0]
        cl = open_url(url)
        time.sleep(0.5)
        gs.drain()
        t0 = time.time()
        threading.Thread(target=lambda: cl.write(big), daemon=True).start()
        got = gs.take(len(big), timeout=60)
        dt = time.time() - t0
        check(f"{kind}: 256 KiB to the device ({len(big)/dt/1024:.0f} KiB/s)", got == big, f"{len(got)} bytes, sha {sha(got)} vs {sha(big)}")
        gs.drain()
        t0 = time.time()
        threading.Thread(target=lambda: gs.write(big2), daemon=True).start()
        got = cl.read(len(big2))
        dt = time.time() - t0
        check(f"{kind}: 256 KiB from the device ({len(big2)/dt/1024:.0f} KiB/s)", got == big2, f"{len(got)} bytes")
        # Both directions at once.
        gs.drain()
        res = {}
        def reader():
            res["c"] = cl.read(len(big2))
        th = threading.Thread(target=reader); th.start()
        threading.Thread(target=lambda: cl.write(big), daemon=True).start()
        threading.Thread(target=lambda: gs.write(big2), daemon=True).start()
        got = gs.take(len(big), timeout=60)
        th.join(60)
        check(f"{kind}: 256 KiB both ways at once", got == big and res.get("c") == big2)
        cl.close()

    # 3. Line settings over rfc2217 reach the adapter.
    cl = open_url(f"rfc2217://{addr_b}")
    time.sleep(0.5)
    out = stty(htty)
    check("rfc2217 open: adapter at 115200 8N1", "speed 115200 baud" in out and "cs8" in out and "-parenb" in out and "-cstopb" in out, out.split("\n")[0])
    cl.baudrate = 9600
    cl.bytesize = serial.SEVENBITS
    cl.parity = serial.PARITY_EVEN
    cl.stopbits = serial.STOPBITS_TWO
    time.sleep(0.5)
    out = stty(htty)
    flags = " ".join(l for l in out.splitlines() if "parenb" in l or "cstopb" in l or "speed" in l)
    tok = set(out.replace(";", " ").split())
    check("9600 7E2 reaches the adapter", "speed 9600 baud" in out and {"cs7", "parenb", "-parodd", "cstopb"} <= tok, flags)
    cl.parity = serial.PARITY_ODD
    cl.bytesize = serial.EIGHTBITS
    cl.stopbits = serial.STOPBITS_ONE
    cl.baudrate = 57600
    time.sleep(0.5)
    out = stty(htty)
    tok = set(out.replace(";", " ").split())
    check("57600 8O1 reaches the adapter", "speed 57600 baud" in out and {"cs8", "parenb", "parodd", "-cstopb"} <= tok, out.replace("\n", " ")[:200])
    cl.parity = serial.PARITY_MARK
    time.sleep(0.5)
    out = stty(htty)
    tok = set(out.replace(";", " ").split())
    check("mark parity reaches the adapter", {"cmspar", "parenb", "parodd"} <= tok, out.replace("\n", " ")[:200])
    cl.parity = serial.PARITY_NONE
    cl.baudrate = 115200
    cl.write(b"ok"); check("data still flows after setting changes", gs.take(2) == b"ok")

    # 4. DTR and RTS reach the device; modem lines come back.
    # The gadget tty cannot show the host's DTR and RTS (no TIOCMGET), and
    # reading the adapter's tty would raise them again on open. They are read
    # from usbmon instead: the last SET_CONTROL_LINE_STATE on the wire (bit 0
    # DTR, bit 1 RTS).
    time.sleep(0.6)
    v = mon.last_line_state()
    check("opening the port raised DTR and RTS on the wire", v == 3, f"wValue {v}")
    cl.dtr = False; cl.rts = False
    time.sleep(0.6)
    v = mon.last_line_state()
    check("DTR and RTS off reach the adapter", v == 0, f"wValue {v}")
    cl.dtr = True
    time.sleep(0.6)
    v = mon.last_line_state()
    check("DTR on reaches the adapter, RTS still off", v == 1, f"wValue {v}")
    cl.rts = True
    time.sleep(0.6)
    v = mon.last_line_state()
    check("RTS on reaches the adapter", v == 3, f"wValue {v}")
    # Input lines: what the client sees is what the adapter's tty reports.
    time.sleep(0.5)
    m = host_modem(htty)
    seen = (cl.cts, cl.dsr, cl.ri, cl.cd)
    want = tuple(bool(m & b) for b in (termios.TIOCM_CTS, termios.TIOCM_DSR, termios.TIOCM_RI, termios.TIOCM_CAR))
    check(f"CTS, DSR, RI and DCD seen by the client match the adapter {want}", seen == want, f"client {seen}")
    cl.close()

    # 5. A plain socket client gets 115200 8N1 whatever the last user set.
    s = socket.create_connection((addr_b.split(":")[0], int(addr_b.split(":")[1])))
    s.sendall(b"plain")
    check("plain socket data reaches the device", gs.take(5) == b"plain")
    out = stty(htty)
    check("plain socket client gets 115200 8N1", "speed 115200 baud" in out and "cs8" in out and "-parenb" in out, out.split("\n")[0])
    s.close()
    time.sleep(0.5)

    # 6. A new connection takes over from the old one.
    a = socket.create_connection((addr_b.split(":")[0], int(addr_b.split(":")[1])))
    a.sendall(b"A1")
    check("first connection works", gs.take(2) == b"A1")
    b = socket.create_connection((addr_b.split(":")[0], int(addr_b.split(":")[1])))
    b.sendall(b"B1")
    check("second connection takes over and works", gs.take(2) == b"B1")
    a.settimeout(5)
    try:
        d = a.recv(10)
        closed = d == b""
    except ConnectionResetError:
        closed = True
    except socket.timeout:
        closed = False
    check("the first connection was closed by the takeover", closed)
    gs.write(b"to-b")
    b.settimeout(5)
    check("only the new connection gets the device's data", b.recv(10) == b"to-b")

    # 7. Another peer is refused while the first holds the device, then gets it.
    if addr_c:
        c = socket.create_connection((addr_c.split(":")[0], int(addr_c.split(":")[1])))
        c.sendall(b"C1")
        c.settimeout(3)
        try:
            d = c.recv(10)
        except (socket.timeout, ConnectionResetError):
            d = b"<timeout>"
        check("another peer is refused while the device is in use", d in (b"", b"<timeout>") and gs.take(2, timeout=1) == b"", repr(d))
        c.close()
        b.close()
        time.sleep(1.5)
        c = socket.create_connection((addr_c.split(":")[0], int(addr_c.split(":")[1])))
        c.sendall(b"C2")
        check("the other peer gets the device once it is free", gs.take(2) == b"C2")
        c.close()

    gs.stop = True
    mon.stop()
    return fails

if __name__ == "__main__":
    sys.exit(1 if main() else 0)
