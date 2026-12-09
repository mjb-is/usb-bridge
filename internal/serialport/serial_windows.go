//go:build windows

package serialport

import (
	"errors"
	"fmt"
	"io"
	"strings"
	"sync"
	"sync/atomic"
	"unsafe"

	"golang.org/x/sys/windows"
)

// winPort is a COM port opened for overlapped I/O. Every call holds mu for
// reading while it uses the handle; Close sets closing, wakes the calls in
// progress through closeEv and CancelIoEx, then takes mu for writing, so the
// handle is only closed when no call is using it.
type winPort struct {
	h       windows.Handle
	closeEv windows.Handle // manual reset, set by Close
	closing atomic.Bool
	mu      sync.RWMutex
	closed  bool // under mu: the handle is gone
	once    sync.Once

	cmu      sync.Mutex // the DCB and the line levels
	dtr, rts bool       // the levels last set, kept across SetLine
}

// Open opens a COM port ("COM3", or a full "\\.\COM12") for exclusive use as
// raw bytes at 115200 8N1 with DTR and RTS raised.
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
	ev, err := windows.CreateEvent(nil, 1, 0, nil)
	if err != nil {
		windows.CloseHandle(h)
		return nil, err
	}
	p := &winPort{h: h, closeEv: ev, dtr: true, rts: true}
	fail := func(err error) (Port, error) {
		windows.CloseHandle(h)
		windows.CloseHandle(ev)
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	// Reads wait for the first byte, then return when the line is quiet for 1 ms.
	to := windows.CommTimeouts{ReadIntervalTimeout: 1}
	if err := windows.SetCommTimeouts(h, &to); err != nil {
		return fail(err)
	}
	if err := p.SetLine(DefaultLine); err != nil {
		return fail(err)
	}
	windows.PurgeComm(h, windows.PURGE_RXCLEAR|windows.PURGE_TXCLEAR)
	return p, nil
}

// enter marks a call as using the handle; leave ends it.
func (p *winPort) enter() error {
	p.mu.RLock()
	if p.closed || p.closing.Load() {
		p.mu.RUnlock()
		return io.ErrClosedPipe
	}
	return nil
}

func (p *winPort) leave() { p.mu.RUnlock() }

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
	if err := p.enter(); err != nil {
		return err
	}
	defer p.leave()
	p.cmu.Lock()
	defer p.cmu.Unlock()
	var dcb windows.DCB
	dcb.DCBlength = uint32(unsafe.Sizeof(dcb))
	if err := windows.GetCommState(p.h, &dcb); err != nil {
		return err
	}
	dcb.BaudRate = l.Baud
	dcb.ByteSize = l.DataBits
	// DTR and RTS are held at the levels set before, so a change of baud rate
	// or format does not raise them.
	dcb.Flags = dcbFlags(l.Parity, p.dtr, p.rts)
	dcb.Parity = uint8(l.Parity) - 1 // NOPARITY 0, ODDPARITY 1, EVENPARITY 2, MARKPARITY 3, SPACEPARITY 4
	switch l.StopBits {
	case Stop2:
		dcb.StopBits = windows.TWOSTOPBITS
	case Stop15:
		dcb.StopBits = windows.ONE5STOPBITS
	default:
		dcb.StopBits = windows.ONESTOPBIT
	}
	if err := windows.SetCommState(p.h, &dcb); err != nil {
		return err
	}
	// Some drivers move the lines on SetCommState: put them back.
	p.applyLines()
	return nil
}

// applyLines sets the DTR and RTS levels kept in p. The caller holds cmu.
func (p *winPort) applyLines() {
	windows.EscapeCommFunction(p.h, levelFn(p.dtr, windows.SETDTR, windows.CLRDTR))
	windows.EscapeCommFunction(p.h, levelFn(p.rts, windows.SETRTS, windows.CLRRTS))
}

func levelFn(on bool, set, clr uint32) uint32 {
	if on {
		return set
	}
	return clr
}

func (p *winPort) SetDTR(on bool) error {
	if err := p.enter(); err != nil {
		return err
	}
	defer p.leave()
	p.cmu.Lock()
	defer p.cmu.Unlock()
	if err := windows.EscapeCommFunction(p.h, levelFn(on, windows.SETDTR, windows.CLRDTR)); err != nil {
		return err
	}
	p.dtr = on
	return nil
}

func (p *winPort) SetRTS(on bool) error {
	if err := p.enter(); err != nil {
		return err
	}
	defer p.leave()
	p.cmu.Lock()
	defer p.cmu.Unlock()
	if err := windows.EscapeCommFunction(p.h, levelFn(on, windows.SETRTS, windows.CLRRTS)); err != nil {
		return err
	}
	p.rts = on
	return nil
}

func (p *winPort) SetBreak(on bool) error {
	if err := p.enter(); err != nil {
		return err
	}
	defer p.leave()
	return windows.EscapeCommFunction(p.h, levelFn(on, windows.SETBREAK, windows.CLRBREAK))
}

// Modem returns the modem lines; Windows uses the same bit layout as RFC 2217.
func (p *winPort) Modem() (uint8, error) {
	if err := p.enter(); err != nil {
		return 0, err
	}
	defer p.leave()
	var st uint32
	if err := windows.GetCommModemStatus(p.h, &st); err != nil {
		return 0, err
	}
	return uint8(st) & (ModemCTS | ModemDSR | ModemRI | ModemDCD), nil
}

// Purge discards buffered data. It only clears the buffers: PURGE_RXABORT
// would also cancel the read in progress, which ends the session.
func (p *winPort) Purge(rx, tx bool) error {
	var f uint32
	if rx {
		f |= windows.PURGE_RXCLEAR
	}
	if tx {
		f |= windows.PURGE_TXCLEAR
	}
	if f == 0 {
		return nil
	}
	if err := p.enter(); err != nil {
		return err
	}
	defer p.leave()
	return windows.PurgeComm(p.h, f)
}

// io runs one overlapped read or write and waits for it: for a write at most
// WriteTimeout, for a read until data comes; either ends when the port is
// closed. A read that Windows aborts (a purge, a settings change) while the
// port is open is started again.
func (p *winPort) io(b []byte, write bool) (int, error) {
	if err := p.enter(); err != nil {
		return 0, err
	}
	defer p.leave()
	ev, err := windows.CreateEvent(nil, 1, 0, nil)
	if err != nil {
		return 0, err
	}
	defer windows.CloseHandle(ev)
	wait := uint32(windows.INFINITE)
	if write {
		wait = uint32(WriteTimeout.Milliseconds())
	}
	for {
		ov := windows.Overlapped{HEvent: ev}
		windows.ResetEvent(ev)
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
		r, werr := windows.WaitForMultipleObjects([]windows.Handle{ev, p.closeEv}, false, wait)
		if werr != nil || r != uint32(windows.WAIT_OBJECT_0) {
			// Closed, timed out or failed: cancel and let the call finish.
			windows.CancelIoEx(p.h, &ov)
			windows.GetOverlappedResult(p.h, &ov, &n, true)
			// Bytes that went out before the cancel count: report them.
			switch {
			case p.closing.Load():
				return int(n), io.ErrClosedPipe
			case werr != nil:
				return int(n), werr
			}
			return int(n), errors.New("the adapter did not accept data in time")
		}
		if err := windows.GetOverlappedResult(p.h, &ov, &n, true); err != nil {
			if p.closing.Load() {
				return int(n), io.ErrClosedPipe
			}
			if retryAborted(write, err == windows.ERROR_OPERATION_ABORTED, p.closing.Load(), n) {
				continue // a read aborted by a purge or a settings change: read again
			}
			return int(n), err
		}
		return int(n), nil
	}
}

func (p *winPort) Read(b []byte) (int, error) {
	for {
		n, err := p.io(b, false)
		if n == 0 && err == nil {
			continue // a read that returned no bytes: look again (io fails once closed)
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
		p.closing.Store(true)
		windows.SetEvent(p.closeEv)
		windows.CancelIoEx(p.h, nil)
		p.mu.Lock() // waits for every call in progress to leave
		p.closed = true
		windows.CloseHandle(p.h)
		windows.CloseHandle(p.closeEv)
		p.mu.Unlock()
	})
	return nil
}
