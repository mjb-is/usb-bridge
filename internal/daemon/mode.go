package daemon

import (
	"context"
	"fmt"
	"runtime"
	"slices"
	"strings"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// The node that uses a device chooses how it gets it: plugged in over USB/IP,
// or as a network serial port. The node that has the device lists the modes it
// can offer, and the using node asks for one (OpMode) before it attaches.

// serialChoice reports whether dev can be shared as a serial port, and the
// port the operating system has for it now (if any). serialNow: it is shared
// as one already.
func (d *Daemon) serialChoice(dev HostDevice, serialNow bool) (bool, string) {
	sh, ok := d.Host.(SerialHost)
	if !ok {
		return false, ""
	}
	likely, port := serialNow || SerialLikely(dev.VID, dev.Class), ""
	// Looking a port up is cheap on Linux (sysfs) but reads the registry on
	// Windows: there only for devices that may be adapters.
	if likely || runtime.GOOS == "linux" {
		if name, err := sh.SerialName(dev); err == nil {
			port = name
		}
	}
	return likely || port != "", port
}

// serveMode answers an OpMode hello.
func (d *Daemon) serveMode(h wire.Hello, peer config.Peer, reply func(wire.Reply) error) {
	refuse := func(msg string) { reply(wire.Reply{Err: msg}) }
	if m := d.ShareMissing(); m != "" {
		refuse(m)
		return
	}
	if h.Mode != wire.ModeUSBIP && h.Mode != wire.ModeSerial {
		refuse("unknown mode " + h.Mode)
		return
	}
	sh, dev, ok := d.serialTarget(peer, h.Device)
	if !ok {
		// Same answer for "not shared with you" and "not there".
		refuse("no such device")
		return
	}
	serial := h.Mode == wire.ModeSerial
	if sh.Serial() == serial {
		reply(wire.Reply{OK: true})
		return
	}
	if serial {
		if can, _ := d.serialChoice(dev, false); !can {
			refuse("this device cannot be shared as a serial port")
			return
		}
	}
	_, err := d.ShareWith(dev.BusID, ShareOpts{KeepAllow: true, KeepBaud: true, Mode: h.Mode, For: peer.FP})
	if err == errUsedByOther {
		refuse(err.Error())
		return
	}
	if err != nil {
		// The detail can name local paths and drivers: it stays here.
		d.Log.Warn("could not change how a device is shared", "peer", peer.Name, "busid", dev.BusID, "mode", h.Mode, "err", err)
		refuse("that computer could not change how the device is shared (its log says why)")
		return
	}
	d.Log.Info("share mode chosen by the peer", "peer", peer.Name, "busid", dev.BusID, "mode", h.Mode)
	reply(wire.Reply{OK: true})
}

// heldByOther reports whether a node other than fp uses busid now.
func (d *Daemon) heldByOther(busid, fp string) bool {
	d.mu.Lock()
	defer d.mu.Unlock()
	for s := range d.sessions {
		if s.busid == busid && s.fp != fp {
			return true
		}
	}
	return false
}

// wantedMode is the mode the attachment asks for, or "".
func (d *Daemon) wantedMode(peer, device string) string {
	for _, a := range d.Store.Get().Attach {
		if strings.EqualFold(a.Peer, peer) && a.Device == device {
			return a.Mode
		}
	}
	return ""
}

// missingError is why this computer cannot attach over USB/IP now: the client
// driver is not installed. A serial port needs no driver.
type missingError string

func (e missingError) Error() string { return string(e) }

// waitForDriver waits until the client driver is there. It returns after a
// minute in any case: the device may be offered as a serial port by then.
func (d *Daemon) waitForDriver(ctx context.Context) {
	for range 12 {
		select {
		case <-ctx.Done():
			return
		case <-time.After(5 * time.Second):
		}
		if d.AttachMissing() == "" {
			return
		}
	}
}

// offeredAsSerial asks peer whether it offers device as a serial port now.
func (d *Daemon) offeredAsSerial(peer, device string) bool {
	ctx, cancel := context.WithTimeout(d.baseCtx(), 10*time.Second)
	defer cancel()
	devs, err := d.RemoteList(ctx, peer)
	if err != nil {
		return false
	}
	for i := range devs {
		if devs[i].Present && matchDevice(device, &devs[i]) {
			return devs[i].Mode == wire.ModeSerial
		}
	}
	return false
}

// askMode has peer offer dev in mode, when it does not already.
func (d *Daemon) askMode(ctx context.Context, peer string, dev *wire.RemoteDevice, mode string) error {
	if dev.CurrentMode() == mode {
		return nil
	}
	name := "over USB/IP"
	if mode == wire.ModeSerial {
		name = "as a serial port"
	}
	if !slices.Contains(dev.Modes, mode) {
		return fmt.Errorf("%s cannot offer this device %s (or its usb-bridge is older than 0.4.0)", peer, name)
	}
	c, _, err := d.dialPeer(ctx, peer)
	if err != nil {
		return err
	}
	defer c.Close()
	_, err = wire.RequestContext(ctx, c, wire.Hello{Op: wire.OpMode, Device: dev.BusID, Mode: mode})
	return err
}
