package daemon

import (
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"net"
	"runtime"
	"strings"

	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// HostDevice is a device on this machine that could be shared.
type HostDevice struct {
	wire.RemoteDevice
	Dev usbip.Device // the record sent in a USB/IP device list
	// Driver currently bound (Linux) or state text (Windows), for display only.
	Driver string
	// Instance is the Windows device instance id (USB\VID_x&PID_y\serial),
	// used to find the device's COM port. Empty elsewhere.
	Instance string
}

// HostBackend owns local devices and exports them.
type HostBackend interface {
	// Devices lists local USB devices.
	Devices() ([]HostDevice, error)
	// Prepare makes a device ready for export (bind it to the export driver).
	Prepare(busid string) error
	// Release gives a device back to the local system.
	Release(busid string) error
	// Export runs one import session on conn, which is positioned just after
	// the client's OP_REQ_IMPORT header and busid. It must send OP_REP_IMPORT
	// (success or failure) and then carry URB traffic until either side ends.
	Export(ctx context.Context, conn net.Conn, busid string) error
}

// Attached is one remote device plugged into the local virtual controller.
type Attached interface {
	// Done is closed when the session has ended for any reason.
	Done() <-chan struct{}
	// Err reports why the session ended (nil for a requested detach).
	Err() error
	// Detach unplugs the device and ends the session.
	Detach() error
	// Where describes the local attachment, e.g. "vhci port 2 (busid 5-1)".
	Where() string
}

// ClientBackend plugs remote devices into this machine.
type ClientBackend interface {
	// Attach imports busid over conn (a tunnel already past the "usbip" hello)
	// and plugs it in. Ownership of conn passes to the backend.
	Attach(ctx context.Context, conn net.Conn, busid string) (Attached, error)
}

// Availability is implemented by backends whose driver is a separate install
// that can be added or removed while the daemon runs (on Windows, usbipd-win
// and usbip-win2). Missing returns "" when the driver is ready, otherwise a
// sentence saying what is needed and how to add it.
type Availability interface {
	Missing() string
}

// ReleaseOnStop is implemented by host backends that give every device they
// bound back when the daemon stops. usbipd-win keeps a bound device shared on
// its own port until it is unbound, even when usb-bridge is gone, so the
// Windows backend releases them; binding again at start costs nothing there.
type ReleaseOnStop interface {
	ReleaseOnStop() bool
}

// SharingOffNote is what status, the apps and the command line show while
// sharing is turned off (daemon --no-share). On Windows the setup program
// sets the option; elsewhere it is on the daemon's own command line.
var SharingOffNote = sharingOffNote(runtime.GOOS)

func sharingOffNote(goos string) string {
	if goos == "windows" {
		return "Sharing is turned off on this computer. To share its devices, open Settings, Apps, " +
			"usb-bridge, Modify, tick \"Share this computer's USB devices\" and choose Change."
	}
	return "Sharing is turned off on this computer (the daemon runs with --no-share). To share its devices, " +
		"start the daemon without --no-share (for the installed service: edit its command with " +
		"\"systemctl edit --full usb-bridge\" and restart it)."
}

// SharingOff wraps a host backend so that nothing is shared (daemon
// --no-share, set by the Windows setup program when sharing is not chosen).
// Devices bound by an earlier run were given back when it stopped.
func SharingOff(h HostBackend) HostBackend {
	if h == nil {
		return nil
	}
	return sharingOff{h}
}

type sharingOff struct{ inner HostBackend }

var errSharingOff = errors.New(SharingOffNote)

func (s sharingOff) Missing() string                                { return SharingOffNote }
func (s sharingOff) Devices() ([]HostDevice, error)                 { return nil, errSharingOff }
func (s sharingOff) Prepare(string) error                           { return errSharingOff }
func (s sharingOff) Release(busid string) error                     { return s.inner.Release(busid) }
func (s sharingOff) Export(context.Context, net.Conn, string) error { return errSharingOff }

func missingOf(b any) string {
	if a, ok := b.(Availability); ok {
		return a.Missing()
	}
	return ""
}

// matchDevice reports whether a share or attachment spec selects a device.
// A spec is a busid ("3-1") or a key "vid:pid", "vid:pid:serial" or
// "vid:pid@busid" (one of two or more devices of a model without a serial
// number, see MarkTwins). A plain "vid:pid" still selects every such device,
// so shares and attachments made before a twin was plugged in keep working.
func matchDevice(spec string, d *wire.RemoteDevice) bool {
	spec = strings.TrimSpace(spec)
	if spec == "" {
		return false
	}
	if !strings.Contains(spec, ":") {
		return d.BusID == spec
	}
	if model, busid, ok := strings.Cut(spec, "@"); ok {
		return d.BusID == busid && d.Serial == "" && matchDevice(model, d)
	}
	parts := strings.SplitN(spec, ":", 3)
	if len(parts) < 2 || !strings.EqualFold(parts[0], d.VID) || !strings.EqualFold(parts[1], d.PID) {
		return false
	}
	if len(parts) == 3 {
		return parts[2] == d.Serial
	}
	return true
}

// MarkTwins gives each device without a serial number whose model (vid:pid)
// is plugged in more than once the key "vid:pid@busid", so the two can be
// told apart; a device alone of its model keeps "vid:pid". The ESP32
// firmware does the same (ub_device_key).
func MarkTwins(devs []HostDevice) {
	count := map[string]int{}
	for i := range devs {
		if devs[i].Serial == "" {
			count[devs[i].VID+":"+devs[i].PID]++
		}
	}
	for i := range devs {
		if m := devs[i].VID + ":" + devs[i].PID; devs[i].Serial == "" && count[m] > 1 {
			devs[i].Key = m + "@" + devs[i].BusID
		}
	}
}

func hex4(v uint16) string { return fmt.Sprintf("%04x", v) }

// hardClose closes the socket under a TLS connection without sending
// close_notify, which can block for seconds on a dead link with a full
// send buffer (exactly when a session is being cancelled).
func hardClose(c net.Conn) {
	if tc, ok := c.(*tls.Conn); ok {
		tc.NetConn().Close()
		return
	}
	c.Close()
}

// classText gives a short name for common USB classes, for listings.
func classText(devClass uint8, ifs []usbip.Interface) string {
	c := devClass
	if c == 0 && len(ifs) > 0 {
		c = ifs[0].Class
	}
	switch c {
	case 0x01:
		return "audio"
	case 0x02, 0x0a:
		return "comms"
	case 0x03:
		return "hid"
	case 0x06:
		return "imaging"
	case 0x07:
		return "printer"
	case 0x08:
		return "storage"
	case 0x09:
		return "hub"
	case 0x0e:
		return "video"
	case 0xe0:
		return "wireless"
	case 0xff:
		return "vendor"
	}
	return ""
}
