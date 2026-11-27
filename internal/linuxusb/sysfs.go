// Package linuxusb drives the Linux kernel USB/IP drivers through sysfs:
// usbip-host on the side that owns the device, vhci-hcd on the side that
// imports it. The sysfs root is a field so tests can run against a fake tree.
package linuxusb

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"

	"github.com/mjb-is/usb-bridge/internal/usbip"
)

// Sysfs is a handle on a sysfs tree, normally "/sys".
type Sysfs struct {
	Root string
}

// Default is the real system tree.
var Default = &Sysfs{Root: "/sys"}

// LocalDevice describes a USB device attached to this machine.
type LocalDevice struct {
	usbip.Device
	Manufacturer string
	Product      string
	Serial       string
	Driver       string // driver bound to the device itself ("usb", "usbip-host", ...)
	// UsbipStatus is the usbip-host state when bound to it: 1 available, 2 in use, 3 error. 0 otherwise.
	UsbipStatus int
}

// Key is a stable identity for a device: vid:pid plus the serial when there is one.
// Busids change when a device moves port, the key does not.
func (d *LocalDevice) Key() string {
	k := fmt.Sprintf("%04x:%04x", d.IDVendor, d.IDProduct)
	if d.Serial != "" {
		k += ":" + d.Serial
	}
	return k
}

// Usbip status values from drivers/usb/usbip/usbip_common.h (SDEV_ST_*).
const (
	SdevAvailable = 1
	SdevUsed      = 2
	SdevError     = 3
)

func (s *Sysfs) path(p ...string) string {
	return filepath.Join(append([]string{s.Root}, p...)...)
}

func readAttr(dir, name string) (string, error) {
	b, err := os.ReadFile(filepath.Join(dir, name))
	if err != nil {
		return "", err
	}
	return strings.TrimSpace(string(b)), nil
}

func readHex(dir, name string, bits int) (uint64, error) {
	v, err := readAttr(dir, name)
	if err != nil {
		return 0, err
	}
	return strconv.ParseUint(v, 16, bits)
}

func readDec(dir, name string, bits int) (uint64, error) {
	v, err := readAttr(dir, name)
	if err != nil {
		return 0, err
	}
	if v == "" { // bConfigurationValue is empty on an unconfigured device
		return 0, nil
	}
	return strconv.ParseUint(v, 10, bits)
}

// isDeviceName reports whether a /sys/bus/usb/devices entry is a device
// (like "3-1" or "1-1.4") rather than a root hub ("usb3") or an interface ("3-1:1.0").
func isDeviceName(n string) bool {
	if strings.HasPrefix(n, "usb") || strings.Contains(n, ":") {
		return false
	}
	dash := strings.IndexByte(n, '-')
	if dash <= 0 || dash == len(n)-1 {
		return false
	}
	for _, r := range n {
		if !(r >= '0' && r <= '9' || r == '-' || r == '.') {
			return false
		}
	}
	return true
}

// ValidBusID reports whether s is safe to use as a busid in sysfs writes and paths.
func ValidBusID(s string) bool { return len(s) < 32 && isDeviceName(s) }

// Devices lists the USB devices attached to this machine, sorted by busid.
func (s *Sysfs) Devices() ([]LocalDevice, error) {
	ents, err := os.ReadDir(s.path("bus/usb/devices"))
	if err != nil {
		return nil, err
	}
	var out []LocalDevice
	for _, e := range ents {
		if !isDeviceName(e.Name()) {
			continue
		}
		d, err := s.Device(e.Name())
		if err != nil {
			continue // device vanished mid-scan or is half initialised
		}
		if strings.Contains(d.Path, "/vhci_hcd.") {
			continue // attached from another machine: not ours to share
		}
		out = append(out, d)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].BusID < out[j].BusID })
	return out, nil
}

// Device reads one device by busid.
func (s *Sysfs) Device(busid string) (LocalDevice, error) {
	if !ValidBusID(busid) {
		return LocalDevice{}, fmt.Errorf("invalid busid %q", busid)
	}
	link := s.path("bus/usb/devices", busid)
	dir, err := filepath.EvalSymlinks(link)
	if err != nil {
		return LocalDevice{}, err
	}
	var d LocalDevice
	d.BusID = busid
	// usbip sends the udev syspath, which is the path under /sys without our test root.
	if rel, err := filepath.Rel(s.Root, dir); err == nil {
		d.Path = filepath.ToSlash(filepath.Join("/sys", rel))
	} else {
		d.Path = dir
	}
	var errs []error
	get := func(f func() (uint64, error)) uint64 {
		v, err := f()
		if err != nil {
			errs = append(errs, err)
		}
		return v
	}
	d.BusNum = uint32(get(func() (uint64, error) { return readDec(dir, "busnum", 32) }))
	d.DevNum = uint32(get(func() (uint64, error) { return readDec(dir, "devnum", 32) }))
	d.IDVendor = uint16(get(func() (uint64, error) { return readHex(dir, "idVendor", 16) }))
	d.IDProduct = uint16(get(func() (uint64, error) { return readHex(dir, "idProduct", 16) }))
	d.BCDDevice = uint16(get(func() (uint64, error) { return readHex(dir, "bcdDevice", 16) }))
	d.DeviceClass = uint8(get(func() (uint64, error) { return readHex(dir, "bDeviceClass", 8) }))
	d.DeviceSubClass = uint8(get(func() (uint64, error) { return readHex(dir, "bDeviceSubClass", 8) }))
	d.DeviceProtocol = uint8(get(func() (uint64, error) { return readHex(dir, "bDeviceProtocol", 8) }))
	d.ConfigurationValue = uint8(get(func() (uint64, error) { return readDec(dir, "bConfigurationValue", 8) }))
	d.NumConfigurations = uint8(get(func() (uint64, error) { return readDec(dir, "bNumConfigurations", 8) }))
	if len(errs) > 0 {
		return LocalDevice{}, fmt.Errorf("device %s: %w", busid, errors.Join(errs...))
	}
	if sp, err := readAttr(dir, "speed"); err == nil {
		d.Speed = usbip.SpeedFromSysfs(sp)
	}
	d.Manufacturer, _ = readAttr(dir, "manufacturer")
	d.Product, _ = readAttr(dir, "product")
	d.Serial, _ = readAttr(dir, "serial")
	if tgt, err := os.Readlink(filepath.Join(dir, "driver")); err == nil {
		d.Driver = filepath.Base(tgt)
	}
	if st, err := readDec(dir, "usbip_status", 8); err == nil {
		d.UsbipStatus = int(st)
	}
	d.Interfaces = s.interfaces(dir, busid, d.ConfigurationValue)
	d.NumInterfaces = uint8(len(d.Interfaces))
	return d, nil
}

func (s *Sysfs) interfaces(dir, busid string, cfg uint8) []usbip.Interface {
	ents, err := os.ReadDir(dir)
	if err != nil {
		return nil
	}
	prefix := fmt.Sprintf("%s:%d.", busid, cfg)
	type idx struct {
		n  int
		it usbip.Interface
	}
	var found []idx
	for _, e := range ents {
		if !strings.HasPrefix(e.Name(), prefix) {
			continue
		}
		n, err := strconv.Atoi(strings.TrimPrefix(e.Name(), prefix))
		if err != nil {
			continue
		}
		idir := filepath.Join(dir, e.Name())
		c, _ := readHex(idir, "bInterfaceClass", 8)
		sc, _ := readHex(idir, "bInterfaceSubClass", 8)
		p, _ := readHex(idir, "bInterfaceProtocol", 8)
		found = append(found, idx{n, usbip.Interface{Class: uint8(c), SubClass: uint8(sc), Protocol: uint8(p)}})
	}
	sort.Slice(found, func(i, j int) bool { return found[i].n < found[j].n })
	out := make([]usbip.Interface, len(found))
	for i, f := range found {
		out[i] = f.it
	}
	if len(out) == 0 {
		// An unconfigured device (for example one bound to usbip-host and not
		// in use) has no interface directories; read the raw descriptors.
		if b, err := os.ReadFile(filepath.Join(dir, "descriptors")); err == nil {
			out = ParseInterfaces(b)
		}
	}
	return out
}

// ParseInterfaces extracts the alternate setting 0 interfaces of the first
// configuration from a raw descriptor dump (the sysfs "descriptors" file:
// the device descriptor followed by the configuration descriptors).
func ParseInterfaces(b []byte) []usbip.Interface {
	const devDescLen = 18
	if len(b) < devDescLen {
		return nil
	}
	var out []usbip.Interface
	configs := 0
	for i := devDescLen; i+2 <= len(b); {
		l := int(b[i])
		if l < 2 || i+l > len(b) {
			break
		}
		switch b[i+1] {
		case 0x02: // configuration
			configs++
			if configs > 1 {
				return out
			}
		case 0x04: // interface
			if l >= 9 && b[i+3] == 0 {
				out = append(out, usbip.Interface{Class: b[i+5], SubClass: b[i+6], Protocol: b[i+7]})
			}
		}
		i += l
	}
	return out
}

func (s *Sysfs) write(path, val string) error {
	f, err := os.OpenFile(path, os.O_WRONLY, 0)
	if err != nil {
		return err
	}
	_, werr := f.WriteString(val)
	cerr := f.Close()
	if werr != nil {
		return fmt.Errorf("write %q to %s: %w", val, path, werr)
	}
	return cerr
}

// HostDriverLoaded reports whether usbip-host is loaded.
func (s *Sysfs) HostDriverLoaded() bool {
	_, err := os.Stat(s.path("bus/usb/drivers/usbip-host"))
	return err == nil
}

// Bind detaches busid from its current driver and binds it to usbip-host so it
// can be exported. It is a no-op when already bound.
func (s *Sysfs) Bind(busid string) error {
	d, err := s.Device(busid)
	if err != nil {
		return err
	}
	if d.Driver == "usbip-host" {
		return nil
	}
	if !s.HostDriverLoaded() {
		return errors.New("usbip-host driver not loaded (modprobe usbip-host)")
	}
	if d.DeviceClass == 0x09 {
		return fmt.Errorf("%s is a hub and cannot be shared", busid)
	}
	drv := s.path("bus/usb/drivers/usbip-host")
	if err := s.write(filepath.Join(drv, "match_busid"), "add "+busid); err != nil {
		return err
	}
	if d.Driver != "" {
		if err := s.write(s.path("bus/usb/devices", busid, "driver", "unbind"), busid); err != nil {
			s.write(filepath.Join(drv, "match_busid"), "del "+busid)
			return err
		}
	}
	if err := s.write(filepath.Join(drv, "bind"), busid); err != nil {
		s.write(filepath.Join(drv, "match_busid"), "del "+busid)
		s.reprobe(busid)
		return err
	}
	return nil
}

// Unbind releases busid from usbip-host and hands it back to the normal
// drivers. When no device is in the port it only removes the port from
// usbip-host's match list, so the next device plugged in there is not captured.
func (s *Sysfs) Unbind(busid string) error {
	if !ValidBusID(busid) {
		return fmt.Errorf("invalid busid %q", busid)
	}
	drv := s.path("bus/usb/drivers/usbip-host")
	d, err := s.Device(busid)
	if err != nil {
		s.write(filepath.Join(drv, "match_busid"), "del "+busid)
		return nil
	}
	if d.Driver == "usbip-host" {
		if err := s.write(filepath.Join(drv, "unbind"), busid); err != nil {
			return err
		}
	}
	// Ignore errors: the entry may not exist if someone else bound it.
	s.write(filepath.Join(drv, "match_busid"), "del "+busid)
	return s.reprobe(busid)
}

func (s *Sysfs) reprobe(busid string) error {
	// "rebind" exists from Linux 4.x; drivers_probe is the generic fallback.
	if err := s.write(s.path("bus/usb/drivers/usbip-host/rebind"), busid); err == nil {
		return nil
	}
	return s.write(s.path("bus/usb/drivers_probe"), busid)
}

// Export hands a connected socket to usbip-host for busid. The kernel takes its
// own reference: the caller closes its fd afterwards.
func (s *Sysfs) Export(busid string, sockfd uintptr) error {
	return s.write(s.path("bus/usb/devices", busid, "usbip_sockfd"), strconv.FormatUint(uint64(sockfd), 10))
}

// Unexport asks usbip-host to drop the connection for busid.
func (s *Sysfs) Unexport(busid string) error {
	return s.write(s.path("bus/usb/devices", busid, "usbip_sockfd"), "-1")
}
