package daemon

import (
	"errors"
	"fmt"
	"sort"
	"strings"
)

// Finding the COM port of a USB device on Windows. usbipd-win gives each
// device's instance id ("USB\VID_10C4&PID_EA60\0001"). Windows keeps what the
// driver learned under HKLM\SYSTEM\CurrentControlSet\Enum:
//   - a single interface adapter (CP210x, CH34x, FTDI) has PortName in
//     Enum\USB\VID_x&PID_y\<instance>\Device Parameters;
//   - a composite device (a CDC ACM serial port among other interfaces) has
//     the port under a child, Enum\USB\VID_x&PID_y&MI_00\<ParentIdPrefix>&0000,
//     where ParentIdPrefix is a value of the parent's key.
//
// HKLM\HARDWARE\DEVICEMAP\SERIALCOMM lists the ports that exist now, which
// tells a live port from a name a driver remembers.
// This file has no Windows calls (the registry is behind an interface), so
// the rules are unit tested on every platform.

type winRegistry interface {
	// SubKeys lists the names of the subkeys of an HKLM key.
	SubKeys(path string) []string
	// Value reads a string value; ok is false when it is not there.
	Value(path, name string) (string, bool)
	// Values lists the string values of a key.
	Values(path string) []string
}

const (
	winEnumUSB  = `SYSTEM\CurrentControlSet\Enum\USB`
	winSerialDM = `HARDWARE\DEVICEMAP\SERIALCOMM`
)

// winComPort returns the COM port name ("COM3") for the USB device with the
// given instance id.
func winComPort(r winRegistry, instance string) (string, error) {
	m := instRe.FindStringSubmatch(instance)
	if m == nil {
		return "", fmt.Errorf("cannot read the device instance id %q", instance)
	}
	model := "VID_" + strings.ToUpper(m[1]) + "&PID_" + strings.ToUpper(m[2])
	modelKey := winEnumUSB + `\` + findSub(r, winEnumUSB, model)
	base := modelKey + `\` + findSub(r, modelKey, m[3])
	var ports []string
	if pn, ok := r.Value(base+`\Device Parameters`, "PortName"); ok && pn != "" {
		ports = append(ports, pn)
	} else if prefix, ok := r.Value(base, "ParentIdPrefix"); ok && prefix != "" {
		// Composite device: the serial interfaces are children of this one.
		children := []string{}
		for _, k := range r.SubKeys(winEnumUSB) {
			if strings.HasPrefix(strings.ToUpper(k), model+"&MI_") {
				children = append(children, k)
			}
		}
		sort.Strings(children)
		for _, k := range children {
			for _, in := range r.SubKeys(winEnumUSB + `\` + k) {
				if !strings.HasPrefix(strings.ToLower(in), strings.ToLower(prefix)) {
					continue
				}
				if pn, ok := r.Value(winEnumUSB+`\`+k+`\`+in+`\Device Parameters`, "PortName"); ok && pn != "" {
					ports = append(ports, pn)
				}
			}
		}
	}
	if len(ports) == 0 {
		return "", fmt.Errorf("Windows has no COM port for this device (its serial driver may not be installed, or usbipd-win still has it bound)")
	}
	live := map[string]bool{}
	for _, v := range r.Values(winSerialDM) {
		live[strings.ToUpper(v)] = true
	}
	for _, p := range ports {
		if live[strings.ToUpper(p)] {
			return p, nil
		}
	}
	return "", fmt.Errorf("%w: %s is not present now (is the device still bound to usbipd-win? it must be unbound for serial mode)", errPortRemembered, ports[0])
}

// errPortRemembered is wrapped when Windows remembers a COM port for the device
// but the port is not there now. That is how an adapter looks while usbipd-win
// has it bound for USB/IP, so it still counts as a serial adapter.
var errPortRemembered = errors.New("Windows remembers a COM port for this device")

// findSub returns the subkey of path equal to name ignoring case, or name.
func findSub(r winRegistry, path, name string) string {
	for _, k := range r.SubKeys(path) {
		if strings.EqualFold(k, name) {
			return k
		}
	}
	return name
}
