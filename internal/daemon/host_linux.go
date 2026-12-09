//go:build linux

package daemon

import (
	"context"
	"errors"
	"fmt"
	"net"
	"os"
	"time"

	"github.com/mjb-is/usb-bridge/internal/linuxusb"
	"github.com/mjb-is/usb-bridge/internal/pump"
	"github.com/mjb-is/usb-bridge/internal/serialport"
	"github.com/mjb-is/usb-bridge/internal/sockpair"
	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

type linuxHost struct{ sys *linuxusb.Sysfs }

// NewHostBackend returns the platform host backend.
func NewHostBackend() HostBackend { return &linuxHost{sys: linuxusb.Default} }

func toHostDevice(d *linuxusb.LocalDevice) HostDevice {
	return HostDevice{
		RemoteDevice: wire.RemoteDevice{
			BusID: d.BusID, Key: d.Key(), VID: hex4(d.IDVendor), PID: hex4(d.IDProduct),
			Manufacturer: d.Manufacturer, Product: d.Product, Serial: d.Serial,
			Speed: d.Speed, Class: classText(d.DeviceClass, d.Interfaces),
			InUse: d.UsbipStatus == linuxusb.SdevUsed, Present: true,
		},
		Dev:    d.Device,
		Driver: d.Driver,
	}
}

func (h *linuxHost) Devices() ([]HostDevice, error) {
	devs, err := h.sys.Devices()
	if err != nil {
		return nil, err
	}
	out := make([]HostDevice, 0, len(devs))
	for i := range devs {
		if devs[i].DeviceClass == 0x09 { // hubs cannot be exported
			continue
		}
		out = append(out, toHostDevice(&devs[i]))
	}
	MarkTwins(out)
	return out, nil
}

// SerialName finds the tty the kernel made for the device.
func (h *linuxHost) SerialName(dev HostDevice) (string, error) {
	if dev.Driver == "usbip-host" {
		return "", fmt.Errorf("%w: the device is bound to USB/IP, not to a serial driver", ErrNoSerialPort)
	}
	ttys, err := h.sys.TTYs(dev.BusID)
	if err != nil {
		return "", fmt.Errorf("%w: %v", ErrNoSerialPort, err)
	}
	if len(ttys) == 0 {
		return "", fmt.Errorf("%w for %s: no serial driver (cdc_acm, cp210x, ch341, ftdi_sio) has claimed it", ErrNoSerialPort, dev.BusID)
	}
	return ttys[0], nil
}

// OpenSerial opens the device's tty. Right after the device is handed back
// from usbip-host the driver and the device node need a moment to appear.
func (h *linuxHost) OpenSerial(ctx context.Context, dev HostDevice) (serialport.Port, error) {
	var lastErr error
	for i := 0; i < 30; i++ {
		name, err := h.SerialName(dev)
		if err == nil {
			var p serialport.Port
			if p, err = serialport.Open(name); err == nil {
				return p, nil
			}
			if !errors.Is(err, os.ErrNotExist) {
				return nil, err
			}
			err = fmt.Errorf("%w: %v", ErrNoSerialPort, err)
		}
		lastErr = err
		select {
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-time.After(100 * time.Millisecond):
		}
	}
	return nil, lastErr
}

func (h *linuxHost) Prepare(busid string) error { return h.sys.Bind(busid) }
func (h *linuxHost) Release(busid string) error { return h.sys.Unbind(busid) }

func (h *linuxHost) Export(ctx context.Context, conn net.Conn, busid string) error {
	fail := func(st uint32, err error) error {
		usbip.WriteRepImport(conn, st, nil)
		return err
	}
	if !linuxusb.ValidBusID(busid) {
		return fail(usbip.StNoDev, fmt.Errorf("invalid busid %q", busid))
	}
	if err := h.sys.Bind(busid); err != nil {
		return fail(usbip.StNA, err)
	}
	// The driver needs a moment after bind, or after a previous session was
	// torn down, before usbip_status reads 1 (available).
	var d linuxusb.LocalDevice
	var err error
	for i := 0; i < 100; i++ {
		d, err = h.sys.Device(busid)
		if err == nil && d.UsbipStatus == linuxusb.SdevAvailable {
			break
		}
		time.Sleep(50 * time.Millisecond)
	}
	if err != nil {
		return fail(usbip.StNoDev, err)
	}
	switch d.UsbipStatus {
	case linuxusb.SdevAvailable:
	case linuxusb.SdevUsed:
		return fail(usbip.StDevBusy, fmt.Errorf("%s is already in use", busid))
	default:
		return fail(usbip.StDevErr, fmt.Errorf("%s usbip status %d", busid, d.UsbipStatus))
	}
	kernelEnd, userEnd, err := sockpair.Pair()
	if err != nil {
		return fail(usbip.StError, err)
	}
	err = h.sys.Export(busid, kernelEnd.Fd())
	kernelEnd.Close()
	if err != nil {
		userEnd.Close()
		return fail(usbip.StDevErr, err)
	}
	if err := usbip.WriteRepImport(conn, usbip.StOK, &d.Device); err != nil {
		userEnd.Close() // closing our end makes the kernel drop the session
		return err
	}
	stop := context.AfterFunc(ctx, func() { userEnd.Close(); hardClose(conn) })
	defer stop()
	err = pump.Run(conn, userEnd, nil)
	if errors.Is(err, net.ErrClosed) {
		err = nil
	}
	return err
}
