package daemon

import (
	"encoding/json"
	"fmt"
	"regexp"
	"strconv"
	"strings"

	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

type usbipdState struct {
	Devices []struct {
		BusID           *string `json:"BusId"`
		ClientIPAddress *string `json:"ClientIPAddress"`
		Description     string  `json:"Description"`
		InstanceID      string  `json:"InstanceId"`
		PersistedGUID   *string `json:"PersistedGuid"`
	} `json:"Devices"`
}

var instRe = regexp.MustCompile(`(?i)^USB\\VID_([0-9A-F]{4})&PID_([0-9A-F]{4})(?:&[^\\]*)?\\(.*)$`)

// ParseUsbipdGUIDs maps busid to usbipd-win's persisted GUID for plugged-in,
// bound devices. The GUID is what unbinds a device after it is unplugged.
func ParseUsbipdGUIDs(b []byte) (map[string]string, error) {
	var st usbipdState
	if err := json.Unmarshal(b, &st); err != nil {
		return nil, fmt.Errorf("usbipd state: %w", err)
	}
	m := map[string]string{}
	for _, d := range st.Devices {
		if d.BusID != nil && *d.BusID != "" && d.PersistedGUID != nil && *d.PersistedGUID != "" {
			m[*d.BusID] = *d.PersistedGUID
		}
	}
	return m, nil
}

var guidRe = regexp.MustCompile(`^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$`)

// ValidGUID reports whether s is a plain GUID (safe as a command argument).
func ValidGUID(s string) bool { return guidRe.MatchString(s) }

// ParseUsbipdState turns `usbipd state` JSON (usbipd-win 4 and later) into host devices.
func ParseUsbipdState(b []byte) ([]HostDevice, error) {
	var st usbipdState
	if err := json.Unmarshal(b, &st); err != nil {
		return nil, fmt.Errorf("usbipd state: %w", err)
	}
	var out []HostDevice
	for _, d := range st.Devices {
		if d.BusID == nil || *d.BusID == "" {
			continue // persisted but not plugged in
		}
		m := instRe.FindStringSubmatch(d.InstanceID)
		if m == nil {
			continue
		}
		serial := m[3]
		// Windows invents an instance path like "5&1a2b3c&0&2" when the device has no serial.
		if strings.Contains(serial, "&") {
			serial = ""
		}
		hd := HostDevice{RemoteDevice: wire.RemoteDevice{
			BusID: *d.BusID, VID: strings.ToLower(m[1]), PID: strings.ToLower(m[2]), Serial: serial,
			Product: d.Description, InUse: d.ClientIPAddress != nil, Present: true,
		}}
		hd.Key = hd.VID + ":" + hd.PID
		if serial != "" {
			hd.Key += ":" + serial
		}
		hd.Dev = usbip.Device{BusID: *d.BusID}
		hd.Instance = d.InstanceID
		if d.PersistedGUID != nil {
			hd.Driver = "shared"
		}
		out = append(out, hd)
	}
	return out, nil
}

// Parsers for Windows tool output live in an untagged file so they are unit
// tested on every platform.

var portRe = regexp.MustCompile(`(?i)port\s*[:#]?\s*(\d+)`)

// ParseAttachPort reads the port number from `usbip attach` output: either a
// bare number (--terse) or text like "successfully attached to port 1".
// It returns 0 when no port is found.
func ParseAttachPort(out string) int {
	s := strings.TrimSpace(out)
	if n, err := strconv.Atoi(s); err == nil && n > 0 {
		return n
	}
	if m := portRe.FindStringSubmatch(s); m != nil {
		n, _ := strconv.Atoi(m[1])
		return n
	}
	return 0
}
