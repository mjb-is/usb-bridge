package linuxusb

import (
	"bufio"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/mjb-is/usb-bridge/internal/usbip"
)

func mk(t *testing.T, path, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
}

// fakeTree builds a minimal sysfs with one CP210x dongle on 3-1 bound to "usb",
// a root hub and an interface entry that must be skipped.
func fakeTree(t *testing.T) *Sysfs {
	root := t.TempDir()
	dev := filepath.Join(root, "devices/pci0000:00/usb3/3-1")
	attrs := map[string]string{
		"busnum": "3\n", "devnum": "2\n", "speed": "12\n", "idVendor": "10c4\n", "idProduct": "ea60\n",
		"bcdDevice": "0100\n", "bDeviceClass": "00\n", "bDeviceSubClass": "00\n", "bDeviceProtocol": "00\n",
		"bConfigurationValue": "1\n", "bNumConfigurations": "1\n", "manufacturer": "ITead\n",
		"product": "Sonoff Zigbee 3.0 USB Dongle Plus\n", "serial": "1c28abc\n",
	}
	for k, v := range attrs {
		mk(t, filepath.Join(dev, k), v)
	}
	mk(t, filepath.Join(dev, "3-1:1.0/bInterfaceClass"), "ff\n")
	mk(t, filepath.Join(dev, "3-1:1.0/bInterfaceSubClass"), "00\n")
	mk(t, filepath.Join(dev, "3-1:1.0/bInterfaceProtocol"), "00\n")
	drv := filepath.Join(root, "bus/usb/drivers/usb")
	os.MkdirAll(drv, 0o755)
	os.Symlink(drv, filepath.Join(dev, "driver"))
	links := filepath.Join(root, "bus/usb/devices")
	os.MkdirAll(links, 0o755)
	os.Symlink(dev, filepath.Join(links, "3-1"))
	os.Symlink(filepath.Join(root, "devices/pci0000:00/usb3"), filepath.Join(links, "usb3"))
	os.Symlink(filepath.Join(dev, "3-1:1.0"), filepath.Join(links, "3-1:1.0"))
	return &Sysfs{Root: root}
}

// A device attached from another machine sits below vhci_hcd and must not be
// offered for sharing (sharing it again would loop it back over the network).
func TestDevicesSkipsAttached(t *testing.T) {
	s := fakeTree(t)
	vdev := filepath.Join(s.Root, "devices/platform/vhci_hcd.0/usb9/9-1")
	for k, v := range map[string]string{"busnum": "9\n", "devnum": "2\n", "speed": "480\n", "idVendor": "46f4\n",
		"idProduct": "0001\n", "bcdDevice": "0000\n", "bDeviceClass": "00\n", "bDeviceSubClass": "00\n",
		"bDeviceProtocol": "00\n", "bConfigurationValue": "1\n", "bNumConfigurations": "1\n"} {
		mk(t, filepath.Join(vdev, k), v)
	}
	os.Symlink(vdev, filepath.Join(s.Root, "bus/usb/devices", "9-1"))
	devs, err := s.Devices()
	if err != nil {
		t.Fatal(err)
	}
	if len(devs) != 1 || devs[0].BusID != "3-1" {
		t.Fatalf("want only 3-1, got %+v", devs)
	}
}

func TestDevices(t *testing.T) {
	s := fakeTree(t)
	devs, err := s.Devices()
	if err != nil {
		t.Fatal(err)
	}
	if len(devs) != 1 {
		t.Fatalf("want 1 device, got %d: %+v", len(devs), devs)
	}
	d := devs[0]
	if d.IDVendor != 0x10c4 || d.IDProduct != 0xea60 || d.BusNum != 3 || d.DevNum != 2 || d.Speed != usbip.SpeedFull {
		t.Fatalf("bad fields %+v", d)
	}
	if d.Driver != "usb" || d.Serial != "1c28abc" || len(d.Interfaces) != 1 || d.Interfaces[0].Class != 0xff {
		t.Fatalf("bad extras %+v", d)
	}
	if d.Key() != "10c4:ea60:1c28abc" {
		t.Fatalf("key %q", d.Key())
	}
	if !strings.HasPrefix(d.Path, "/sys/devices/") {
		t.Fatalf("path %q should be a /sys path", d.Path)
	}
}

func TestValidBusID(t *testing.T) {
	good := []string{"1-1", "3-1.4", "10-2.3.1"}
	bad := []string{"", "usb1", "1-1:1.0", "../1-1", "1-", "-1", "1-1;rm", "1-1\n"}
	for _, g := range good {
		if !ValidBusID(g) {
			t.Errorf("%q should be valid", g)
		}
	}
	for _, b := range bad {
		if ValidBusID(b) {
			t.Errorf("%q should be invalid", b)
		}
	}
}

func TestBindWritesInOrder(t *testing.T) {
	s := fakeTree(t)
	host := filepath.Join(s.Root, "bus/usb/drivers/usbip-host")
	for _, f := range []string{"match_busid", "bind", "unbind", "rebind"} {
		mk(t, filepath.Join(host, f), "")
	}
	mk(t, filepath.Join(s.Root, "bus/usb/drivers/usb/unbind"), "")
	if err := s.Bind("3-1"); err != nil {
		t.Fatal(err)
	}
	check := func(p, want string) {
		b, _ := os.ReadFile(p)
		if string(b) != want {
			t.Errorf("%s = %q, want %q", p, b, want)
		}
	}
	check(filepath.Join(host, "match_busid"), "add 3-1")
	check(filepath.Join(s.Root, "bus/usb/drivers/usb/unbind"), "3-1")
	check(filepath.Join(host, "bind"), "3-1")
}

func TestBindRefusesBadBusID(t *testing.T) {
	s := fakeTree(t)
	if err := s.Bind("../../etc"); err == nil {
		t.Fatal("want error")
	}
}

func TestParseInterfaces(t *testing.T) {
	dev := make([]byte, 18)
	dev[0], dev[1] = 18, 1
	cfg := []byte{9, 2, 32, 0, 2, 1, 0, 0x80, 50}
	if0 := []byte{9, 4, 0, 0, 2, 8, 6, 0x50, 0}
	ep := []byte{7, 5, 0x81, 2, 0, 2, 0}
	if0alt1 := []byte{9, 4, 0, 1, 2, 8, 6, 0x62, 0} // alternate setting: skipped
	if1 := []byte{9, 4, 1, 0, 1, 3, 1, 1, 0}
	cfg2 := []byte{9, 2, 18, 0, 1, 2, 0, 0x80, 50}
	if2 := []byte{9, 4, 0, 0, 0, 0xff, 0, 0, 0} // second configuration: ignored
	var b []byte
	for _, p := range [][]byte{dev, cfg, if0, ep, if0alt1, if1, cfg2, if2} {
		b = append(b, p...)
	}
	got := ParseInterfaces(b)
	if len(got) != 2 || got[0].Class != 8 || got[0].Protocol != 0x50 || got[1].Class != 3 {
		t.Fatalf("got %+v", got)
	}
	if ParseInterfaces(b[:10]) != nil {
		t.Fatal("short input should give nil")
	}
	bad := append(append([]byte{}, dev...), 0, 4) // zero length descriptor must not loop
	if len(ParseInterfaces(bad)) != 0 {
		t.Fatal("zero length descriptor")
	}
}

func FuzzParseInterfaces(f *testing.F) {
	f.Add(make([]byte, 40))
	f.Fuzz(func(t *testing.T, b []byte) { ParseInterfaces(b) })
}

const statusSample = `hub port sta spd dev      sockfd local_busid
hs  0000 006 002 00030002 000005 5-1
hs  0001 004 000 00000000 000000 0-0
ss  0008 004 000 00000000 000000 0-0
`

func TestParseStatus(t *testing.T) {
	ports, err := ParseStatus(bufio.NewScanner(strings.NewReader(statusSample)))
	if err != nil {
		t.Fatal(err)
	}
	if len(ports) != 3 {
		t.Fatalf("got %d ports", len(ports))
	}
	p := ports[0]
	if p.Status != VdevUsed || p.DevID != 0x30002 || p.LocalBusID != "5-1" || p.Speed != 2 || p.SockFD != 5 {
		t.Fatalf("port 0 %+v", p)
	}
}

func TestFreePortBySpeed(t *testing.T) {
	root := t.TempDir()
	mk(t, filepath.Join(root, "devices/platform/vhci_hcd.0/status"), statusSample)
	mk(t, filepath.Join(root, "devices/platform/vhci_hcd.0/attach"), "")
	s := &Sysfs{Root: root}
	if p, err := s.FreePort(usbip.SpeedHigh); err != nil || p != 1 {
		t.Fatalf("high speed: port %d err %v", p, err)
	}
	if p, err := s.FreePort(usbip.SpeedSuper); err != nil || p != 8 {
		t.Fatalf("super speed: port %d err %v", p, err)
	}
	if err := s.Attach(1, 7, 0x30002, 2); err != nil {
		t.Fatal(err)
	}
	b, _ := os.ReadFile(filepath.Join(root, "devices/platform/vhci_hcd.0/attach"))
	if string(b) != "1 7 196610 2" {
		t.Fatalf("attach wrote %q", b)
	}
}
