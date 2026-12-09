//go:build windows

package daemon

import (
	"context"
	"errors"
	"fmt"
	"time"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/registry"

	"github.com/mjb-is/usb-bridge/internal/serialport"
)

// hklm reads the local machine registry for winComPort.
type hklm struct{}

func (hklm) open(path string, access uint32) (registry.Key, error) {
	return registry.OpenKey(registry.LOCAL_MACHINE, path, access)
}

func (h hklm) SubKeys(path string) []string {
	k, err := h.open(path, registry.ENUMERATE_SUB_KEYS)
	if err != nil {
		return nil
	}
	defer k.Close()
	names, _ := k.ReadSubKeyNames(-1)
	return names
}

func (h hklm) Value(path, name string) (string, bool) {
	k, err := h.open(path, registry.QUERY_VALUE)
	if err != nil {
		return "", false
	}
	defer k.Close()
	s, _, err := k.GetStringValue(name)
	return s, err == nil
}

func (h hklm) Values(path string) []string {
	k, err := h.open(path, registry.QUERY_VALUE)
	if err != nil {
		return nil
	}
	defer k.Close()
	names, _ := k.ReadValueNames(-1)
	var out []string
	for _, n := range names {
		if s, _, err := k.GetStringValue(n); err == nil {
			out = append(out, s)
		}
	}
	return out
}

// SerialName finds the COM port Windows made for the device.
func (h *winHost) SerialName(dev HostDevice) (string, error) {
	if dev.Instance == "" {
		return "", fmt.Errorf("%w: no instance id for %s", ErrNoSerialPort, dev.BusID)
	}
	name, err := winComPort(hklm{}, dev.Instance)
	if err != nil {
		return "", fmt.Errorf("%w: %v", ErrNoSerialPort, err)
	}
	return name, nil
}

// OpenSerial opens the device's COM port. After usbipd-win lets go of a device
// Windows loads its serial driver again, which takes a few seconds.
func (h *winHost) OpenSerial(ctx context.Context, dev HostDevice) (serialport.Port, error) {
	var lastErr error
	for i := 0; i < 50; i++ {
		name, err := h.SerialName(dev)
		if err == nil {
			var p serialport.Port
			if p, err = serialport.Open(name); err == nil {
				return p, nil
			}
			if !errors.Is(err, windows.ERROR_FILE_NOT_FOUND) {
				return nil, err
			}
			err = fmt.Errorf("%w: %v", ErrNoSerialPort, err)
		}
		lastErr = err
		select {
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-time.After(200 * time.Millisecond):
		}
	}
	return nil, lastErr
}
