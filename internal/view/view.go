// Package view holds the small formatting rules shared by the CLI, the TUI
// and the GUI, so all three describe devices and states the same way.
package view

import (
	"strings"

	"github.com/mjb-is/usb-bridge/internal/usbip"
	"github.com/mjb-is/usb-bridge/internal/wire"
)

// Yes renders a boolean as "yes" or "-".
func Yes(b bool) string {
	if b {
		return "yes"
	}
	return "-"
}

// Dash renders an empty string as "-".
func Dash(s string) string {
	if s == "" {
		return "-"
	}
	return s
}

// Describe gives a device's manufacturer and product, or "-".
func Describe(d *wire.RemoteDevice) string {
	return Dash(strings.TrimSpace(d.Manufacturer + " " + d.Product))
}

// Speed gives a short speed label.
func Speed(s uint32) string {
	switch s {
	case usbip.SpeedLow:
		return "1.5M"
	case usbip.SpeedFull:
		return "12M"
	case usbip.SpeedHigh:
		return "480M"
	case usbip.SpeedSuper:
		return "5G"
	case usbip.SpeedSuperPlus:
		return "10G+"
	}
	return "-"
}

// RemoteState describes a remote device's availability.
func RemoteState(d *wire.RemoteDevice) string {
	switch {
	case !d.Present:
		return "unplugged"
	case d.InUse && d.InUseBy != "":
		return "in use (by " + d.InUseBy + ")"
	case d.InUse:
		return "in use"
	}
	return "free"
}

// AllowText describes a share's allow list.
func AllowText(allow []string) string {
	if len(allow) == 0 {
		return "all trusted peers"
	}
	return strings.Join(allow, ", ")
}

// SplitNames splits a comma separated list, dropping blanks.
func SplitNames(s string) []string {
	var out []string
	for _, p := range strings.Split(s, ",") {
		if p = strings.TrimSpace(p); p != "" {
			out = append(out, p)
		}
	}
	return out
}

// StateHelp explains an attachment state in a few words.
func StateHelp(state string) string {
	switch state {
	case "attached":
		return "in use on this machine"
	case "connecting", "starting":
		return "connecting"
	case "waiting":
		return "retrying"
	case "lost":
		return "connection lost, reconnecting"
	case "detached":
		return "detached"
	}
	return state
}
