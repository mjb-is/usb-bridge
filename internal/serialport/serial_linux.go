//go:build linux

package serialport

import (
	"errors"
	"fmt"
	"os"
	"time"

	"golang.org/x/sys/unix"
)

// baudConst maps standard rates to the termios speed constants.
var baudConst = map[uint32]uint32{
	50: unix.B50, 75: unix.B75, 110: unix.B110, 134: unix.B134, 150: unix.B150, 200: unix.B200,
	300: unix.B300, 600: unix.B600, 1200: unix.B1200, 1800: unix.B1800, 2400: unix.B2400,
	4800: unix.B4800, 9600: unix.B9600, 19200: unix.B19200, 38400: unix.B38400, 57600: unix.B57600,
	115200: unix.B115200, 230400: unix.B230400, 460800: unix.B460800, 500000: unix.B500000,
	576000: unix.B576000, 921600: unix.B921600, 1000000: unix.B1000000, 1152000: unix.B1152000,
	1500000: unix.B1500000, 2000000: unix.B2000000, 2500000: unix.B2500000, 3000000: unix.B3000000,
	3500000: unix.B3500000, 4000000: unix.B4000000,
}

type linuxPort struct {
	f  *os.File
	rc interface{ Control(func(fd uintptr)) error }
}

// Open opens a tty such as /dev/ttyUSB0 or /dev/ttyACM0 for exclusive use,
// as raw bytes at 115200 8N1. Opening raises DTR and RTS, as it does for any
// program that opens a serial port.
func Open(path string) (Port, error) {
	fd, err := unix.Open(path, unix.O_RDWR|unix.O_NOCTTY|unix.O_NONBLOCK|unix.O_CLOEXEC, 0)
	if err != nil {
		return nil, &os.PathError{Op: "open", Path: path, Err: err}
	}
	if err := unix.IoctlSetInt(fd, unix.TIOCEXCL, 0); err != nil {
		unix.Close(fd)
		return nil, fmt.Errorf("%s: cannot get exclusive use: %w", path, err)
	}
	f := os.NewFile(uintptr(fd), path)
	rc, err := f.SyscallConn()
	if err != nil {
		f.Close()
		return nil, err
	}
	p := &linuxPort{f: f, rc: rc}
	if err := p.raw(); err != nil {
		f.Close()
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return p, nil
}

func (p *linuxPort) ctl(fn func(fd int) error) error {
	var ferr error
	if err := p.rc.Control(func(fd uintptr) { ferr = fn(int(fd)) }); err != nil {
		return err
	}
	return ferr
}

// raw puts the line in raw mode: no echo, no translation, no flow control.
func (p *linuxPort) raw() error {
	return p.ctl(func(fd int) error {
		t, err := unix.IoctlGetTermios(fd, unix.TCGETS2)
		if err != nil {
			return err
		}
		t.Iflag &^= unix.IGNBRK | unix.BRKINT | unix.PARMRK | unix.ISTRIP | unix.INLCR | unix.IGNCR | unix.ICRNL | unix.IXON | unix.IXOFF | unix.IXANY
		t.Oflag &^= unix.OPOST
		t.Lflag &^= unix.ECHO | unix.ECHONL | unix.ICANON | unix.ISIG | unix.IEXTEN
		t.Cflag &^= unix.CSIZE | unix.PARENB | unix.CSTOPB | unix.CRTSCTS | unix.CBAUD | unix.CMSPAR | unix.PARODD
		t.Cflag |= unix.CS8 | unix.CREAD | unix.CLOCAL | baudConst[DefaultLine.Baud]
		t.Ispeed, t.Ospeed = DefaultLine.Baud, DefaultLine.Baud
		t.Cc[unix.VMIN], t.Cc[unix.VTIME] = 1, 0
		return unix.IoctlSetTermios(fd, unix.TCSETS2, t)
	})
}

// cflagFor returns the control flags for line settings, keeping the other
// bits of old.
func cflagFor(old uint32, l Line) uint32 {
	c := old &^ (unix.CSIZE | unix.PARENB | unix.PARODD | unix.CMSPAR | unix.CSTOPB | unix.CBAUD)
	// A standard rate uses its B constant, so programs that read the
	// settings with the older ioctl see it; others need BOTHER.
	if b, ok := baudConst[l.Baud]; ok {
		c |= b
	} else {
		c |= unix.BOTHER
	}
	switch l.DataBits {
	case 5:
		c |= unix.CS5
	case 6:
		c |= unix.CS6
	case 7:
		c |= unix.CS7
	default:
		c |= unix.CS8
	}
	switch l.Parity {
	case ParityOdd:
		c |= unix.PARENB | unix.PARODD
	case ParityEven:
		c |= unix.PARENB
	case ParityMark:
		c |= unix.PARENB | unix.PARODD | unix.CMSPAR
	case ParitySpace:
		c |= unix.PARENB | unix.CMSPAR
	}
	if l.StopBits == Stop2 {
		c |= unix.CSTOPB
	}
	return c
}

func (p *linuxPort) SetLine(l Line) error {
	if err := l.Validate(); err != nil {
		return err
	}
	if l.StopBits == Stop15 {
		return errors.New("1.5 stop bits are not supported on Linux")
	}
	return p.ctl(func(fd int) error {
		t, err := unix.IoctlGetTermios(fd, unix.TCGETS2)
		if err != nil {
			return err
		}
		old := *t
		t.Cflag = cflagFor(t.Cflag, l)
		t.Ispeed, t.Ospeed = l.Baud, l.Baud
		if err := unix.IoctlSetTermios(fd, unix.TCSETS2, t); err != nil {
			return err
		}
		// The kernel may accept the call and keep other settings (a USB
		// adapter that cannot do the rate or the format): read back and
		// compare. On a mismatch the old settings are put back, so what the
		// client is told matches what the hardware runs.
		got, err := unix.IoctlGetTermios(fd, unix.TCGETS2)
		if err != nil {
			return err
		}
		if !sameFormat(got.Cflag, t.Cflag) || !baudClose(l.Baud, termiosBaud(got.Cflag, got.Ospeed)) {
			unix.IoctlSetTermios(fd, unix.TCSETS2, &old)
			return errors.New("the adapter did not accept these settings")
		}
		return nil
	})
}

const formatMask = unix.CSIZE | unix.PARENB | unix.PARODD | unix.CMSPAR | unix.CSTOPB

// sameFormat compares data bits, parity and stop bits of two control flags.
func sameFormat(a, b uint32) bool { return a&formatMask == b&formatMask }

// termiosBaud is the rate a termios2 describes: the speed field for a custom
// rate, else the rate of the B constant (0 when unknown).
func termiosBaud(cflag, ospeed uint32) uint32 {
	c := cflag & unix.CBAUD
	if c == unix.BOTHER {
		return ospeed
	}
	for r, b := range baudConst {
		if b == c {
			return r
		}
	}
	return 0
}

// baudClose accepts the rate asked for or one within 3 percent of it: USB
// adapters divide a clock and round.
func baudClose(want, got uint32) bool {
	if got == 0 {
		return false
	}
	d := int64(want) - int64(got)
	if d < 0 {
		d = -d
	}
	return d*100 <= int64(want)*3
}

func (p *linuxPort) modemBits(bit int, on bool) error {
	return p.ctl(func(fd int) error {
		req := uint(unix.TIOCMBIC)
		if on {
			req = unix.TIOCMBIS
		}
		return unix.IoctlSetPointerInt(fd, req, bit)
	})
}

func (p *linuxPort) SetDTR(on bool) error { return p.modemBits(unix.TIOCM_DTR, on) }
func (p *linuxPort) SetRTS(on bool) error { return p.modemBits(unix.TIOCM_RTS, on) }

func (p *linuxPort) SetBreak(on bool) error {
	return p.ctl(func(fd int) error {
		req := uint(unix.TIOCCBRK)
		if on {
			req = unix.TIOCSBRK
		}
		return unix.IoctlSetInt(fd, req, 0)
	})
}

func (p *linuxPort) Modem() (uint8, error) {
	var st uint8
	err := p.ctl(func(fd int) error {
		v, err := unix.IoctlGetInt(fd, unix.TIOCMGET)
		if err != nil {
			return err
		}
		st = modemFromTIOCM(v)
		return nil
	})
	return st, err
}

// modemFromTIOCM converts Linux TIOCM bits to the RFC 2217 layout.
func modemFromTIOCM(v int) uint8 {
	var st uint8
	if v&unix.TIOCM_CTS != 0 {
		st |= ModemCTS
	}
	if v&unix.TIOCM_DSR != 0 {
		st |= ModemDSR
	}
	if v&unix.TIOCM_RI != 0 {
		st |= ModemRI
	}
	if v&unix.TIOCM_CD != 0 {
		st |= ModemDCD
	}
	return st
}

func (p *linuxPort) Purge(rx, tx bool) error {
	q := -1
	switch {
	case rx && tx:
		q = unix.TCIOFLUSH
	case rx:
		q = unix.TCIFLUSH
	case tx:
		q = unix.TCOFLUSH
	}
	if q < 0 {
		return nil
	}
	return p.ctl(func(fd int) error { return unix.IoctlSetInt(fd, unix.TCFLSH, q) })
}

func (p *linuxPort) Read(b []byte) (int, error) { return p.f.Read(b) }

func (p *linuxPort) Write(b []byte) (int, error) {
	p.f.SetWriteDeadline(time.Now().Add(WriteTimeout))
	return p.f.Write(b)
}

func (p *linuxPort) Close() error { return p.f.Close() }
