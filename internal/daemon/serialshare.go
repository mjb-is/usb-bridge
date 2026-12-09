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
	// OpenSerial opens that port for exclusive use.
	OpenSerial(dev HostDevice) (serialport.Port, error)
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
func (d *Daemon) claimSerial(busid string, peer config.Peer, cancel context.CancelFunc) (*session, error) {
	for try := 0; try < 3; try++ {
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

	sctx, cancel := context.WithCancel(ctx)
	defer cancel()
	s, err := d.claimSerial(dev.BusID, peer, cancel)
	if err != nil {
		refuse(err.Error())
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
		refuse("no such device")
		return
	}
	port, err := sh2.OpenSerial(dev)
	if err != nil {
		d.Log.Warn("serial port: cannot open", "peer", peer.Name, "busid", dev.BusID, "err", err)
		refuse(err.Error())
		return
	}
	defer port.Close()
	if h.Mode == wire.SerialRaw {
		l := serialport.DefaultLine
		if sh.Baud > 0 {
			l.Baud = uint32(sh.Baud)
		}
		if err := port.SetLine(l); err != nil {
			refuse("the adapter does not accept its settings: " + err.Error())
			return
		}
	}
	authorised()
	if err := reply(wire.Reply{OK: true}); err != nil {
		return
	}
	c.SetDeadline(time.Time{})
	abort := func() { hardClose(c) }
	stop := context.AfterFunc(sctx, abort)
	defer stop()
	d.Log.Info("serial session started", "peer", peer.Name, "busid", dev.BusID, "mode", h.Mode, "remote", remote)
	if h.Mode == wire.SerialRFC2217 {
		err = rfc2217.Serve(c, port, abort)
	} else {
		err = serveRawSerial(c, port, abort)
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
