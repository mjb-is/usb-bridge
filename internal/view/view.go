// Package view holds the small formatting rules shared by the CLI, the TUI
// and the GUI, so all three describe devices and states the same way.
package view

import (
	"fmt"
	"strings"
	"time"

	"github.com/mjb-is/usb-bridge/internal/config"
	"github.com/mjb-is/usb-bridge/internal/daemon"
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

// AcceptText says which machines the listener lets in.
func AcceptText(pairedOnly bool, pairingUntil *time.Time) string {
	s := "any machine (unpaired ones are refused after connecting)"
	if pairedOnly {
		s = "paired machines only"
	}
	if pairingUntil != nil {
		s += "; pairing open until " + pairingUntil.Local().Format("15:04:05")
	} else if pairedOnly {
		s += "; new machines while a pairing code is shown"
	}
	return s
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

// RemoteStateHere is RemoteState for a device listed by peer, with this
// node's attachments: one attached here as a serial port is in use by this
// node, though the peer calls it free while no program has the port open.
func RemoteStateHere(d *wire.RemoteDevice, peer string, atts []daemon.AttachmentStatus) string {
	if d.Present && !d.InUse {
		for _, a := range atts {
			if a.State == "attached" && strings.EqualFold(a.Peer, peer) && (a.Device == d.Key || a.Device == d.BusID) {
				return "in use (by you)"
			}
		}
	}
	return RemoteState(d)
}

// The states a remote device can be in, as this computer sees it. The tray,
// the desktop app and the web page all use these, so each shows a device the
// same way: one of three states to act on (attach, detach, or nothing because
// another machine has it), plus unplugged.
const (
	Available      = "available"        // free: this computer can attach it
	AttachedHere   = "attached here"    // this computer has it: it can detach it
	InUseElsewhere = "in use elsewhere" // another machine has it
	Unplugged      = "unplugged"        // shared, but not plugged in on its node
)

// Availability gives a remote device's state for this computer. attachedHere
// is whether this computer has an attachment for it (in any attachment state:
// a device being reconnected is still this computer's).
func Availability(d *wire.RemoteDevice, attachedHere bool) string {
	switch {
	case attachedHere || (d.InUse && d.InUseBy == "you"):
		return AttachedHere
	case !d.Present:
		return Unplugged
	case d.InUse:
		return InUseElsewhere
	}
	return Available
}

// AvailabilityText is the label for an Availability state.
func AvailabilityText(state string) string {
	switch state {
	case Available:
		return "Available"
	case AttachedHere:
		return "Attached here"
	case InUseElsewhere:
		return "In use by another machine"
	case Unplugged:
		return "Unplugged"
	}
	return state
}

// ShareModeText names how a share is offered: "USB/IP" or "serial port".
func ShareModeText(sh config.Share) string {
	if sh.Serial() {
		if sh.Baud > 0 {
			return fmt.Sprintf("serial port (%d baud for plain sockets)", sh.Baud)
		}
		return "serial port"
	}
	return "USB/IP"
}

// LocalModeText gives the mode column for a local device: "-" while it is
// not shared, else "USB/IP" or "serial".
func LocalModeText(d daemon.LocalDevice) string {
	switch {
	case !d.Shared:
		return "-"
	case d.Mode == wire.ModeSerial:
		return "serial"
	}
	return "USB/IP"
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

// LinkText describes reverse connect with a peer: "reverse out: connected",
// "reverse in: connected", "reverse out: <error>", or "" when not in use.
func LinkText(p config.Peer, links []daemon.LinkStatus) string {
	var parts []string
	seenOut := false
	for _, l := range links {
		if !strings.EqualFold(l.Peer, p.Name) {
			continue
		}
		dir := "reverse in (it connects here)"
		if l.Direction == "out" {
			dir = "reverse out (connects to it)"
			seenOut = true
		}
		switch {
		case l.Waiting > 0:
			parts = append(parts, dir+": connected")
		case l.LastErr != "":
			parts = append(parts, dir+": "+l.LastErr)
		default:
			parts = append(parts, dir+": connecting")
		}
	}
	if p.Reverse && !seenOut {
		parts = append(parts, "reverse out (connects to it): starting")
	}
	return strings.Join(parts, "; ")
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
