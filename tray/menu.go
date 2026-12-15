package main

import (
	"fmt"
	"strings"

	"github.com/mjb-is/usb-bridge/internal/ui"
	"github.com/mjb-is/usb-bridge/internal/view"
)

// snapshot is what the tray knows at one moment.
type snapshot struct {
	Err      string // the service cannot be reached
	Overview ui.Overview
	Nodes    []ui.NodeDevices
	Unpaired []ui.Found
	AtLogin  bool // the tray icon starts at login
}

// item is one menu entry. The menu is built as plain data first (buildMenu),
// so it can be printed and tested without a desktop, then drawn by draw().
type item struct {
	Title    string
	Tip      string
	Disabled bool
	Checked  bool   // shown with a tick: attached here, or a setting that is on
	Toggle   bool   // a setting: drawn as a tick box even when off
	Sep      bool   // a separator line
	Action   string // what a click does (see run); "" for none
	Peer     string
	Device   string
	Mode     string // attach: "usbip" or "serial" when there is a choice
	Addr     string
	Sub      []item
}

const (
	actAttach    = "attach"
	actDetach    = "detach"
	actDetachAll = "detach-all"
	actOpen      = "open"
	actPair      = "pair"
	actLogin     = "start-at-login"
	actQuit      = "quit"
)

// buildMenu turns a snapshot into the tray menu.
func buildMenu(s snapshot) []item {
	login := item{Title: "Start at login", Action: actLogin, Checked: s.AtLogin, Toggle: true, Tip: "Show this icon whenever you log in"}
	if s.Err != "" {
		return []item{
			{Title: "usb-bridge: service not reachable", Disabled: true, Tip: s.Err},
			{Sep: true},
			{Title: "Open usb-bridge", Action: actOpen},
			login,
			{Title: "Quit the tray icon", Action: actQuit},
		}
	}
	o := s.Overview
	var m []item
	m = append(m, item{Title: "usb-bridge on " + o.Name, Disabled: true, Tip: "version " + o.Version})
	if !o.CanAttach && o.AttachNote != "" {
		// Serial ports work without it. The app's Overview says what to install.
		m = append(m, item{Title: "USB devices need a driver here...", Action: actOpen, Tip: o.AttachNote})
	}
	m = append(m, item{Sep: true})

	// Paired nodes, each with its devices.
	if len(s.Nodes) == 0 {
		m = append(m, item{Title: "No paired nodes share devices with this computer", Disabled: true})
	}
	var here []item
	for _, n := range s.Nodes {
		node := item{Title: nodeTitle(n)}
		if n.Error != "" {
			node.Sub = append(node.Sub, item{Title: n.Peer + " " + n.Error, Disabled: true})
		}
		if len(n.Devices) == 0 && n.Error == "" {
			node.Sub = append(node.Sub, item{Title: "Shares nothing with this computer", Disabled: true})
		}
		// Devices a node remembers but that are not plugged in go in their
		// own submenu, so the devices that can be used stay at the top.
		var gone []item
		same := map[string]int{}
		for _, d := range n.Devices {
			if d.Avail != view.Unplugged {
				same[d.Description]++
			}
		}
		for _, d := range n.Devices {
			if same[d.Description] > 1 && d.BusID != "" { // twins: say which port
				d.Description += " (port " + d.BusID + ")"
			}
			if d.Avail == view.Unplugged {
				gone = append(gone, deviceItem(n.Peer, d, o.CanAttach))
				continue
			}
			node.Sub = append(node.Sub, deviceItem(n.Peer, d, o.CanAttach))
			if d.Avail == view.AttachedHere {
				here = append(here, item{Title: d.Description + " (from " + n.Peer + "): detach", Action: actDetach,
					Peer: n.Peer, Device: d.AttachID, Tip: attachmentText(d)})
			}
		}
		if len(gone) > 0 {
			if len(node.Sub) > 0 {
				node.Sub = append(node.Sub, item{Sep: true})
			}
			node.Sub = append(node.Sub, item{Title: fmt.Sprintf("Not plugged in (%d)", len(gone)), Sub: gone})
		}
		m = append(m, node)
	}

	// Nodes on the network that are not paired yet.
	if len(s.Unpaired) > 0 {
		np := item{Title: fmt.Sprintf("Not paired yet (%d on this network)", len(s.Unpaired))}
		for _, f := range s.Unpaired {
			np.Sub = append(np.Sub, item{Title: "Pair with " + f.Name + " (" + roleText(f.Role) + ")", Action: actPair, Addr: f.Addr,
				Tip: "Opens usb-bridge to pair: enter the pairing code shown on " + f.Name})
		}
		m = append(m, item{Sep: true}, np)
	}

	// Everything attached here, for quick detaching.
	m = append(m, item{Sep: true})
	if len(here) == 0 {
		m = append(m, item{Title: "Nothing attached here", Disabled: true})
	} else {
		m = append(m, item{Title: fmt.Sprintf("Attached here (%d)", len(here)), Sub: here},
			item{Title: "Detach all", Action: actDetachAll})
	}
	m = append(m, item{Sep: true},
		item{Title: "Open usb-bridge", Action: actOpen},
		login,
		item{Title: "Quit the tray icon", Action: actQuit, Tip: "The service keeps running and attached devices stay attached"})
	return m
}

func nodeTitle(n ui.NodeDevices) string {
	if n.Error != "" {
		return n.Peer + " (not reachable)"
	}
	free, mine := 0, 0
	for _, d := range n.Devices {
		switch d.Avail {
		case view.Available:
			free++
		case view.AttachedHere:
			mine++
		}
	}
	var parts []string
	if mine > 0 {
		parts = append(parts, fmt.Sprintf("%d attached here", mine))
	}
	if free > 0 {
		parts = append(parts, fmt.Sprintf("%d available", free))
	}
	if len(parts) == 0 {
		return n.Peer
	}
	return n.Peer + " (" + strings.Join(parts, ", ") + ")"
}

// deviceItem is a device's submenu: its state, how it is offered, and the
// one action that fits (attach, detach, or none). canUSB: this computer has
// the driver to plug a remote USB device in.
func deviceItem(peer string, d ui.DeviceRow, canUSB bool) item {
	how := "a USB device"
	if d.Mode == "serial" {
		how = "a serial port"
	}
	it := item{Title: d.Description, Checked: d.Avail == view.AttachedHere}
	switch d.Avail {
	case view.InUseElsewhere, view.Unplugged:
		it.Title += " (" + strings.ToLower(d.AvailText) + ")"
	}
	it.Sub = append(it.Sub, item{Title: d.AvailText, Disabled: true})
	if d.Avail == view.AttachedHere && d.Attachment != "" && d.Attachment != "attached" {
		it.Sub = append(it.Sub, item{Title: "Now: " + view.StateHelp(d.Attachment), Disabled: true})
	}
	if d.Where != "" {
		it.Sub = append(it.Sub, item{Title: d.Where, Disabled: true})
	}
	it.Sub = append(it.Sub, item{Title: "Offered as " + how, Disabled: true})
	if d.BusID != "" {
		it.Sub = append(it.Sub, item{Title: "Port " + d.BusID + ", " + d.Speed, Disabled: true})
	}
	switch d.Avail {
	case view.Available:
		id := d.Key
		if id == "" {
			id = d.BusID
		}
		it.Sub = append(it.Sub, item{Sep: true})
		if len(d.Modes) > 1 { // a serial adapter: this computer chooses
			it.Sub = append(it.Sub,
				item{Title: "Attach as a USB device", Action: actAttach, Peer: peer, Device: id, Mode: "usbip", Disabled: !canUSB},
				item{Title: "Attach as a serial port", Action: actAttach, Peer: peer, Device: id, Mode: "serial"})
		} else {
			it.Sub = append(it.Sub, item{Title: "Attach as " + how, Action: actAttach, Peer: peer, Device: id, Disabled: !canUSB && d.Mode != "serial"})
		}
	case view.AttachedHere:
		it.Sub = append(it.Sub, item{Sep: true}, item{Title: "Detach", Action: actDetach, Peer: peer, Device: d.AttachID})
	case view.InUseElsewhere:
		it.Sub = append(it.Sub, item{Title: "Free again when the other machine detaches it", Disabled: true})
	}
	return it
}

func attachmentText(d ui.DeviceRow) string {
	s := view.StateHelp(d.Attachment)
	if d.Where != "" {
		s += ": " + d.Where
	}
	return s
}

func roleText(role string) string {
	switch role {
	case "share":
		return "shares devices"
	case "use":
		return "uses devices"
	}
	return "shares and uses devices"
}

// menuText prints a menu as indented text (for --print and the tests).
func menuText(m []item) string {
	var b strings.Builder
	var walk func([]item, int)
	walk = func(items []item, depth int) {
		for _, it := range items {
			pad := strings.Repeat("    ", depth)
			if it.Sep {
				b.WriteString(pad + "----\n")
				continue
			}
			mark := ""
			switch {
			case it.Checked:
				mark = "[x] "
			case it.Disabled:
				mark = "(grey) "
			}
			act := ""
			if it.Action != "" {
				act = "  -> " + it.Action
				if it.Device != "" {
					act += " " + it.Peer + " " + it.Device
				}
				if it.Mode != "" {
					act += " " + it.Mode
				}
				if it.Addr != "" {
					act += " " + it.Addr
				}
			}
			b.WriteString(pad + mark + it.Title + act + "\n")
			walk(it.Sub, depth+1)
		}
	}
	walk(m, 0)
	return b.String()
}
