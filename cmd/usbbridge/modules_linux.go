//go:build linux

package main

import (
	"log/slog"
	"os"
	"os/exec"
)

// loadModules loads the kernel USB/IP drivers if they are not loaded yet.
func loadModules(log *slog.Logger) {
	if os.Geteuid() != 0 {
		log.Warn("not running as root: the USB/IP drivers cannot be used")
		return
	}
	for _, m := range []struct{ mod, path string }{
		{"usbip-host", "/sys/bus/usb/drivers/usbip-host"},
		{"vhci-hcd", "/sys/devices/platform/vhci_hcd.0"},
	} {
		if _, err := os.Stat(m.path); err == nil {
			continue
		}
		if out, err := exec.Command("modprobe", m.mod).CombinedOutput(); err != nil {
			log.Warn("could not load kernel module", "module", m.mod, "err", err, "output", string(out))
		}
	}
}
