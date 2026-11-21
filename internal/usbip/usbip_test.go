package usbip

import (
	"bytes"
	"encoding/binary"
	"errors"
	"net"
	"strings"
	"testing"
)

func sample() Device {
	return Device{
		Path: "/sys/devices/pci0000:00/0000:00:1d.0/usb3/3-1", BusID: "3-1",
		BusNum: 3, DevNum: 2, Speed: SpeedFull, IDVendor: 0x10c4, IDProduct: 0xea60, BCDDevice: 0x0100,
		ConfigurationValue: 1, NumConfigurations: 1,
		Interfaces: []Interface{{Class: 0xff, SubClass: 0, Protocol: 0}},
	}
}

func TestDeviceSize(t *testing.T) {
	if DeviceSize != 312 {
		t.Fatalf("DeviceSize = %d, want 312 (usbip_usb_device)", DeviceSize)
	}
}

func TestDeviceRoundTrip(t *testing.T) {
	d := sample()
	d.NumInterfaces = 1
	b, err := MarshalDevice(&d)
	if err != nil {
		t.Fatal(err)
	}
	// Spot check the wire layout against the C struct offsets.
	if got := binary.BigEndian.Uint32(b[288:]); got != 3 {
		t.Errorf("busnum at offset 288 = %d", got)
	}
	if got := binary.BigEndian.Uint16(b[300:]); got != 0x10c4 {
		t.Errorf("idVendor at offset 300 = %#x", got)
	}
	if b[311] != 1 {
		t.Errorf("bNumInterfaces at offset 311 = %d", b[311])
	}
	got, err := UnmarshalDevice(b)
	if err != nil {
		t.Fatal(err)
	}
	got.Interfaces = d.Interfaces
	if got.BusID != d.BusID || got.Path != d.Path || got.DevID() != 3<<16|2 || got.IDProduct != 0xea60 {
		t.Fatalf("round trip mismatch: %+v", got)
	}
}

func TestStringTooLong(t *testing.T) {
	d := sample()
	d.BusID = strings.Repeat("x", 32)
	if _, err := MarshalDevice(&d); !errors.Is(err, ErrProtocol) {
		t.Fatalf("want ErrProtocol for a 32 byte busid, got %v", err)
	}
	var buf bytes.Buffer
	if err := WriteReqImport(&buf, strings.Repeat("y", 40)); err == nil {
		t.Fatal("want error for long busid in import")
	}
}

func TestDevlistRoundTrip(t *testing.T) {
	devs := []Device{sample(), {BusID: "1-2", Speed: SpeedHigh, Interfaces: []Interface{{8, 6, 0x50}, {3, 1, 1}}}}
	var buf bytes.Buffer
	if err := WriteRepDevlist(&buf, devs); err != nil {
		t.Fatal(err)
	}
	if want := 8 + 4 + 2*DeviceSize + 3*InterfaceSize; buf.Len() != want {
		t.Fatalf("reply is %d bytes, want %d", buf.Len(), want)
	}
	h, err := ReadHeader(&buf)
	if err != nil || h.Code != OpRepDevlist || h.Version != Version {
		t.Fatalf("header %+v err %v", h, err)
	}
	got, err := ReadRepDevlist(&buf)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 2 || len(got[1].Interfaces) != 2 || got[1].Interfaces[0].Protocol != 0x50 {
		t.Fatalf("got %+v", got)
	}
}

func TestDevlistLimit(t *testing.T) {
	var buf bytes.Buffer
	binary.Write(&buf, binary.BigEndian, uint32(maxDevices+1))
	if _, err := ReadRepDevlist(&buf); !errors.Is(err, ErrProtocol) {
		t.Fatalf("want ErrProtocol, got %v", err)
	}
}

func TestReqDevlistIsBareHeader(t *testing.T) {
	var buf bytes.Buffer
	if err := WriteReqDevlist(&buf); err != nil {
		t.Fatal(err)
	}
	want := []byte{0x01, 0x11, 0x80, 0x05, 0, 0, 0, 0}
	if !bytes.Equal(buf.Bytes(), want) {
		t.Fatalf("got % x want % x", buf.Bytes(), want)
	}
}

func TestImportOverPipe(t *testing.T) {
	c, s := net.Pipe()
	defer c.Close()
	defer s.Close()
	go func() {
		h, err := ReadHeader(s)
		if err != nil || h.Code != OpReqImport {
			return
		}
		busid, _ := ReadReqImportBody(s)
		d := sample()
		if busid != d.BusID {
			WriteRepImport(s, StNoDev, nil)
			return
		}
		WriteRepImport(s, StOK, &d)
	}()
	d, err := Import(c, "3-1")
	if err != nil {
		t.Fatal(err)
	}
	if d.IDVendor != 0x10c4 {
		t.Fatalf("got %+v", d)
	}
}

func TestImportStatusError(t *testing.T) {
	c, s := net.Pipe()
	defer c.Close()
	defer s.Close()
	go func() {
		ReadHeader(s)
		ReadReqImportBody(s)
		WriteRepImport(s, StDevBusy, nil)
	}()
	_, err := Import(c, "9-9")
	var se *StatusError
	if !errors.As(err, &se) || se.Status != StDevBusy {
		t.Fatalf("want busy StatusError, got %v", err)
	}
}

func TestSpeedFromSysfs(t *testing.T) {
	cases := map[string]uint32{"1.5": SpeedLow, "12": SpeedFull, "480": SpeedHigh, "5000": SpeedSuper, "10000": SpeedSuperPlus, "?": SpeedUnknown}
	for in, want := range cases {
		if got := SpeedFromSysfs(in); got != want {
			t.Errorf("%q: got %d want %d", in, got, want)
		}
	}
}

func FuzzReadRepDevlist(f *testing.F) {
	var buf bytes.Buffer
	WriteRepDevlist(&buf, []Device{sample()})
	f.Add(buf.Bytes()[8:])
	f.Fuzz(func(t *testing.T, b []byte) {
		ReadRepDevlist(bytes.NewReader(b)) // must not panic
	})
}
