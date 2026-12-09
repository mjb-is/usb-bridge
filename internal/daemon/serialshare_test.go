package daemon

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"regexp"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/serialport"
	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// loopPort is a serial port whose receive side is whatever was written to it.
type loopPort struct {
	pr     *io.PipeReader
	pw     *io.PipeWriter
	mu     sync.Mutex
	line   serialport.Line
	dtr    bool
	rts    bool
	closed bool
	host   *serialFakeHost
}

func (p *loopPort) Read(b []byte) (int, error)  { return p.pr.Read(b) }
func (p *loopPort) Write(b []byte) (int, error) { return p.pw.Write(b) }
func (p *loopPort) Close() error {
	p.mu.Lock()
	again := p.closed
	p.closed = true
	p.mu.Unlock()
	if again {
		return nil // closing twice is fine, as for a real port
	}
	p.pw.Close()
	p.pr.Close()
	p.host.opened.Add(-1)
	return nil
}
func (p *loopPort) SetLine(l serialport.Line) error {
	p.mu.Lock()
	p.line = l
	p.mu.Unlock()
	p.host.setLine(l)
	return nil
}
func (p *loopPort) SetDTR(on bool) error    { p.mu.Lock(); p.dtr = on; p.mu.Unlock(); return nil }
func (p *loopPort) SetRTS(on bool) error    { p.mu.Lock(); p.rts = on; p.mu.Unlock(); return nil }
func (p *loopPort) SetBreak(bool) error     { return nil }
func (p *loopPort) Modem() (uint8, error)   { return 0, nil }
func (p *loopPort) Purge(rx, tx bool) error { return nil }

type counter struct {
	mu sync.Mutex
	n  int
}

func (c *counter) Add(d int) { c.mu.Lock(); c.n += d; c.mu.Unlock() }
func (c *counter) Load() int { c.mu.Lock(); defer c.mu.Unlock(); return c.n }

// serialFakeHost is a fake host whose devices can be opened as serial ports.
type serialFakeHost struct {
	*fakeHost
	opened   counter
	mu       sync.Mutex
	released []string
	last     serialport.Line
	noPort   atomic.Bool
	relErr   atomic.Bool   // Release fails
	openErr  atomic.Bool   // OpenSerial fails with a local detail
	waitFor  time.Duration // how long OpenSerial waits for a missing port
}

func (h *serialFakeHost) setLine(l serialport.Line) { h.mu.Lock(); h.last = l; h.mu.Unlock() }
func (h *serialFakeHost) lastLine() serialport.Line { h.mu.Lock(); defer h.mu.Unlock(); return h.last }

func (h *serialFakeHost) preparedCount(busid string) int {
	h.fakeHost.mu.Lock()
	defer h.fakeHost.mu.Unlock()
	return h.prepared[busid]
}

func (h *serialFakeHost) releasedList() []string {
	h.mu.Lock()
	defer h.mu.Unlock()
	return append([]string(nil), h.released...)
}

func (h *serialFakeHost) Release(busid string) error {
	h.mu.Lock()
	h.released = append(h.released, busid)
	h.mu.Unlock()
	if h.relErr.Load() {
		return errors.New("release failed")
	}
	return nil
}

// secretPath stands for a local path that must never reach a peer.
const secretPath = "/dev/ttyUSB-secret"

func (h *serialFakeHost) SerialName(dev HostDevice) (string, error) {
	// 1-2 is a device with no serial driver (a USB stick, say).
	if h.noPort.Load() || dev.BusID == "1-2" {
		return "", fmt.Errorf("%w for %s: %s is not there", ErrNoSerialPort, dev.BusID, secretPath)
	}
	return "/dev/ttyFAKE" + dev.BusID, nil
}

func (h *serialFakeHost) OpenSerial(ctx context.Context, dev HostDevice) (serialport.Port, error) {
	if h.noPort.Load() {
		// Like the real hosts, wait a while for the port to appear.
		select {
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-time.After(h.waitFor):
		}
		return nil, fmt.Errorf("%w for %s: %s is not there", ErrNoSerialPort, dev.BusID, secretPath)
	}
	if h.openErr.Load() {
		return nil, errors.New("open " + secretPath + ": permission denied")
	}
	pr, pw := io.Pipe()
	h.opened.Add(1)
	return &loopPort{pr: pr, pw: pw, host: h, dtr: true, rts: true}, nil
}

func newSerialHost() *serialFakeHost {
	h := &serialFakeHost{fakeHost: newFakeHost(), waitFor: time.Second}
	h.devs[0].Driver = "usbip-host" // 1-1 starts bound to the export driver
	h.devs[0].Class = "vendor"      // a CP210x adapter
	return h
}

var portRe2 = regexp.MustCompile(`tcp://(127\.0\.0\.1:\d+)`)

// attachSerial attaches the device on cli and returns its local address.
func attachSerial(t *testing.T, cli *node, peer, device string) string {
	t.Helper()
	if err := cli.d.AddAttachmentListen(peer, device, "127.0.0.1:0"); err != nil {
		t.Fatal(err)
	}
	// The attachment wants a fixed address: ask the OS for one first.
	return waitAttachAddr(t, cli, peer, device)
}

func waitAttachAddr(t *testing.T, cli *node, peer, device string) string {
	t.Helper()
	var addr string
	waitFor(t, "serial attachment on "+cli.d.Store.Get().Name, func() bool {
		for _, a := range cli.d.Attachments() {
			if strings.EqualFold(a.Peer, peer) && a.Device == device && a.State == "attached" {
				if m := portRe2.FindStringSubmatch(a.Where); m != nil {
					addr = m[1]
					return true
				}
			}
		}
		return false
	})
	return addr
}

func serialTrio(t *testing.T) (*serialFakeHost, *node, *node, *node) {
	t.Helper()
	serialSniff = 150 * time.Millisecond
	host := newSerialHost()
	srv := startNode(t, "srv", "", "127.0.0.1:0", host, nil)
	c1 := startNode(t, "cli1", "", "127.0.0.1:0", nil, &fakeClient{})
	c2 := startNode(t, "cli2", "", "127.0.0.1:0", nil, &fakeClient{})
	pairNodes(t, srv, c1)
	pairNodes(t, srv, c2)
	return host, srv, c1, c2
}

func readN(t *testing.T, c net.Conn, n int) []byte {
	t.Helper()
	b := make([]byte, n)
	c.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, err := io.ReadFull(c, b); err != nil {
		t.Fatalf("read %d: %v", n, err)
	}
	return b
}

func TestSerialShareListsModeAndRefusesUSBIP(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	id, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0)
	if err != nil {
		t.Fatal(err)
	}
	if id != "10c4:ea60:AAA" {
		t.Fatalf("id %q", id)
	}
	// The export driver was released and not bound again.
	if rel := host.releasedList(); len(rel) == 0 || rel[0] != "1-1" {
		t.Fatalf("released %v, want 1-1 released", rel)
	}
	if host.preparedCount("1-1") != 0 {
		t.Fatal("a serial share must not be prepared for USB/IP")
	}
	devs, err := c1.d.RemoteList(context.Background(), "srv")
	if err != nil || len(devs) != 1 || devs[0].Mode != wire.ModeSerial {
		t.Fatalf("remote list %+v %v", devs, err)
	}
	// An import over USB/IP is refused.
	conn, _, err := c1.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	if _, err := wire.RequestContext(context.Background(), conn, wire.Hello{Op: wire.OpUsbip}); err != nil {
		t.Fatal(err)
	}
	if _, err := usbip.Import(conn, "1-1"); err == nil {
		t.Fatal("USB/IP import of a serial share was accepted")
	}
	if host.exports.Load() != 0 {
		t.Fatal("USB/IP export started for a serial share")
	}
}

func TestSerialRawDataAndBaud(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 57600); err != nil {
		t.Fatal(err)
	}
	addr := attachSerial(t, c1, "srv", "10c4:ea60:AAA")
	conn, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	msg := []byte("hello serial \x00\x01\xfe")
	conn.Write(msg) // starts with 'h': raw mode
	if got := readN(t, conn, len(msg)); string(got) != string(msg) {
		t.Fatalf("echo %q", got)
	}
	if l := host.lastLine(); l.Baud != 57600 || l.DataBits != 8 || l.Parity != serialport.ParityNone {
		t.Fatalf("line %+v, want 57600 8N1", l)
	}
	conn.Close()
	waitFor(t, "port closed", func() bool { return host.opened.Load() == 0 })
}

func TestSerialRFC2217Session(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	addr := attachSerial(t, c1, "srv", "10c4:ea60:AAA")
	conn, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	// WILL BINARY, DO BINARY, DO COM-PORT: what pyserial sends first.
	conn.Write([]byte{255, 251, 0, 255, 253, 0, 255, 253, 44})
	readN(t, conn, 3+3+3+7) // DO BINARY, WILL BINARY, WILL COM-PORT, modem state
	// SET-BAUDRATE 9600.
	conn.Write([]byte{255, 250, 44, 1, 0, 0, 0x25, 0x80, 255, 240})
	got := readN(t, conn, 10)
	if got[3] != 101 || got[6] != 0x25 || got[7] != 0x80 {
		t.Fatalf("baud reply % x", got)
	}
	if l := host.lastLine(); l.Baud != 9600 {
		t.Fatalf("line %+v", l)
	}
	// Data with 0xFF doubled both ways.
	conn.Write([]byte{'a', 255, 255, 'b'})
	if got := readN(t, conn, 4); string(got) != "a\xff\xffb" {
		t.Fatalf("echo % x", got)
	}
}

func TestSerialTakeoverAndOtherPeerRefused(t *testing.T) {
	host, srv, c1, c2 := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	a1 := attachSerial(t, c1, "srv", "10c4:ea60:AAA")
	first, err := net.Dial("tcp", a1)
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()
	first.Write([]byte("one"))
	readN(t, first, 3)
	// A second program on the same node takes over from the first.
	second, err := net.Dial("tcp", a1)
	if err != nil {
		t.Fatal(err)
	}
	defer second.Close()
	second.Write([]byte("two"))
	readN(t, second, 3)
	first.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, err := first.Read(make([]byte, 1)); err == nil {
		t.Fatal("the first connection should have been closed")
	}
	if n := host.opened.Load(); n != 1 {
		t.Fatalf("%d ports open, want 1", n)
	}
	// Another node is refused while the first holds the device.
	a2 := attachSerial(t, c2, "srv", "10c4:ea60:AAA")
	third, err := net.Dial("tcp", a2)
	if err != nil {
		t.Fatal(err)
	}
	defer third.Close()
	third.Write([]byte("three"))
	third.SetReadDeadline(time.Now().Add(2 * time.Second))
	if n, _ := third.Read(make([]byte, 5)); n != 0 {
		t.Fatal("the second node got data while the first holds the port")
	}
	srvSessions := srv.d.Sessions()
	if len(srvSessions) != 1 || srvSessions[0].Peer != "cli1" || !srvSessions[0].Serial {
		t.Fatalf("sessions %+v", srvSessions)
	}
}

func TestSerialACLHidesDevice(t *testing.T) {
	_, srv, c1, c2 := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", []string{"cli1"}, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	if devs, _ := c2.d.RemoteList(context.Background(), "srv"); len(devs) != 0 {
		t.Fatalf("cli2 sees %+v", devs)
	}
	// cli2 asking anyway is refused as if the device was not there.
	conn, _, err := c2.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	_, err = wire.RequestContext(context.Background(), conn, wire.Hello{Op: wire.OpSerial, Device: "1-1", Mode: wire.SerialRaw})
	var re *wire.RemoteError
	if !errors.As(err, &re) || re.Msg != "no such device" {
		t.Fatalf("got %v, want no such device", err)
	}
	_ = c1
}

func TestSerialRefusedForUSBIPShare(t *testing.T) {
	_, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.Share("10c4:ea60", nil); err != nil {
		t.Fatal(err)
	}
	conn, _, err := c1.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	_, err = wire.RequestContext(context.Background(), conn, wire.Hello{Op: wire.OpSerial, Device: "1-1", Mode: wire.SerialRaw})
	var re *wire.RemoteError
	if !errors.As(err, &re) || !strings.Contains(re.Msg, "shared as USB/IP") {
		t.Fatalf("got %v", err)
	}
}

func TestSerialOpenFailureIsReported(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	host.noPort.Store(true)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	conn, _, err := c1.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	_, err = wire.RequestContext(context.Background(), conn, wire.Hello{Op: wire.OpSerial, Device: "1-1", Mode: wire.SerialRaw})
	var re *wire.RemoteError
	if !errors.As(err, &re) || !strings.Contains(re.Msg, "no serial port") {
		t.Fatalf("got %v", err)
	}
}

func TestSwitchingModeEndsSessionsAndRebinds(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	addr := attachSerial(t, c1, "srv", "10c4:ea60:AAA")
	conn, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn.Write([]byte("x"))
	readN(t, conn, 1)
	// Back to USB/IP: the serial session ends and the device is prepared for export.
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeUSBIP, 0); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "serial session ended", func() bool { return len(srv.d.Sessions()) == 0 && host.opened.Load() == 0 })
	if host.preparedCount("1-1") == 0 {
		t.Fatal("device not prepared for USB/IP after switching back")
	}
	if sh := srv.d.Store.Get().Shares[0]; sh.Mode != "" || sh.Baud != 0 {
		t.Fatalf("share %+v", sh)
	}
	// A plain re-share (no mode) keeps the mode of an existing share.
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 9600); err != nil {
		t.Fatal(err)
	}
	if _, err := srv.d.ShareMode("10c4:ea60", []string{"cli1"}, "", 0); err != nil {
		t.Fatal(err)
	}
	if sh := srv.d.Store.Get().Shares[0]; sh.Mode != config.ModeSerial || sh.Baud != 9600 {
		t.Fatalf("mode lost on an allow list change: %+v", sh)
	}
}

func TestChangingModeAloneKeepsAllowList(t *testing.T) {
	srv := startNode(t, "ser", "", "127.0.0.1:0", newSerialHost(), nil)
	if _, err := srv.d.ShareMode("10c4:ea60", []string{"alice"}, config.ModeUSBIP, 0); err != nil {
		t.Fatal(err)
	}
	if _, err := srv.d.ShareWith("10c4:ea60", ShareOpts{KeepAllow: true, Mode: config.ModeSerial}); err != nil {
		t.Fatal(err)
	}
	sh := srv.d.Store.Get().Shares[0]
	if sh.Mode != config.ModeSerial || len(sh.Allow) != 1 || sh.Allow[0] != "alice" {
		t.Fatalf("share %+v", sh)
	}
	// Without KeepAllow a new list replaces the old one, as it always did.
	if _, err := srv.d.ShareWith("10c4:ea60", ShareOpts{Allow: []string{"bob"}}); err != nil {
		t.Fatal(err)
	}
	if sh := srv.d.Store.Get().Shares[0]; len(sh.Allow) != 1 || sh.Allow[0] != "bob" || sh.Mode != config.ModeSerial {
		t.Fatalf("share %+v", sh)
	}
}

func TestSerialModeNeedsSerialHostAndValidMode(t *testing.T) {
	srv := startNode(t, "plain", "", "127.0.0.1:0", newFakeHost(), nil)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err == nil || !strings.Contains(err.Error(), "not supported") {
		t.Fatalf("got %v", err)
	}
	srv2 := startNode(t, "ser", "", "127.0.0.1:0", newSerialHost(), nil)
	if _, err := srv2.d.ShareMode("10c4:ea60", nil, "bogus", 0); err == nil {
		t.Fatal("bogus mode accepted")
	}
	if _, err := srv2.d.ShareMode("10c4:ea60", nil, config.ModeSerial, -5); err == nil {
		t.Fatal("negative baud accepted")
	}
}

func TestUnshareEndsSerialSession(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	addr := attachSerial(t, c1, "srv", "10c4:ea60:AAA")
	conn, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn.Write([]byte("x"))
	readN(t, conn, 1)
	if err := srv.d.Unshare("10c4:ea60"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "session ended", func() bool { return len(srv.d.Sessions()) == 0 && host.opened.Load() == 0 })
}

func TestReconcileReleasesSerialDeviceBoundByAnOldRun(t *testing.T) {
	host := newSerialHost()
	srv := startNode(t, "srv", "", "127.0.0.1:0", host, nil)
	srv.d.Store.Update(func(c *config.Config) error {
		c.Shares = append(c.Shares, config.Share{Device: "10c4:ea60:AAA", Mode: config.ModeSerial})
		return nil
	})
	waitFor(t, "release", func() bool { return len(host.releasedList()) > 0 })
}

func serialHello(t *testing.T, n *node, busid string) (*wire.RemoteError, error) {
	t.Helper()
	conn, _, err := n.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	_, err = wire.RequestContext(context.Background(), conn, wire.Hello{Op: wire.OpSerial, Device: busid, Mode: wire.SerialRaw})
	var re *wire.RemoteError
	errors.As(err, &re)
	return re, err
}

func TestSerialRefusalsDoNotLeakLocalDetail(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	host.noPort.Store(true)
	re, err := serialHello(t, c1, "1-1")
	if re == nil || strings.Contains(re.Msg, secretPath) || strings.Contains(re.Msg, "/dev") || !strings.Contains(re.Msg, "no serial port") {
		t.Fatalf("no port: %v", err)
	}
	host.noPort.Store(false)
	host.openErr.Store(true)
	re, err = serialHello(t, c1, "1-1")
	if re == nil || strings.Contains(re.Msg, secretPath) || strings.Contains(re.Msg, "permission") {
		t.Fatalf("open error: %v", err)
	}
}

func TestSerialShareRefusedForADeviceWithNoPort(t *testing.T) {
	host := newSerialHost()
	srv := startNode(t, "ser", "", "127.0.0.1:0", host, nil)
	// 1-2 (a stick, not an adapter) has no tty: refuse, and leave it alone.
	_, err := srv.d.ShareMode("46f4:0001", nil, config.ModeSerial, 0)
	if err == nil || !strings.Contains(err.Error(), "serial adapter") {
		t.Fatalf("got %v", err)
	}
	if len(srv.d.Store.Get().Shares) != 0 {
		t.Fatal("a refused share was stored")
	}
	// It can still be shared over USB/IP.
	if _, err := srv.d.ShareMode("46f4:0001", nil, config.ModeUSBIP, 0); err != nil {
		t.Fatal(err)
	}
	// An adapter that has no port right now (bound to usbip-host) is allowed.
	host.noPort.Store(true)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatalf("an adapter without a port yet was refused: %v", err)
	}
}

func TestSerialShareSurvivesAFailedRelease(t *testing.T) {
	host := newSerialHost()
	host.relErr.Store(true)
	srv := startNode(t, "ser", "", "127.0.0.1:0", host, nil)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatalf("a failed release was reported as a failed share: %v", err)
	}
	if sh := srv.d.Store.Get().Shares; len(sh) != 1 || !sh[0].Serial() {
		t.Fatalf("shares %+v", sh)
	}
	// The reconcile loop keeps trying to release it.
	n := len(host.releasedList())
	waitFor(t, "another release attempt", func() bool { return len(host.releasedList()) > n })
}

func TestSerialSessionShowsAsInUse(t *testing.T) {
	_, srv, c1, c2 := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	addr := attachSerial(t, c1, "srv", "10c4:ea60:AAA")
	conn, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn.Write([]byte("x"))
	readN(t, conn, 1)
	mine, _ := c1.d.RemoteList(context.Background(), "srv")
	other, _ := c2.d.RemoteList(context.Background(), "srv")
	if len(mine) != 1 || !mine[0].InUse || mine[0].InUseBy != "you" || mine[0].Mode != wire.ModeSerial {
		t.Fatalf("holder sees %+v", mine)
	}
	if len(other) != 1 || !other[0].InUse || other[0].InUseBy != "another node" {
		t.Fatalf("other node sees %+v", other)
	}
}

// A peer that goes away while its request waits for the port must not keep
// the session (and the device) for the whole wait.
func TestSerialPeerGoingAwayEndsTheWait(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	host.waitFor = 20 * time.Second
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	host.noPort.Store(true)
	conn, _, err := c1.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	if err := wire.WriteLine(conn, wire.Hello{V: wire.ProtocolVersion, Op: wire.OpSerial, Device: "1-1", Mode: wire.SerialRaw}); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "the request to wait for the port", func() bool { return len(srv.d.Sessions()) == 1 })
	hardClose(conn)
	deadline := time.Now().Add(3 * time.Second)
	for len(srv.d.Sessions()) != 0 {
		if time.Now().After(deadline) {
			t.Fatal("the session was kept after the peer went away")
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// An early byte followed by a close, before the port is open, must still
// end the wait.
func TestSerialEarlyByteThenCloseEndsTheWait(t *testing.T) {
	host, srv, c1, _ := serialTrio(t)
	host.waitFor = 20 * time.Second
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	host.noPort.Store(true)
	conn, _, err := c1.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	wire.WriteLine(conn, wire.Hello{V: wire.ProtocolVersion, Op: wire.OpSerial, Device: "1-1", Mode: wire.SerialRaw})
	waitFor(t, "the request to wait for the port", func() bool { return len(srv.d.Sessions()) == 1 })
	conn.Write([]byte{0x41})
	time.Sleep(100 * time.Millisecond)
	hardClose(conn)
	deadline := time.Now().Add(3 * time.Second)
	for len(srv.d.Sessions()) != 0 {
		if time.Now().After(deadline) {
			t.Fatal("the close after an early byte was missed")
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// Bytes a peer sends before the port is open are not lost.
func TestSerialEarlyBytesAreDelivered(t *testing.T) {
	_, srv, c1, _ := serialTrio(t)
	if _, err := srv.d.ShareMode("10c4:ea60", nil, config.ModeSerial, 0); err != nil {
		t.Fatal(err)
	}
	conn, _, err := c1.d.dialPeer(context.Background(), "srv")
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	// The hello and the first data in one go, as a fast client might.
	b, _ := json.Marshal(wire.Hello{V: wire.ProtocolVersion, Op: wire.OpSerial, Device: "1-1", Mode: wire.SerialRaw})
	conn.Write(append(append(b, '\n'), []byte("early")...))
	var rep wire.Reply
	if err := wire.ReadLine(conn, &rep); err != nil || !rep.OK {
		t.Fatalf("reply %+v %v", rep, err)
	}
	if got := readN(t, conn, 5); string(got) != "early" {
		t.Fatalf("echo %q", got)
	}
}

func TestSerialLikely(t *testing.T) {
	for _, c := range []struct {
		vid, class string
		want       bool
	}{
		{"10c4", "vendor", true}, {"1A86", "vendor", true}, {"0403", "vendor", true},
		{"303a", "comms", true}, {"046d", "hid", false}, {"1234", "vendor", false}, {"10c4", "", false},
	} {
		if got := SerialLikely(c.vid, c.class); got != c.want {
			t.Errorf("%s %s: got %v", c.vid, c.class, got)
		}
	}
}
