package daemon

import (
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"io"
	"net"
	"strings"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/rfc2217"
	"github.com/mjb-is/usb-bridge/internal/serialport"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// A device shared in serial mode is not exported over USB/IP. This node opens
// the adapter's serial port (a tty on Linux, a COM port on Windows) itself and
// carries only its data to the peer that attaches it, with the wire protocol
// the ESP32 serial bridge mode uses (docs: firmware/esp32/PROTOCOL.md,
// section 7), so any node that can attach an ESP32's serial device attaches
// this one the same way.

// SerialHost is implemented by host backends that can open the serial port
// of a shared USB adapter.
type SerialHost interface {
	// SerialName gives the tty or COM port the operating system made for the
	// device, or an error that says why there is none.
	SerialName(dev HostDevice) (string, error)
	// OpenSerial opens that port for exclusive use, waiting a while for a
	// port that is about to appear; ctx ends the wait.
	OpenSerial(ctx context.Context, dev HostDevice) (serialport.Port, error)
}

// ErrNoSerialPort is wrapped by SerialName and OpenSerial when the operating
// system has no serial port for the device. Peers are told only this, never
// the local detail (paths, driver names), which goes to the log.
var ErrNoSerialPort = errors.New("no serial port")

// peerReason is what a peer is told when a serial port cannot be opened.
func peerReason(err error) string {
	if errors.Is(err, ErrNoSerialPort) {
		return "this device has no serial port on that computer (no serial driver has claimed it)"
	}
	return "cannot open the serial port of this device"
}

// preConn is a connection with bytes already read from it put back in front.
type preConn struct {
	net.Conn
	pre []byte
}

func (c *preConn) Read(b []byte) (int, error) {
	if len(c.pre) > 0 {
		n := copy(b, c.pre)
		c.pre = c.pre[n:]
		return n, nil
	}
	return c.Conn.Read(b)
}

// watchPeer calls gone when the peer closes the connection and returns a
// stop function that ends the watch and gives back any bytes the peer sent in
// the meantime. It is used while a request waits for the device, when a well
// behaved peer sends nothing; it keeps reading until the wait ends, so a close
// after early bytes is not missed.
func watchPeer(c net.Conn, gone func()) (stop func() []byte) {
	done := make(chan struct{})
	var pre []byte
	go func() {
		defer close(done)
		buf := make([]byte, 512)
		for {
			n, err := c.Read(buf)
			if len(pre) < 64<<10 {
				pre = append(pre, buf[:n]...) // early bytes are handed back by stop
			}
			if err != nil {
				var ne net.Error
				if !(errors.As(err, &ne) && ne.Timeout()) {
					gone() // closed: the wait is over
				}
				return
			}
		}
	}()
	return func() []byte {
		c.SetReadDeadline(time.Unix(1, 0))
		<-done
		c.SetReadDeadline(time.Time{})
		return pre
	}
}

// storedMode is how a mode is kept in the config: USB/IP is the empty string.
func storedMode(m string) string {
	if m == config.ModeSerial {
		return m
	}
	return ""
}

func shareMatches(shares []config.Share, d *wire.RemoteDevice) bool {
	for _, sh := range shares {
		if matchDevice(sh.Device, d) {
			return true
		}
	}
	return false
}

func (d *Daemon) sessionIsSerial(busid string) bool {
	d.mu.Lock()
	defer d.mu.Unlock()
	for s := range d.sessions {
		if s.busid == busid && s.serial {
			return true
		}
	}
	return false
}

// SerialLikely reports whether a device looks like a USB serial adapter: a
// CDC class device, or a vendor class device from a maker of serial chips
// (Silicon Labs, WCH, FTDI, Prolific). The apps use it to offer serial mode.
func SerialLikely(vid, class string) bool {
	switch class {
	case "comms":
		return true
	case "vendor":
		switch strings.ToLower(vid) {
		case "10c4", "1a86", "0403", "067b":
			return true
		}
	}
	return false
}

// claimSerial registers a serial session on busid for peer. The same peer
// connecting again replaces its earlier session (its old connection is dead
// or the program on it restarted); another peer gets "in use by NAME".
func (d *Daemon) claimSerial(ctx context.Context, busid string, peer config.Peer, cancel context.CancelFunc) (*session, error) {
	for try := 0; try < 3; try++ {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		d.takeOver(busid, peer.FP)
		d.mu.Lock()
		var again bool
		for s := range d.sessions {
			if s.busid != busid {
				continue
			}
			if s.fp != peer.FP {
				d.mu.Unlock()
				return nil, fmt.Errorf("in use by %s", s.peer)
			}
			again = true
		}
		if again {
			d.mu.Unlock()
			continue // another connection of the same peer won the race: replace it too
		}
		s := &session{peer: peer.Name, fp: peer.FP, busid: busid, serial: true, started: time.Now(), cancel: cancel}
		d.sessions[s] = struct{}{}
		d.mu.Unlock()
		return s, nil
	}
	return nil, errors.New("in use by you")
}

// serveSerial answers an OpSerial hello: the peer wants the serial port of a
// device shared in serial mode, as raw bytes or with RFC 2217.
func (d *Daemon) serveSerial(ctx context.Context, c *tls.Conn, h wire.Hello, peer config.Peer, remote string, reply func(wire.Reply) error, authorised func()) {
	refuse := func(msg string) { reply(wire.Reply{Err: msg}) }
	if m := d.ShareMissing(); m != "" {
		refuse(m)
		return
	}
	if h.Mode != wire.SerialRaw && h.Mode != wire.SerialRFC2217 {
		refuse("unknown serial mode " + h.Mode)
		return
	}
	sh, dev, ok := d.serialTarget(peer, h.Device)
	switch {
	case !ok:
		// Same answer for "not shared with you" and "not there".
		refuse("no such device")
		return
	case !sh.Serial():
		refuse("this device is shared as USB/IP, not as a serial port")
		return
	}
	sh2, _ := d.Host.(SerialHost)
	if sh2 == nil {
		refuse("serial mode is not supported on this computer")
		return
	}
	select {
	case d.sessSlot <- struct{}{}:
	default:
		refuse("too many sessions")
		return
	}
	defer func() { <-d.sessSlot }()

	// The pre-auth deadline ends here: waiting for a session to end and for
	// the port to appear can take longer than it. A peer that goes away
	// meanwhile cancels the wait.
	c.SetDeadline(time.Time{})
	sctx, cancel := context.WithCancel(ctx)
	defer cancel()
	stopWatch := watchPeer(c, cancel)
	s, err := d.claimSerial(sctx, dev.BusID, peer, cancel)
	if err != nil {
		stopWatch()
		if sctx.Err() == nil {
			refuse(err.Error()) // in use by NAME
		}
		return
	}
	defer func() {
		d.mu.Lock()
		delete(d.sessions, s)
		d.mu.Unlock()
	}()
	// Re-check now the session is visible, as USB/IP does: an unshare or a
	// change of mode that ran meanwhile would otherwise miss it.
	if ok, _ := d.allowedMode(peer.FP, dev.BusID, true); !ok {
		stopWatch()
		refuse("no such device")
		return
	}
	port, err := sh2.OpenSerial(sctx, dev)
	pre := stopWatch()
	if err != nil {
		if sctx.Err() != nil {
			return // the peer went away while we waited
		}
		d.Log.Warn("serial port: cannot open", "peer", peer.Name, "busid", dev.BusID, "err", err)
		refuse(peerReason(err))
		return
	}
	defer port.Close()
	if sctx.Err() != nil {
		return
	}
	if h.Mode == wire.SerialRaw {
		l := serialport.DefaultLine
		if sh.Baud > 0 {
			l.Baud = uint32(sh.Baud)
		}
		if err := port.SetLine(l); err != nil {
			d.Log.Warn("serial port: settings refused", "peer", peer.Name, "busid", dev.BusID, "err", err)
			refuse("the adapter does not accept its settings")
			return
		}
	}
	authorised()
	if err := reply(wire.Reply{OK: true}); err != nil {
		return
	}
	var rw net.Conn = c
	if len(pre) > 0 {
		rw = &preConn{Conn: c, pre: pre}
	}
	abort := func() { hardClose(c) }
	stop := context.AfterFunc(sctx, abort)
	defer stop()
	d.Log.Info("serial session started", "peer", peer.Name, "busid", dev.BusID, "mode", h.Mode, "remote", remote)
	if h.Mode == wire.SerialRFC2217 {
		err = rfc2217.Serve(rw, port, abort)
	} else {
		err = serveRawSerial(rw, port, abort)
	}
	d.Log.Info("serial session ended", "peer", peer.Name, "busid", dev.BusID, "after", time.Since(s.started).Round(time.Second).String(), "err", errText(err))
}

// serialTarget finds the shared device busid for peer: the host device and
// the share that offers it. ok is false when there is none (or the peer may
// not use it).
func (d *Daemon) serialTarget(peer config.Peer, busid string) (config.Share, HostDevice, bool) {
	devs, err := d.Host.Devices()
	if err != nil {
		return config.Share{}, HostDevice{}, false
	}
	cfg := d.Store.Get()
	for i := range devs {
		if devs[i].BusID != busid {
			continue
		}
		for _, sh := range cfg.Shares {
			if sh.Allowed(peer) && matchDevice(sh.Device, &devs[i].RemoteDevice) {
				return sh, devs[i], true
			}
		}
	}
	return config.Share{}, HostDevice{}, false
}

// serveRawSerial copies bytes both ways until either side ends, then aborts
// the stream and closes the port.
func serveRawSerial(c net.Conn, port serialport.Port, abort func()) error {
	done := make(chan error, 2)
	go func() {
		_, err := io.Copy(port, c)
		done <- err
	}()
	go func() {
		buf := make([]byte, 4096)
		for {
			n, err := port.Read(buf)
			if n > 0 {
				if _, werr := c.Write(buf[:n]); werr != nil {
					done <- werr
					return
				}
			}
			if err != nil {
				done <- err
				return
			}
		}
	}()
	err := <-done
	abort()
	port.Close()
	<-done
	return err
}
