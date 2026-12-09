//go:build linux

package serialport

import (
	"fmt"
	"os"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// openPty returns the master side and the slave's path.
func openPty(t *testing.T) (*os.File, string) {
	t.Helper()
	m, err := os.OpenFile("/dev/ptmx", os.O_RDWR|unix.O_NOCTTY, 0)
	if err != nil {
		t.Skipf("no /dev/ptmx: %v", err)
	}
	t.Cleanup(func() { m.Close() })
	fd := int(m.Fd())
	if err := unix.IoctlSetPointerInt(fd, unix.TIOCSPTLCK, 0); err != nil {
		t.Skipf("unlockpt: %v", err)
	}
	n, err := unix.IoctlGetInt(fd, unix.TIOCGPTN)
	if err != nil {
		t.Skipf("ptsname: %v", err)
	}
	return m, fmt.Sprintf("/dev/pts/%d", n)
}

func TestOpenRawReadWrite(t *testing.T) {
	m, slave := openPty(t)
	p, err := Open(slave)
	if err != nil {
		t.Skipf("cannot open the pty slave: %v", err)
	}
	defer p.Close()
	// Raw: bytes that a cooked tty would change pass untouched, both ways.
	want := []byte{0x00, 0x03, 0x04, '\r', '\n', 0x11, 0x13, 0x7f, 0xff, 'x'}
	if _, err := m.Write(want); err != nil {
		t.Fatal(err)
	}
	got := make([]byte, 0, len(want))
	buf := make([]byte, 64)
	deadline := time.Now().Add(2 * time.Second)
	for len(got) < len(want) && time.Now().Before(deadline) {
		n, err := p.Read(buf)
		if err != nil {
			t.Fatal(err)
		}
		got = append(got, buf[:n]...)
	}
	if string(got) != string(want) {
		t.Fatalf("read % x, want % x", got, want)
	}
	if _, err := p.Write(want); err != nil {
		t.Fatal(err)
	}
	back := make([]byte, 0, len(want))
	m.SetReadDeadline(time.Now().Add(2 * time.Second))
	for len(back) < len(want) {
		n, err := m.Read(buf)
		if err != nil {
			t.Fatalf("master read: %v (got % x)", err, back)
		}
		back = append(back, buf[:n]...)
	}
	if string(back) != string(want) {
		t.Fatalf("master read % x, want % x", back, want)
	}
}

func TestSetLineAppliesFormatAndRate(t *testing.T) {
	m, slave := openPty(t)
	p, err := Open(slave)
	if err != nil {
		t.Skipf("cannot open the pty slave: %v", err)
	}
	defer p.Close()
	fd := int(m.Fd()) // the master shows the slave's termios
	get := func() *unix.Termios {
		t.Helper()
		tt, err := unix.IoctlGetTermios(fd, unix.TCGETS2)
		if err != nil {
			t.Fatal(err)
		}
		return tt
	}
	// A pty keeps 8N1 whatever is asked, so only the rate is checked on it
	// (the format is checked on the flags themselves in TestCflagFor).
	if err := p.SetLine(Line{Baud: 9600, DataBits: 8, Parity: ParityNone, StopBits: Stop1}); err != nil {
		t.Fatal(err)
	}
	if c := get().Cflag; c&unix.CBAUD != unix.B9600 {
		t.Fatalf("9600: cflag %#o", c)
	}
	if err := p.SetLine(Line{Baud: 57600, DataBits: 8, Parity: ParityNone, StopBits: Stop1}); err != nil {
		t.Fatal(err)
	}
	if c := get().Cflag; c&unix.CBAUD != unix.B57600 {
		t.Fatalf("57600: cflag %#o", c)
	}
	if err := p.SetLine(Line{Baud: 12345, DataBits: 8, Parity: ParityNone, StopBits: Stop1}); err != nil {
		t.Fatal(err)
	}
	if tt := get(); tt.Cflag&unix.CBAUD != unix.BOTHER || tt.Ospeed != 12345 {
		t.Fatalf("12345: cflag %#o ospeed %d", tt.Cflag, tt.Ospeed)
	}
	if err := p.SetLine(Line{Baud: 115200, DataBits: 8, Parity: ParityNone, StopBits: Stop15}); err == nil {
		t.Fatal("1.5 stop bits should be refused on Linux")
	}
	if err := p.SetLine(Line{Baud: 0, DataBits: 8, Parity: ParityNone, StopBits: Stop1}); err == nil {
		t.Fatal("baud 0 accepted")
	}
}

func TestCflagFor(t *testing.T) {
	const keep = unix.CREAD | unix.CLOCAL
	for _, c := range []struct {
		name string
		l    Line
		set  uint32 // bits that must be set
		clr  uint32 // bits that must be clear
	}{
		{"9600 7E2", Line{9600, 7, ParityEven, Stop2}, unix.B9600 | unix.CS7 | unix.PARENB | unix.CSTOPB, unix.PARODD | unix.CMSPAR},
		{"57600 8O1", Line{57600, 8, ParityOdd, Stop1}, unix.B57600 | unix.CS8 | unix.PARENB | unix.PARODD, unix.CSTOPB | unix.CMSPAR},
		{"115200 8N1", DefaultLine, unix.B115200 | unix.CS8, unix.PARENB | unix.PARODD | unix.CSTOPB | unix.CMSPAR},
		{"mark", Line{115200, 8, ParityMark, Stop1}, unix.PARENB | unix.PARODD | unix.CMSPAR, 0},
		{"space", Line{115200, 8, ParitySpace, Stop1}, unix.PARENB | unix.CMSPAR, unix.PARODD},
		{"5 bits", Line{9600, 5, ParityNone, Stop1}, unix.CS5, unix.CSTOPB},
		{"custom rate", Line{12345, 8, ParityNone, Stop1}, unix.BOTHER, 0},
	} {
		// Start from the opposite settings and other flags that must survive.
		old := uint32(unix.B38400|unix.CS6|unix.PARENB|unix.PARODD|unix.CSTOPB|unix.CMSPAR) | keep
		got := cflagFor(old, c.l)
		if got&c.set != c.set || got&c.clr != 0 || got&keep != keep {
			t.Errorf("%s: cflag %#o", c.name, got)
		}
		if c.l.Baud == 115200 && got&unix.CBAUD != unix.B115200 {
			t.Errorf("%s: rate bits %#o", c.name, got&unix.CBAUD)
		}
	}
}

func TestTermiosBaudAndTolerance(t *testing.T) {
	if got := termiosBaud(unix.B57600, 0); got != 57600 {
		t.Errorf("B57600: %d", got)
	}
	if got := termiosBaud(unix.BOTHER, 12345); got != 12345 {
		t.Errorf("BOTHER: %d", got)
	}
	if got := termiosBaud(0, 0); got != 0 {
		t.Errorf("B0: %d", got)
	}
	for _, c := range []struct {
		want, got uint32
		ok        bool
	}{
		{115200, 115200, true}, {115200, 115107, true}, {115200, 118000, true},
		{115200, 57600, false}, {115200, 0, false}, {9600, 38400, false},
	} {
		if baudClose(c.want, c.got) != c.ok {
			t.Errorf("baudClose(%d, %d) != %v", c.want, c.got, c.ok)
		}
	}
	if !sameFormat(unix.CS8|unix.CREAD, unix.CS8) || sameFormat(unix.CS7, unix.CS8) || sameFormat(unix.CS8|unix.PARENB, unix.CS8) {
		t.Error("sameFormat compares the wrong bits")
	}
}

func TestSetLineKeepsOldSettingsWhenRefused(t *testing.T) {
	_, slave := openPty(t)
	// Read the settings from the slave side, the one Open uses. Opened first:
	// Open takes the port exclusively.
	sfd, err := unix.Open(slave, unix.O_RDWR|unix.O_NOCTTY|unix.O_NONBLOCK, 0)
	if err != nil {
		t.Skipf("cannot open the pty slave: %v", err)
	}
	defer unix.Close(sfd)
	p, err := Open(slave)
	if err != nil {
		t.Skipf("cannot open the pty slave: %v", err)
	}
	defer p.Close()
	// A pty forces 8N1: asking for 7E2 reads back different, so SetLine must
	// fail and leave the old rate in force.
	if err := p.SetLine(Line{Baud: 9600, DataBits: 8, Parity: ParityNone, StopBits: Stop1}); err != nil {
		t.Fatal(err)
	}
	if err := p.SetLine(Line{Baud: 57600, DataBits: 7, Parity: ParityEven, StopBits: Stop2}); err == nil {
		t.Skip("SKIPPED, nothing tested: this pty accepted 7E2, so there was no refusal to roll back")
	}
	tt, err := unix.IoctlGetTermios(sfd, unix.TCGETS2)
	if err != nil {
		t.Fatal(err)
	}
	if termiosBaud(tt.Cflag, tt.Ospeed) != 9600 {
		t.Fatalf("rate after a refused change: %d, want 9600", termiosBaud(tt.Cflag, tt.Ospeed))
	}
}

func TestCloseEndsBlockedRead(t *testing.T) {
	_, slave := openPty(t)
	p, err := Open(slave)
	if err != nil {
		t.Skipf("cannot open the pty slave: %v", err)
	}
	// Close must end a Read that is waiting for data.
	done := make(chan error, 1)
	go func() {
		_, err := p.Read(make([]byte, 8))
		done <- err
	}()
	time.Sleep(100 * time.Millisecond)
	p.Close()
	select {
	case err := <-done:
		if err == nil {
			t.Fatal("Read returned no error after Close")
		}
	case <-time.After(2 * time.Second):
		t.Fatal("Close did not end the Read")
	}
}

func TestModemFromTIOCM(t *testing.T) {
	v := unix.TIOCM_CTS | unix.TIOCM_DSR | unix.TIOCM_CD | unix.TIOCM_DTR
	if got := modemFromTIOCM(v); got != ModemCTS|ModemDSR|ModemDCD {
		t.Fatalf("got %#x", got)
	}
	if got := modemFromTIOCM(unix.TIOCM_RI); got != ModemRI {
		t.Fatalf("got %#x", got)
	}
}

func TestBaudTableCoversStandardRates(t *testing.T) {
	for _, r := range []uint32{9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1000000, 4000000} {
		if _, ok := baudConst[r]; !ok {
			t.Errorf("no constant for %d", r)
		}
	}
}
