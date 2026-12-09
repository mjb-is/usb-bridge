//go:build linux

package serialport

import (
	"errors"
	"fmt"
	"os"
	"time"

	"golang.org/x/sys/unix"
)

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
		t.Cflag |= unix.CS8 | unix.CREAD | unix.CLOCAL | unix.BOTHER
		t.Ispeed, t.Ospeed = DefaultLine.Baud, DefaultLine.Baud
		t.Cc[unix.VMIN], t.Cc[unix.VTIME] = 1, 0
		return unix.IoctlSetTermios(fd, unix.TCSETS2, t)
	})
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
		t.Cflag &^= unix.CSIZE | unix.PARENB | unix.PARODD | unix.CMSPAR | unix.CSTOPB | unix.CBAUD
		t.Cflag |= unix.BOTHER
		switch l.DataBits {
		case 5:
			t.Cflag |= unix.CS5
		case 6:
			t.Cflag |= unix.CS6
		case 7:
			t.Cflag |= unix.CS7
		default:
			t.Cflag |= unix.CS8
		}
		switch l.Parity {
		case ParityOdd:
			t.Cflag |= unix.PARENB | unix.PARODD
		case ParityEven:
			t.Cflag |= unix.PARENB
		case ParityMark:
			t.Cflag |= unix.PARENB | unix.PARODD | unix.CMSPAR
		case ParitySpace:
			t.Cflag |= unix.PARENB | unix.CMSPAR
		}
		if l.StopBits == Stop2 {
			t.Cflag |= unix.CSTOPB
		}
		t.Ispeed, t.Ospeed = l.Baud, l.Baud
		if err := unix.IoctlSetTermios(fd, unix.TCSETS2, t); err != nil {
			return err
		}
		// The kernel may accept the call and keep other settings (a USB
		// adapter that cannot do the rate): read back and compare.
		got, err := unix.IoctlGetTermios(fd, unix.TCGETS2)
		if err != nil {
			return err
		}
		if got.Cflag&(unix.CSIZE|unix.PARENB|unix.PARODD|unix.CMSPAR|unix.CSTOPB) != t.Cflag&(unix.CSIZE|unix.PARENB|unix.PARODD|unix.CMSPAR|unix.CSTOPB) {
			return errors.New("the adapter did not accept these settings")
		}
		return nil
	})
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
