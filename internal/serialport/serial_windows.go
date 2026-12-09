//go:build windows

package serialport

import (
	"errors"
	"fmt"
	"io"
	"strings"
	"sync"
	"unsafe"

	"golang.org/x/sys/windows"
)

// DCB flag bits (the Flags field of windows.DCB).
const (
	dcbBinary     = 1 << 0
	dcbDtrControl = 4  // two bits, 1 = enable
	dcbRtsControl = 12 // two bits, 1 = enable
)

type winPort struct {
	h      windows.Handle
	closed chan struct{}
	once   sync.Once
	wg     sync.WaitGroup // reads and writes in progress
	mu     sync.Mutex     // protects the DCB read-modify-write
}

// Open opens a COM port ("COM3", or a full "\\.\COM12") for exclusive use as
// raw bytes at 115200 8N1.
func Open(path string) (Port, error) {
	if !strings.HasPrefix(path, `\\.\`) {
		path = `\\.\` + path
	}
	name, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return nil, err
	}
	h, err := windows.CreateFile(name, windows.GENERIC_READ|windows.GENERIC_WRITE, 0, nil,
		windows.OPEN_EXISTING, windows.FILE_ATTRIBUTE_NORMAL|windows.FILE_FLAG_OVERLAPPED, 0)
	if err != nil {
		return nil, fmt.Errorf("open %s: %w", path, err)
	}
	p := &winPort{h: h, closed: make(chan struct{})}
	// Reads wait for the first byte, then return when the line is quiet for 1 ms.
	to := windows.CommTimeouts{ReadIntervalTimeout: 1}
	if err := windows.SetCommTimeouts(h, &to); err != nil {
		windows.CloseHandle(h)
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	if err := p.SetLine(DefaultLine); err != nil {
		windows.CloseHandle(h)
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	windows.PurgeComm(h, windows.PURGE_RXCLEAR|windows.PURGE_TXCLEAR)
	p.SetDTR(true)
	p.SetRTS(true)
	return p, nil
}

func (p *winPort) SetLine(l Line) error {
	if err := l.Validate(); err != nil {
		return err
	}
	if l.StopBits == Stop15 && l.DataBits != 5 {
		return errors.New("1.5 stop bits need 5 data bits")
	}
	if l.StopBits == Stop2 && l.DataBits == 5 {
		return errors.New("2 stop bits need 6 to 8 data bits")
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	var dcb windows.DCB
	dcb.DCBlength = uint32(unsafe.Sizeof(dcb))
	if err := windows.GetCommState(p.h, &dcb); err != nil {
		return err
	}
	dcb.BaudRate = l.Baud
	dcb.ByteSize = l.DataBits
	// Binary mode, no flow control, DTR and RTS held by us.
	dcb.Flags = dcbBinary | 1<<dcbDtrControl | 1<<dcbRtsControl
	switch l.Parity {
	case ParityNone:
		dcb.Parity = 0
	case ParityOdd:
		dcb.Parity = 1
		dcb.Flags |= 1 << 1
	case ParityEven:
		dcb.Parity = 2
		dcb.Flags |= 1 << 1
	case ParityMark:
		dcb.Parity = 3
		dcb.Flags |= 1 << 1
	case ParitySpace:
		dcb.Parity = 4
		dcb.Flags |= 1 << 1
	}
	switch l.StopBits {
	case Stop2:
		dcb.StopBits = windows.TWOSTOPBITS
	case Stop15:
		dcb.StopBits = windows.ONE5STOPBITS
	default:
		dcb.StopBits = windows.ONESTOPBIT
	}
	return windows.SetCommState(p.h, &dcb)
}

func (p *winPort) esc(fn uint32) error { return windows.EscapeCommFunction(p.h, fn) }

func (p *winPort) SetDTR(on bool) error {
	if on {
		return p.esc(windows.SETDTR)
	}
	return p.esc(windows.CLRDTR)
}

func (p *winPort) SetRTS(on bool) error {
	if on {
		return p.esc(windows.SETRTS)
	}
	return p.esc(windows.CLRRTS)
}

func (p *winPort) SetBreak(on bool) error {
	if on {
		return p.esc(windows.SETBREAK)
	}
	return p.esc(windows.CLRBREAK)
}

// Modem returns the modem lines; Windows uses the same bit layout as RFC 2217.
func (p *winPort) Modem() (uint8, error) {
	var st uint32
	if err := windows.GetCommModemStatus(p.h, &st); err != nil {
		return 0, err
	}
	return uint8(st) & (ModemCTS | ModemDSR | ModemRI | ModemDCD), nil
}

func (p *winPort) Purge(rx, tx bool) error {
	var f uint32
	if rx {
		f |= windows.PURGE_RXABORT | windows.PURGE_RXCLEAR
	}
	if tx {
		f |= windows.PURGE_TXABORT | windows.PURGE_TXCLEAR
	}
	if f == 0 {
		return nil
	}
	return windows.PurgeComm(p.h, f)
}

// io runs one overlapped read or write and waits for it, for at most
// timeout milliseconds (INFINITE for none), or until the port is closed.
func (p *winPort) io(b []byte, write bool) (int, error) {
	select {
	case <-p.closed:
		return 0, io.ErrClosedPipe
	default:
	}
	p.wg.Add(1)
	defer p.wg.Done()
	ev, err := windows.CreateEvent(nil, 1, 0, nil)
	if err != nil {
		return 0, err
	}
	defer windows.CloseHandle(ev)
	ov := windows.Overlapped{HEvent: ev}
	var n uint32
	if write {
		err = windows.WriteFile(p.h, b, &n, &ov)
	} else {
		err = windows.ReadFile(p.h, b, &n, &ov)
	}
	if err == nil {
		return int(n), nil
	}
	if err != windows.ERROR_IO_PENDING {
		return 0, err
	}
	wait := uint32(windows.INFINITE)
	if write {
		wait = uint32(WriteTimeout.Milliseconds())
	}
	r, werr := windows.WaitForSingleObject(ev, wait)
	if werr != nil || r == uint32(windows.WAIT_TIMEOUT) {
		windows.CancelIoEx(p.h, &ov)
		windows.GetOverlappedResult(p.h, &ov, &n, true)
		if werr == nil {
			werr = errors.New("the adapter did not accept data in time")
		}
		return 0, werr
	}
	if err := windows.GetOverlappedResult(p.h, &ov, &n, true); err != nil {
		select {
		case <-p.closed:
			return 0, io.ErrClosedPipe
		default:
		}
		return int(n), err
	}
	return int(n), nil
}

func (p *winPort) Read(b []byte) (int, error) {
	for {
		n, err := p.io(b, false)
		if n == 0 && err == nil {
			select {
			case <-p.closed:
				return 0, io.ErrClosedPipe
			default:
			}
			continue // a read that returned no bytes: look again
		}
		return n, err
	}
}

func (p *winPort) Write(b []byte) (int, error) {
	total := 0
	for len(b) > 0 {
		n, err := p.io(b, true)
		total += n
		if err != nil {
			return total, err
		}
		b = b[n:]
	}
	return total, nil
}

// Close ends reads and writes in progress and releases the port.
func (p *winPort) Close() error {
	p.once.Do(func() {
		close(p.closed)
		windows.CancelIoEx(p.h, nil)
		p.wg.Wait()
		windows.CloseHandle(p.h)
	})
	return nil
}
