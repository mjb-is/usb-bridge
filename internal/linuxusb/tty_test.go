package linuxusb

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"
)

func TestTTYsCP210x(t *testing.T) {
	s := fakeTree(t)
	dev := filepath.Join(s.Root, "devices/pci0000:00/usb3/3-1")
	os.MkdirAll(filepath.Join(dev, "3-1:1.0/ttyUSB0/tty/ttyUSB0"), 0o755)
	got, err := s.TTYs("3-1")
	if err != nil {
		t.Fatal(err)
	}
	if want := []string{"/dev/ttyUSB0"}; !reflect.DeepEqual(got, want) {
		t.Fatalf("got %v, want %v", got, want)
	}
}

func TestTTYsCDCACM(t *testing.T) {
	s := fakeTree(t)
	dev := filepath.Join(s.Root, "devices/pci0000:00/usb3/3-1")
	// A CDC ACM device: a control interface with the tty, and a data interface.
	os.MkdirAll(filepath.Join(dev, "3-1:1.0/tty/ttyACM2"), 0o755)
	os.MkdirAll(filepath.Join(dev, "3-1:1.1"), 0o755)
	got, err := s.TTYs("3-1")
	if err != nil {
		t.Fatal(err)
	}
	if want := []string{"/dev/ttyACM2"}; !reflect.DeepEqual(got, want) {
		t.Fatalf("got %v, want %v", got, want)
	}
}

func TestTTYsOrderAndFiltering(t *testing.T) {
	s := fakeTree(t)
	dev := filepath.Join(s.Root, "devices/pci0000:00/usb3/3-1")
	// An FT2232 style device: two ports, interface 10 sorts after 2 by number.
	os.MkdirAll(filepath.Join(dev, "3-1:1.10/ttyUSB3"), 0o755)
	os.MkdirAll(filepath.Join(dev, "3-1:1.1/ttyUSB1"), 0o755)
	os.MkdirAll(filepath.Join(dev, "3-1:1.2/ttyUSB2"), 0o755)
	os.MkdirAll(filepath.Join(dev, "3-1:1.3/net"), 0o755) // not a tty
	os.MkdirAll(filepath.Join(dev, "3-1:1.4/tty/ttyS9"), 0o755)
	got, err := s.TTYs("3-1")
	if err != nil {
		t.Fatal(err)
	}
	if want := []string{"/dev/ttyUSB1", "/dev/ttyUSB2", "/dev/ttyUSB3"}; !reflect.DeepEqual(got, want) {
		t.Fatalf("got %v, want %v", got, want)
	}
}

func TestTTYsNoneAndInvalid(t *testing.T) {
	s := fakeTree(t)
	got, err := s.TTYs("3-1")
	if err != nil || len(got) != 0 {
		t.Fatalf("want none, got %v %v", got, err)
	}
	if _, err := s.TTYs("../etc"); err == nil {
		t.Fatal("invalid busid accepted")
	}
	if _, err := s.TTYs("9-9"); err == nil {
		t.Fatal("missing device should be an error")
	}
}
