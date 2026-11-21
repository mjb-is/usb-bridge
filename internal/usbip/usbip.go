// Package usbip encodes and decodes the USB/IP management protocol
// (OP_REQ_DEVLIST, OP_REP_DEVLIST, OP_REQ_IMPORT, OP_REP_IMPORT) used before a
// connection is handed to the kernel. After a successful import the stream
// carries URB traffic (USBIP_CMD_SUBMIT and friends) that this project never
// parses: it is pumped byte for byte between the kernel and the tunnel.
//
// All fields are big endian. Layouts follow the Linux usbip userspace tools
// (tools/usb/usbip/src/usbip_network.h) and are byte compatible with them and
// with usbip-win2 and usbipd-win.
package usbip

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

// Version is the protocol version every known implementation sends.
const Version = 0x0111

// Operation codes.
const (
	OpReqDevlist uint16 = 0x8005
	OpRepDevlist uint16 = 0x0005
	OpReqImport  uint16 = 0x8003
	OpRepImport  uint16 = 0x0003
)

// Status codes carried in the op header.
const (
	StOK      uint32 = 0x00
	StNA      uint32 = 0x01
	StDevBusy uint32 = 0x02
	StDevErr  uint32 = 0x03
	StNoDev   uint32 = 0x04
	StError   uint32 = 0x05
)

// USB device speeds, matching enum usb_device_speed in the kernel.
const (
	SpeedUnknown   uint32 = 0
	SpeedLow       uint32 = 1
	SpeedFull      uint32 = 2
	SpeedHigh      uint32 = 3
	SpeedWireless  uint32 = 4
	SpeedSuper     uint32 = 5
	SpeedSuperPlus uint32 = 6
)

const (
	pathSize  = 256
	busIDSize = 32
	// DeviceSize is the wire size of a usbip_usb_device record.
	DeviceSize = pathSize + busIDSize + 4*3 + 2*3 + 6
	// InterfaceSize is the wire size of a usbip_usb_interface record.
	InterfaceSize = 4
	headerSize    = 8
	// maxDevices bounds a device list so a hostile peer cannot make us allocate
	// without limit.
	maxDevices = 1024
)

// Header is the common op header.
type Header struct {
	Version uint16
	Code    uint16
	Status  uint32
}

// Interface is one usbip_usb_interface record.
type Interface struct {
	Class    uint8
	SubClass uint8
	Protocol uint8
}

// Device is one usbip_usb_device record plus, in a device list, its interfaces.
type Device struct {
	Path               string
	BusID              string
	BusNum             uint32
	DevNum             uint32
	Speed              uint32
	IDVendor           uint16
	IDProduct          uint16
	BCDDevice          uint16
	DeviceClass        uint8
	DeviceSubClass     uint8
	DeviceProtocol     uint8
	ConfigurationValue uint8
	NumConfigurations  uint8
	NumInterfaces      uint8
	Interfaces         []Interface
}

// DevID is the value vhci_hcd expects in its attach file.
func (d *Device) DevID() uint32 { return d.BusNum<<16 | d.DevNum }

// ErrProtocol is returned for malformed or unexpected messages.
var ErrProtocol = errors.New("usbip: protocol error")

// WriteHeader writes an op header.
func WriteHeader(w io.Writer, code uint16, status uint32) error {
	var b [headerSize]byte
	binary.BigEndian.PutUint16(b[0:], Version)
	binary.BigEndian.PutUint16(b[2:], code)
	binary.BigEndian.PutUint32(b[4:], status)
	_, err := w.Write(b[:])
	return err
}

// ReadHeader reads an op header. It does not check the version: callers
// decide, because some peers send other minor versions.
func ReadHeader(r io.Reader) (Header, error) {
	var b [headerSize]byte
	if _, err := io.ReadFull(r, b[:]); err != nil {
		return Header{}, err
	}
	return Header{
		Version: binary.BigEndian.Uint16(b[0:]),
		Code:    binary.BigEndian.Uint16(b[2:]),
		Status:  binary.BigEndian.Uint32(b[4:]),
	}, nil
}

func putString(dst []byte, s string) error {
	if len(s) >= len(dst) { // keep a terminating NUL like the C tools
		return fmt.Errorf("%w: %q longer than %d bytes", ErrProtocol, s, len(dst)-1)
	}
	copy(dst, s)
	return nil
}

func getString(src []byte) string {
	if i := bytes.IndexByte(src, 0); i >= 0 {
		src = src[:i]
	}
	return string(src)
}

// MarshalDevice encodes the fixed device record (without interfaces).
func MarshalDevice(d *Device) ([]byte, error) {
	b := make([]byte, DeviceSize)
	if err := putString(b[0:pathSize], d.Path); err != nil {
		return nil, err
	}
	if err := putString(b[pathSize:pathSize+busIDSize], d.BusID); err != nil {
		return nil, err
	}
	o := pathSize + busIDSize
	binary.BigEndian.PutUint32(b[o:], d.BusNum)
	binary.BigEndian.PutUint32(b[o+4:], d.DevNum)
	binary.BigEndian.PutUint32(b[o+8:], d.Speed)
	binary.BigEndian.PutUint16(b[o+12:], d.IDVendor)
	binary.BigEndian.PutUint16(b[o+14:], d.IDProduct)
	binary.BigEndian.PutUint16(b[o+16:], d.BCDDevice)
	b[o+18] = d.DeviceClass
	b[o+19] = d.DeviceSubClass
	b[o+20] = d.DeviceProtocol
	b[o+21] = d.ConfigurationValue
	b[o+22] = d.NumConfigurations
	b[o+23] = d.NumInterfaces
	return b, nil
}

// UnmarshalDevice decodes the fixed device record.
func UnmarshalDevice(b []byte) (Device, error) {
	if len(b) != DeviceSize {
		return Device{}, fmt.Errorf("%w: device record is %d bytes, want %d", ErrProtocol, len(b), DeviceSize)
	}
	o := pathSize + busIDSize
	return Device{
		Path:               getString(b[0:pathSize]),
		BusID:              getString(b[pathSize : pathSize+busIDSize]),
		BusNum:             binary.BigEndian.Uint32(b[o:]),
		DevNum:             binary.BigEndian.Uint32(b[o+4:]),
		Speed:              binary.BigEndian.Uint32(b[o+8:]),
		IDVendor:           binary.BigEndian.Uint16(b[o+12:]),
		IDProduct:          binary.BigEndian.Uint16(b[o+14:]),
		BCDDevice:          binary.BigEndian.Uint16(b[o+16:]),
		DeviceClass:        b[o+18],
		DeviceSubClass:     b[o+19],
		DeviceProtocol:     b[o+20],
		ConfigurationValue: b[o+21],
		NumConfigurations:  b[o+22],
		NumInterfaces:      b[o+23],
	}, nil
}

// ReadDevice reads one fixed device record.
func ReadDevice(r io.Reader) (Device, error) {
	b := make([]byte, DeviceSize)
	if _, err := io.ReadFull(r, b); err != nil {
		return Device{}, err
	}
	return UnmarshalDevice(b)
}

// WriteReqDevlist sends OP_REQ_DEVLIST (a bare header: the request has no body).
func WriteReqDevlist(w io.Writer) error {
	return WriteHeader(w, OpReqDevlist, StOK)
}

// WriteRepDevlist sends OP_REP_DEVLIST with the given devices and interfaces.
func WriteRepDevlist(w io.Writer, devs []Device) error {
	var buf bytes.Buffer
	if err := WriteHeader(&buf, OpRepDevlist, StOK); err != nil {
		return err
	}
	var n [4]byte
	binary.BigEndian.PutUint32(n[:], uint32(len(devs)))
	buf.Write(n[:])
	for i := range devs {
		d := devs[i]
		d.NumInterfaces = uint8(len(d.Interfaces))
		rec, err := MarshalDevice(&d)
		if err != nil {
			return err
		}
		buf.Write(rec)
		for _, it := range d.Interfaces {
			buf.Write([]byte{it.Class, it.SubClass, it.Protocol, 0})
		}
	}
	_, err := w.Write(buf.Bytes())
	return err
}

// ReadRepDevlist reads the body of OP_REP_DEVLIST after its header.
func ReadRepDevlist(r io.Reader) ([]Device, error) {
	var n [4]byte
	if _, err := io.ReadFull(r, n[:]); err != nil {
		return nil, err
	}
	count := binary.BigEndian.Uint32(n[:])
	if count > maxDevices {
		return nil, fmt.Errorf("%w: %d devices in list", ErrProtocol, count)
	}
	devs := make([]Device, 0, count)
	for i := uint32(0); i < count; i++ {
		d, err := ReadDevice(r)
		if err != nil {
			return nil, err
		}
		for j := 0; j < int(d.NumInterfaces); j++ {
			var ib [InterfaceSize]byte
			if _, err := io.ReadFull(r, ib[:]); err != nil {
				return nil, err
			}
			d.Interfaces = append(d.Interfaces, Interface{Class: ib[0], SubClass: ib[1], Protocol: ib[2]})
		}
		devs = append(devs, d)
	}
	return devs, nil
}

// WriteReqImport sends OP_REQ_IMPORT for busid.
func WriteReqImport(w io.Writer, busid string) error {
	b := make([]byte, headerSize+busIDSize)
	binary.BigEndian.PutUint16(b[0:], Version)
	binary.BigEndian.PutUint16(b[2:], OpReqImport)
	if err := putString(b[headerSize:], busid); err != nil {
		return err
	}
	_, err := w.Write(b)
	return err
}

// ReadReqImportBody reads the busid that follows an OP_REQ_IMPORT header.
func ReadReqImportBody(r io.Reader) (string, error) {
	var b [busIDSize]byte
	if _, err := io.ReadFull(r, b[:]); err != nil {
		return "", err
	}
	return getString(b[:]), nil
}

// WriteRepImport sends OP_REP_IMPORT. On a non-OK status no device follows.
func WriteRepImport(w io.Writer, status uint32, d *Device) error {
	var buf bytes.Buffer
	if err := WriteHeader(&buf, OpRepImport, status); err != nil {
		return err
	}
	if status == StOK {
		rec, err := MarshalDevice(d)
		if err != nil {
			return err
		}
		buf.Write(rec)
	}
	_, err := w.Write(buf.Bytes())
	return err
}

// Import performs the client side of an import on an open stream and returns
// the device the server exported.
func Import(rw io.ReadWriter, busid string) (Device, error) {
	if err := WriteReqImport(rw, busid); err != nil {
		return Device{}, err
	}
	h, err := ReadHeader(rw)
	if err != nil {
		return Device{}, err
	}
	if h.Code != OpRepImport {
		return Device{}, fmt.Errorf("%w: reply code %#04x to import", ErrProtocol, h.Code)
	}
	if h.Status != StOK {
		return Device{}, &StatusError{Status: h.Status}
	}
	d, err := ReadDevice(rw)
	if err != nil {
		return Device{}, err
	}
	if d.BusID != busid {
		return Device{}, fmt.Errorf("%w: imported %q but server sent %q", ErrProtocol, busid, d.BusID)
	}
	return d, nil
}

// Devlist performs the client side of a device list request.
func Devlist(rw io.ReadWriter) ([]Device, error) {
	if err := WriteReqDevlist(rw); err != nil {
		return nil, err
	}
	h, err := ReadHeader(rw)
	if err != nil {
		return nil, err
	}
	if h.Code != OpRepDevlist {
		return nil, fmt.Errorf("%w: reply code %#04x to devlist", ErrProtocol, h.Code)
	}
	if h.Status != StOK {
		return nil, &StatusError{Status: h.Status}
	}
	return ReadRepDevlist(rw)
}

// StatusError is a non-OK status from the server.
type StatusError struct{ Status uint32 }

func (e *StatusError) Error() string {
	return "usbip: server replied " + StatusText(e.Status)
}

// StatusText names a status code.
func StatusText(s uint32) string {
	switch s {
	case StOK:
		return "ok"
	case StNA:
		return "device not available"
	case StDevBusy:
		return "device busy (already in use)"
	case StDevErr:
		return "device in error state"
	case StNoDev:
		return "device not found"
	case StError:
		return "unexpected error"
	}
	return fmt.Sprintf("status %d", s)
}

// SpeedFromSysfs maps the Linux sysfs "speed" attribute (Mbit/s) to a speed code.
func SpeedFromSysfs(s string) uint32 {
	switch s {
	case "1.5":
		return SpeedLow
	case "12":
		return SpeedFull
	case "480":
		return SpeedHigh
	case "53.3-480":
		return SpeedWireless
	case "5000":
		return SpeedSuper
	case "10000", "20000":
		return SpeedSuperPlus
	}
	return SpeedUnknown
}

// SpeedText gives a human name for a speed code.
func SpeedText(s uint32) string {
	switch s {
	case SpeedLow:
		return "low (1.5 Mbit/s)"
	case SpeedFull:
		return "full (12 Mbit/s)"
	case SpeedHigh:
		return "high (480 Mbit/s)"
	case SpeedWireless:
		return "wireless"
	case SpeedSuper:
		return "super (5 Gbit/s)"
	case SpeedSuperPlus:
		return "super+ (10 Gbit/s or more)"
	}
	return "unknown"
}
