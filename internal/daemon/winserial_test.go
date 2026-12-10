package daemon

import (
	"errors"
	"strings"
	"testing"
)

// fakeReg is a tiny registry: a key maps to its values, and a key exists
// when it or a longer path is in the map.
type fakeReg map[string]map[string]string

func (f fakeReg) SubKeys(path string) []string {
	seen := map[string]bool{}
	var out []string
	pre := strings.ToLower(path) + `\`
	for k := range f {
		if strings.HasPrefix(strings.ToLower(k), pre) {
			name, _, _ := strings.Cut(k[len(pre):], `\`)
			if !seen[name] {
				seen[name] = true
				out = append(out, name)
			}
		}
	}
	return out
}

func (f fakeReg) Value(path, name string) (string, bool) {
	for k, v := range f {
		if strings.EqualFold(k, path) {
			s, ok := v[name]
			return s, ok
		}
	}
	return "", false
}

func (f fakeReg) Values(path string) []string {
	var out []string
	for k, v := range f {
		if strings.EqualFold(k, path) {
			for _, s := range v {
				out = append(out, s)
			}
		}
	}
	return out
}

func TestWinComPortSingleInterface(t *testing.T) {
	r := fakeReg{
		winEnumUSB + `\VID_10C4&PID_EA60\0001\Device Parameters`: {"PortName": "COM5"},
		winSerialDM: {`\Device\Silabser0`: "COM5"},
	}
	got, err := winComPort(r, `USB\VID_10C4&PID_EA60\0001`)
	if err != nil || got != "COM5" {
		t.Fatalf("got %q, %v", got, err)
	}
}

func TestWinComPortCompositeCDC(t *testing.T) {
	r := fakeReg{
		winEnumUSB + `\VID_303A&PID_1001\ABC`:                                       {"ParentIdPrefix": "7&2a3b4c5d&0"},
		winEnumUSB + `\VID_303A&PID_1001&MI_00\7&2a3b4c5d&0&0000\Device Parameters`: {"PortName": "COM12"},
		winEnumUSB + `\VID_303A&PID_1001&MI_02\7&2a3b4c5d&0&0002`:                   {},
		winEnumUSB + `\VID_303A&PID_1001&MI_00\9&ffff&0&0000\Device Parameters`:     {"PortName": "COM99"}, // another device
		winSerialDM: {`\Device\USBSER000`: "COM12"},
	}
	got, err := winComPort(r, `USB\VID_303A&PID_1001\ABC`)
	if err != nil || got != "COM12" {
		t.Fatalf("got %q, %v", got, err)
	}
}

func TestWinComPortRememberedButGone(t *testing.T) {
	// The driver remembers COM5 but it does not exist now (the device is bound to usbipd-win).
	r := fakeReg{
		winEnumUSB + `\VID_10C4&PID_EA60\0001\Device Parameters`: {"PortName": "COM5"},
		winSerialDM: {},
	}
	_, err := winComPort(r, `USB\VID_10C4&PID_EA60\0001`)
	if err == nil || !strings.Contains(err.Error(), "usbipd-win") {
		t.Fatalf("want an error naming usbipd-win, got %v", err)
	}
	// Sharing as a serial port is still allowed for this device: it is an
	// adapter that usbipd-win holds, which a share in USB/IP mode does.
	if !errors.Is(err, errPortRemembered) {
		t.Fatalf("a remembered but absent port must be told apart from no port at all: %v", err)
	}
	// No port was ever installed: not the same case.
	r2 := fakeReg{winEnumUSB + `\VID_10C4&PID_EA60\0001`: {}}
	if _, err := winComPort(r2, `USB\VID_10C4&PID_EA60\0001`); errors.Is(err, errPortRemembered) {
		t.Fatal("no driver at all must not count as a remembered port")
	}
}

func TestWinComPortNoDriverAndBadID(t *testing.T) {
	r := fakeReg{winEnumUSB + `\VID_10C4&PID_EA60\0001`: {}}
	if _, err := winComPort(r, `USB\VID_10C4&PID_EA60\0001`); err == nil {
		t.Fatal("want an error with no PortName")
	}
	if _, err := winComPort(r, `PCI\whatever`); err == nil {
		t.Fatal("want an error for a bad instance id")
	}
}

func TestWinComPortCaseInsensitive(t *testing.T) {
	r := fakeReg{
		winEnumUSB + `\VID_10c4&PID_ea60\abc\Device Parameters`: {"PortName": "COM7"},
		winSerialDM: {"x": "com7"},
	}
	got, err := winComPort(r, `USB\VID_10C4&PID_EA60\ABC`)
	if err != nil || got != "COM7" {
		t.Fatalf("got %q, %v", got, err)
	}
}
