package rfc2217

import (
	"bytes"
	"errors"
	"io"
	"net"
	"sync"
	"testing"
	"time"

	"github.com/mjb-is/usb-bridge/internal/serialport"
)

// fakePort is an in-memory serial port.
type fakePort struct {
	mu       sync.Mutex
	rx       chan []byte // bytes the "adapter" sends to us
	closed   chan struct{}
	once     sync.Once
	written  bytes.Buffer
	line     serialport.Line
	dtr, rts bool
	brk      bool
	modem    uint8
	purged   []bool
	rejectHz uint32 // SetLine fails for this baud rate
}

func newFake() *fakePort {
	return &fakePort{rx: make(chan []byte, 16), closed: make(chan struct{}), line: serialport.DefaultLine, dtr: true, rts: true}
}

func (f *fakePort) Read(b []byte) (int, error) {
	select {
	case d := <-f.rx:
		return copy(b, d), nil
	case <-f.closed:
		return 0, io.ErrClosedPipe
	}
}

func (f *fakePort) Write(b []byte) (int, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.written.Write(b)
	return len(b), nil
}

func (f *fakePort) Close() error { f.once.Do(func() { close(f.closed) }); return nil }

func (f *fakePort) SetLine(l serialport.Line) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	if l.Baud == f.rejectHz {
		return errors.New("rejected")
	}
	if err := l.Validate(); err != nil {
		return err
	}
	f.line = l
	return nil
}
func (f *fakePort) SetDTR(on bool) error   { f.mu.Lock(); f.dtr = on; f.mu.Unlock(); return nil }
func (f *fakePort) SetRTS(on bool) error   { f.mu.Lock(); f.rts = on; f.mu.Unlock(); return nil }
func (f *fakePort) SetBreak(on bool) error { f.mu.Lock(); f.brk = on; f.mu.Unlock(); return nil }
func (f *fakePort) Modem() (uint8, error)  { f.mu.Lock(); defer f.mu.Unlock(); return f.modem, nil }
func (f *fakePort) Purge(rx, tx bool) error {
	f.mu.Lock()
	f.purged = []bool{rx, tx}
	f.mu.Unlock()
	return nil
}
func (f *fakePort) setModem(m uint8) { f.mu.Lock(); f.modem = m; f.mu.Unlock() }
func (f *fakePort) got() (string, serialport.Line, bool, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.written.String(), f.line, f.dtr, f.rts
}

type rig struct {
	t    *testing.T
	c    net.Conn
	port *fakePort
	done chan error
}

func start(t *testing.T) *rig {
	t.Helper()
	cl, sv := net.Pipe()
	p := newFake()
	r := &rig{t: t, c: cl, port: p, done: make(chan error, 1)}
	go func() { r.done <- Serve(sv, p, func() { sv.Close() }) }()
	t.Cleanup(func() { cl.Close(); p.Close() })
	return r
}

func (r *rig) send(b ...byte) {
	r.t.Helper()
	r.c.SetWriteDeadline(time.Now().Add(2 * time.Second))
	if _, err := r.c.Write(b); err != nil {
		r.t.Fatalf("write: %v", err)
	}
}

func (r *rig) read(n int) []byte {
	r.t.Helper()
	b := make([]byte, n)
	r.c.SetReadDeadline(time.Now().Add(2 * time.Second))
	if _, err := io.ReadFull(r.c, b); err != nil {
		r.t.Fatalf("read %d bytes: %v", n, err)
	}
	return b
}

func sbMsg(cmd byte, data ...byte) []byte {
	b := []byte{iac, sb, optComPort, cmd}
	b = escape(b, data)
	return append(b, iac, se)
}

// negotiate does what pyserial does at open and returns once all is agreed.
func (r *rig) negotiate() {
	r.t.Helper()
	r.send(iac, will, optBinary, iac, do, optBinary, iac, do, optComPort, iac, will, optSGA)
	// Expected answers, in order: DO BINARY, WILL BINARY, WILL COM, then the
	// modem state, then DO SGA.
	got := r.read(3 + 3 + 3 + 7 + 3)
	want := []byte{iac, do, optBinary, iac, will, optBinary, iac, will, optComPort,
		iac, sb, optComPort, cModemState + replyOffset, 0, iac, se, iac, do, optSGA}
	if !bytes.Equal(got, want) {
		r.t.Fatalf("negotiation answers % x, want % x", got, want)
	}
}

func TestNegotiationAndModemStateOnAgree(t *testing.T) {
	r := start(t)
	r.negotiate()
}

func TestUnsupportedOptionRefusedOnce(t *testing.T) {
	r := start(t)
	r.send(iac, will, 24) // terminal type
	if got := r.read(3); !bytes.Equal(got, []byte{iac, dont, 24}) {
		t.Fatalf("got % x", got)
	}
	r.send(iac, will, 24, iac, do, 1)
	// Second request for 24 is silent; DO ECHO is refused with WONT.
	if got := r.read(3); !bytes.Equal(got, []byte{iac, wont, 1}) {
		t.Fatalf("got % x", got)
	}
}

func TestDataBothWaysEveryByteValue(t *testing.T) {
	r := start(t)
	r.negotiate()
	all := make([]byte, 256)
	for i := range all {
		all[i] = byte(i)
	}
	// Client to port: 0xFF doubled on the wire.
	r.send(escape(nil, all)...)
	deadline := time.Now().Add(2 * time.Second)
	for {
		w, _, _, _ := r.port.got()
		if len(w) == 256 {
			if w != string(all) {
				t.Fatalf("port got % x", w)
			}
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("port got %d bytes", len(w))
		}
		time.Sleep(5 * time.Millisecond)
	}
	// Port to client: doubled again.
	r.port.rx <- all
	got := r.read(257)
	if want := escape(nil, all); !bytes.Equal(got, want) {
		t.Fatalf("stream got % x", got)
	}
}

func TestLineSettings(t *testing.T) {
	r := start(t)
	r.negotiate()
	r.send(sbMsg(cBaud, 0, 1, 0xc2, 0)...) // 115200 = 0x0001c200
	if got := r.read(10); !bytes.Equal(got, sbMsg(cBaud+replyOffset, 0, 1, 0xc2, 0)) {
		t.Fatalf("baud reply % x", got)
	}
	r.send(sbMsg(cBaud, 0, 0, 0x4b, 0)...) // 19200
	r.read(10)
	r.send(sbMsg(cDataSize, 7)...)
	r.read(7)
	r.send(sbMsg(cParity, 3)...) // even
	r.read(7)
	r.send(sbMsg(cStopSize, 2)...)
	if got := r.read(7); !bytes.Equal(got, sbMsg(cStopSize+replyOffset, 2)) {
		t.Fatalf("stop reply % x", got)
	}
	_, l, _, _ := r.port.got()
	want := serialport.Line{Baud: 19200, DataBits: 7, Parity: serialport.ParityEven, StopBits: serialport.Stop2}
	if l != want {
		t.Fatalf("line %v, want %v", l, want)
	}
	// 0 asks for the value in force.
	r.send(sbMsg(cBaud, 0, 0, 0, 0)...)
	if got := r.read(10); !bytes.Equal(got, sbMsg(cBaud+replyOffset, 0, 0, 0x4b, 0)) {
		t.Fatalf("baud query % x", got)
	}
}

func TestRefusedChangeAnswersWithValueInForce(t *testing.T) {
	r := start(t)
	r.negotiate()
	r.port.rejectHz = 12345
	r.send(sbMsg(cBaud, 0, 0, 0x30, 0x39)...) // 12345
	if got := r.read(10); !bytes.Equal(got, sbMsg(cBaud+replyOffset, 0, 1, 0xc2, 0)) {
		t.Fatalf("reply % x", got)
	}
}

func TestControlLines(t *testing.T) {
	r := start(t)
	r.negotiate()
	r.send(sbMsg(cControl, 9)...) // DTR off
	if got := r.read(7); !bytes.Equal(got, sbMsg(cControl+replyOffset, 9)) {
		t.Fatalf("% x", got)
	}
	r.send(sbMsg(cControl, 12)...) // RTS off
	r.read(7)
	_, _, dtr, rts := r.port.got()
	if dtr || rts {
		t.Fatalf("dtr %v rts %v, want both off", dtr, rts)
	}
	r.send(sbMsg(cControl, 8)...)
	r.read(7)
	r.send(sbMsg(cControl, 10)...) // ask RTS: still off
	if got := r.read(7); !bytes.Equal(got, sbMsg(cControl+replyOffset, 12)) {
		t.Fatalf("% x", got)
	}
	_, _, dtr, _ = r.port.got()
	if !dtr {
		t.Fatal("dtr should be on")
	}
	r.send(sbMsg(cControl, 5)...) // break on
	r.read(7)
	if !r.port.brk {
		t.Fatal("break should be on")
	}
	// Flow control stays none.
	r.send(sbMsg(cControl, 3)...) // ask for hardware
	if got := r.read(7); !bytes.Equal(got, sbMsg(cControl+replyOffset, 1)) {
		t.Fatalf("% x", got)
	}
}

func TestModemStateChange(t *testing.T) {
	r := start(t)
	r.negotiate()
	r.port.setModem(serialport.ModemCTS | serialport.ModemDSR)
	want := sbMsg(cModemState+replyOffset, 0x30|0x01|0x02)
	if got := r.read(len(want)); !bytes.Equal(got, want) {
		t.Fatalf("got % x, want % x", got, want)
	}
	// A poll answers with the state and no deltas.
	r.send(sbMsg(cModemState, 0)...)
	want = sbMsg(cModemState+replyOffset, 0x30)
	if got := r.read(len(want)); !bytes.Equal(got, want) {
		t.Fatalf("poll got % x, want % x", got, want)
	}
}

func TestSuspendHoldsData(t *testing.T) {
	r := start(t)
	r.negotiate()
	r.send(sbMsg(cSuspend)...)
	time.Sleep(50 * time.Millisecond)
	r.port.rx <- []byte("abc")
	r.c.SetReadDeadline(time.Now().Add(150 * time.Millisecond))
	var one [1]byte
	if n, err := r.c.Read(one[:]); n != 0 || err == nil {
		t.Fatalf("data arrived while suspended (n=%d)", n)
	}
	r.send(sbMsg(cResume)...)
	if got := r.read(3); string(got) != "abc" {
		t.Fatalf("after resume got %q", got)
	}
}

func TestPurgeAndSignature(t *testing.T) {
	r := start(t)
	r.negotiate()
	r.send(sbMsg(cPurge, 3)...)
	r.read(7)
	if p := r.port.purged; len(p) != 2 || !p[0] || !p[1] {
		t.Fatalf("purged %v", p)
	}
	r.send(sbMsg(cSignature)...)
	want := sbMsg(cSignature+replyOffset, []byte(signatureText)...)
	if got := r.read(len(want)); !bytes.Equal(got, want) {
		t.Fatalf("signature % x", got)
	}
}

func TestClientCloseEndsAndClosesPort(t *testing.T) {
	r := start(t)
	r.c.Close()
	select {
	case <-r.done:
	case <-time.After(2 * time.Second):
		t.Fatal("Serve did not return")
	}
	select {
	case <-r.port.closed:
	default:
		t.Fatal("port not closed")
	}
}

func TestPortErrorEnds(t *testing.T) {
	r := start(t)
	r.port.Close() // adapter unplugged
	select {
	case <-r.done:
	case <-time.After(2 * time.Second):
		t.Fatal("Serve did not return")
	}
}

func TestSplitIACAcrossReads(t *testing.T) {
	r := start(t)
	r.negotiate()
	r.send('a', iac)
	time.Sleep(20 * time.Millisecond)
	r.send(iac, 'b')
	deadline := time.Now().Add(2 * time.Second)
	for {
		w, _, _, _ := r.port.got()
		if w == "a\xffb" {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("port got %q", w)
		}
		time.Sleep(5 * time.Millisecond)
	}
}
