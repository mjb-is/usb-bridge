package linuxusb

import (
	"bufio"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"

	"github.com/mjb-is/usb-bridge/internal/usbip"
)

// Virtual port states from drivers/usb/usbip/usbip_common.h (VDEV_ST_*).
const (
	VdevNull        = 4
	VdevNotAssigned = 5
	VdevUsed        = 6
	VdevError       = 7
)

// VPort is one line of the vhci_hcd status files.
type VPort struct {
	Hub        string // "hs" or "ss"
	Port       int    // global port number, as attach/detach expect
	Status     int
	Speed      uint32
	DevID      uint32
	SockFD     int
	LocalBusID string
}

func (s *Sysfs) vhciDir() string { return s.path("devices/platform/vhci_hcd.0") }

// VhciLoaded reports whether vhci-hcd is loaded.
func (s *Sysfs) VhciLoaded() bool {
	_, err := os.Stat(filepath.Join(s.vhciDir(), "attach"))
	return err == nil
}

// Ports reads every vhci status file ("status", "status.1", ...).
func (s *Sysfs) Ports() ([]VPort, error) {
	files, err := filepath.Glob(filepath.Join(s.vhciDir(), "status*"))
	if err != nil {
		return nil, err
	}
	if len(files) == 0 {
		return nil, errors.New("vhci-hcd not loaded (modprobe vhci-hcd)")
	}
	var out []VPort
	for _, f := range files {
		ports, err := parseStatusFile(f)
		if err != nil {
			return nil, err
		}
		out = append(out, ports...)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Port < out[j].Port })
	return out, nil
}

func parseStatusFile(name string) ([]VPort, error) {
	f, err := os.Open(name)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return ParseStatus(bufio.NewScanner(f))
}

// ParseStatus parses the body of a vhci status file.
func ParseStatus(sc *bufio.Scanner) ([]VPort, error) {
	var out []VPort
	for sc.Scan() {
		fs := strings.Fields(sc.Text())
		if len(fs) < 7 || fs[0] == "hub" {
			continue
		}
		var p VPort
		var err error
		p.Hub = fs[0]
		if p.Port, err = strconv.Atoi(fs[1]); err != nil {
			return nil, fmt.Errorf("vhci status port %q: %w", fs[1], err)
		}
		if p.Status, err = strconv.Atoi(fs[2]); err != nil {
			return nil, fmt.Errorf("vhci status state %q: %w", fs[2], err)
		}
		sp, err := strconv.ParseUint(fs[3], 10, 32)
		if err != nil {
			return nil, fmt.Errorf("vhci status speed %q: %w", fs[3], err)
		}
		p.Speed = uint32(sp)
		id, err := strconv.ParseUint(fs[4], 16, 32)
		if err != nil {
			return nil, fmt.Errorf("vhci status devid %q: %w", fs[4], err)
		}
		p.DevID = uint32(id)
		if p.SockFD, err = strconv.Atoi(fs[5]); err != nil {
			return nil, fmt.Errorf("vhci status sockfd %q: %w", fs[5], err)
		}
		p.LocalBusID = fs[6]
		out = append(out, p)
	}
	return out, sc.Err()
}

// hubFor returns which root hub type a device of this speed must go on.
func hubFor(speed uint32) string {
	if speed >= usbip.SpeedSuper {
		return "ss"
	}
	return "hs"
}

// FreePort finds a free virtual port for a device of the given speed.
func (s *Sysfs) FreePort(speed uint32) (int, error) { return s.FreePortExcept(speed, nil) }

// FreePortExcept is FreePort skipping ports for which inUse reports true
// (ports the caller still holds even if the kernel already shows them free).
func (s *Sysfs) FreePortExcept(speed uint32, inUse func(port int) bool) (int, error) {
	ports, err := s.Ports()
	if err != nil {
		return 0, err
	}
	want := hubFor(speed)
	for _, p := range ports {
		if p.Hub == want && p.Status == VdevNull && (inUse == nil || !inUse(p.Port)) {
			return p.Port, nil
		}
	}
	return 0, fmt.Errorf("no free %s port on vhci_hcd", want)
}

// Attach plugs a remote device into a virtual port. sockfd must be a connected
// stream socket already past the import handshake; the kernel takes its own reference.
func (s *Sysfs) Attach(port int, sockfd uintptr, devid, speed uint32) error {
	return s.write(filepath.Join(s.vhciDir(), "attach"), fmt.Sprintf("%d %d %d %d", port, sockfd, devid, speed))
}

// Detach unplugs a virtual port.
func (s *Sysfs) Detach(port int) error {
	return s.write(filepath.Join(s.vhciDir(), "detach"), strconv.Itoa(port))
}

// Port returns the current state of one port.
func (s *Sysfs) Port(port int) (VPort, error) {
	ports, err := s.Ports()
	if err != nil {
		return VPort{}, err
	}
	for _, p := range ports {
		if p.Port == port {
			return p, nil
		}
	}
	return VPort{}, fmt.Errorf("vhci port %d not found", port)
}
