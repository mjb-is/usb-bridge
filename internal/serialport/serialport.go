// Package serialport opens the operating system's serial port for a USB
// serial adapter (a tty on Linux, a COM port on Windows) and lets a program
// change its line settings and modem lines. The daemon uses it to share an
// adapter as a network serial port.
package serialport

import (
	"errors"
	"fmt"
	"io"
	"time"
)

// Parity values follow RFC 2217 (SET-PARITY).
type Parity uint8

const (
	ParityNone  Parity = 1
	ParityOdd   Parity = 2
	ParityEven  Parity = 3
	ParityMark  Parity = 4
	ParitySpace Parity = 5
)

// Stop bit values follow RFC 2217 (SET-STOPSIZE).
const (
	Stop1  uint8 = 1
	Stop2  uint8 = 2
	Stop15 uint8 = 3
)

// Modem state bits, the layout RFC 2217 uses for MODEMSTATE (and the layout
// Windows uses for GetCommModemStatus).
const (
	ModemCTS uint8 = 0x10
	ModemDSR uint8 = 0x20
	ModemRI  uint8 = 0x40
	ModemDCD uint8 = 0x80
)

// WriteTimeout is how long a write may be blocked by the adapter before the
// port gives up and the connection ends.
const WriteTimeout = 60 * time.Second

// Line is a set of line settings.
type Line struct {
	Baud     uint32
	DataBits uint8 // 5 to 8
	Parity   Parity
	StopBits uint8 // Stop1, Stop2 or Stop15
}

// DefaultLine is what a plain socket client gets: 115200 8N1.
var DefaultLine = Line{Baud: 115200, DataBits: 8, Parity: ParityNone, StopBits: Stop1}

// String gives the usual short form, for example "115200 8N1".
func (l Line) String() string {
	p := map[Parity]string{ParityNone: "N", ParityOdd: "O", ParityEven: "E", ParityMark: "M", ParitySpace: "S"}[l.Parity]
	s := map[uint8]string{Stop1: "1", Stop2: "2", Stop15: "1.5"}[l.StopBits]
	return fmt.Sprintf("%d %d%s%s", l.Baud, l.DataBits, p, s)
}

// Validate checks that the settings are in range.
func (l Line) Validate() error {
	switch {
	case l.Baud == 0 || l.Baud > 4000000:
		return fmt.Errorf("baud rate %d out of range", l.Baud)
	case l.DataBits < 5 || l.DataBits > 8:
		return fmt.Errorf("%d data bits not supported", l.DataBits)
	case l.Parity < ParityNone || l.Parity > ParitySpace:
		return errors.New("unknown parity")
	case l.StopBits < Stop1 || l.StopBits > Stop15:
		return errors.New("unknown stop bits")
	}
	return nil
}

// Port is an open serial port. Read, Write and the control methods may be
// used from different goroutines. Close ends a Read or Write in progress.
type Port interface {
	io.ReadWriteCloser
	// SetLine applies line settings; it returns an error when the adapter or
	// driver does not accept them.
	SetLine(Line) error
	SetDTR(on bool) error
	SetRTS(on bool) error
	SetBreak(on bool) error
	// Modem returns the input modem lines (ModemCTS and friends).
	Modem() (uint8, error)
	// Purge discards data waiting in the receive and/or transmit buffer.
	Purge(rx, tx bool) error
}

// dcbFlags builds the Flags field of a Windows DCB: binary mode, parity
// checking when a parity is set, no flow control, and DTR and RTS held at the
// given levels (DTR_CONTROL_ENABLE and RTS_CONTROL_ENABLE are 1, DISABLE is
// 0), so that setting the line does not change them. It lives here, free of
// Windows calls, so it is tested on every platform.
func dcbFlags(parity Parity, dtr, rts bool) uint32 {
	f := uint32(1 << 0) // fBinary
	if parity != ParityNone {
		f |= 1 << 1 // fParity
	}
	if dtr {
		f |= 1 << 4
	}
	if rts {
		f |= 1 << 12
	}
	return f
}

// retryAborted decides whether an I/O call that Windows ended as aborted
// should be issued again: only a read that moved no data while the port is
// still open (a purge or a settings change aborts the read in progress). A
// write is never repeated: it may have gone out in part, and its timeout
// would start again.
func retryAborted(write, aborted, closing bool, n uint32) bool {
	return !write && aborted && !closing && n == 0
}

// ErrUnsupported is returned on platforms without serial support.
var ErrUnsupported = errors.New("serial ports are not supported on this platform")
