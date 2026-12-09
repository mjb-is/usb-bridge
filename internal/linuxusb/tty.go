package linuxusb

import (
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
)

var ttyName = regexp.MustCompile(`^tty(USB|ACM)[0-9]+$`)

// TTYs returns the device nodes ("/dev/ttyUSB0", "/dev/ttyACM0") the kernel
// made for the serial interfaces of the USB device busid, in interface order.
// CP210x, CH34x and FTDI adapters show a ttyUSB entry inside the interface
// directory, CDC ACM devices a ttyACM entry inside its "tty" subdirectory.
// The list is empty while no serial driver has the device (for example while
// it is bound to usbip-host).
func (s *Sysfs) TTYs(busid string) ([]string, error) {
	if !ValidBusID(busid) {
		return nil, fmt.Errorf("invalid busid %q", busid)
	}
	dir, err := filepath.EvalSymlinks(s.path("bus/usb/devices", busid))
	if err != nil {
		return nil, err
	}
	ents, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	var ifs []string
	for _, e := range ents {
		if strings.HasPrefix(e.Name(), busid+":") {
			ifs = append(ifs, e.Name())
		}
	}
	sort.Slice(ifs, func(i, j int) bool { return ifaceKey(ifs[i]) < ifaceKey(ifs[j]) })
	var out []string
	for _, in := range ifs {
		idir := filepath.Join(dir, in)
		sub, err := os.ReadDir(idir)
		if err != nil {
			continue
		}
		var names []string
		for _, e := range sub {
			switch {
			case ttyName.MatchString(e.Name()):
				names = append(names, e.Name())
			case e.Name() == "tty":
				if t, err := os.ReadDir(filepath.Join(idir, "tty")); err == nil {
					for _, te := range t {
						if ttyName.MatchString(te.Name()) {
							names = append(names, te.Name())
						}
					}
				}
			}
		}
		sort.Strings(names)
		for _, n := range names {
			out = append(out, "/dev/"+n)
		}
	}
	return out, nil
}

// ifaceKey orders "3-1:1.0", "3-1:1.1", "3-1:1.10" by interface number.
func ifaceKey(n string) string {
	_, rest, _ := strings.Cut(n, ":")
	cfg, num, _ := strings.Cut(rest, ".")
	return fmt.Sprintf("%08s.%08s", cfg, num)
}
