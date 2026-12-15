package main

import (
	"strings"
	"testing"

	"github.com/mjb-is/usb-bridge/internal/daemon"
	"github.com/mjb-is/usb-bridge/internal/ui"
	"github.com/mjb-is/usb-bridge/internal/view"
)

func dev(desc, key, avail string) ui.DeviceRow {
	return ui.DeviceRow{Description: desc, Key: key, BusID: "1-1", Speed: "12M", Mode: "usbip", Avail: avail, AvailText: view.AvailabilityText(avail)}
}

func TestMenuThreeStates(t *testing.T) {
	att := dev("Sonoff", "10c4:ea60:S1", view.AttachedHere)
	att.Mode, att.Attachment, att.AttachID, att.Where = "serial", "attached", "10c4:ea60:S1", "serial port tcp://127.0.0.1:7201"
	cp := dev("CP2102", "10c4:ea60:S2", view.Available)
	cp.Modes = []string{"usbip", "serial"}
	s := snapshot{
		Overview: ui.Overview{Reachable: true, Name: "pc", Version: "t", CanAttach: true,
			Attachments: []daemon.AttachmentStatus{{Peer: "board", Device: "10c4:ea60:S1", State: "attached"}}},
		Nodes: []ui.NodeDevices{
			{Peer: "board", Devices: []ui.DeviceRow{att, dev("BT", "0a12:0001", view.Available), dev("Savi", "047f:ab0a", view.InUseElsewhere), dev("SanDisk", "0781:558a", view.Unplugged), cp}},
			{Peer: "offline", Error: "did not answer"},
		},
		Unpaired: []ui.Found{{Name: "loft-pi", Addr: "10.0.0.9:3241", Role: "share"}},
	}
	got := menuText(buildMenu(s))
	for _, want := range []string{
		"board (1 attached here, 2 available)",
		"        Attach as a USB device  -> attach board 10c4:ea60:S2 usbip",
		"        Attach as a serial port  -> attach board 10c4:ea60:S2 serial",
		"    [x] Sonoff\n",
		"        (grey) serial port tcp://127.0.0.1:7201",
		"        (grey) Offered as a serial port",
		"        Detach  -> detach board 10c4:ea60:S1",
		"        Attach as a USB device  -> attach board 0a12:0001",
		"    Savi (in use by another machine)",
		"        (grey) Free again when the other machine detaches it",
		"    Not plugged in (1)\n        SanDisk (unplugged)",
		"offline (not reachable)",
		"Pair with loft-pi (shares devices)  -> pair 10.0.0.9:3241",
		"Attached here (1)",
		"    Sonoff (from board): detach  -> detach board 10c4:ea60:S1",
		"Detach all  -> detach-all",
	} {
		if !strings.Contains(got, want) {
			t.Errorf("menu lacks %q:\n%s", want, got)
		}
	}
	// No action on a device another machine has or that is unplugged.
	for _, line := range strings.Split(got, "\n") {
		if strings.Contains(line, "Savi") || strings.Contains(line, "SanDisk") {
			if strings.Contains(line, "->") {
				t.Errorf("action on an unavailable device: %q", line)
			}
		}
	}
}

// Without the USB/IP driver only serial ports can be attached; devices with the
// same name are told apart by their port.
func TestMenuNoDriverAndTwins(t *testing.T) {
	a, b := dev("CP2102", "10c4:ea60:A", view.Available), dev("CP2102", "10c4:ea60:B", view.Available)
	a.Modes, b.BusID = []string{"usbip", "serial"}, "1-2"
	got := menuText(buildMenu(snapshot{
		Overview: ui.Overview{Reachable: true, AttachNote: "needs the driver"},
		Nodes:    []ui.NodeDevices{{Peer: "board", Devices: []ui.DeviceRow{a, b}}},
	}))
	for _, want := range []string{
		"USB devices need a driver here...  -> open",
		"    CP2102 (port 1-1)\n",
		"    CP2102 (port 1-2)\n",
		"        (grey) Attach as a USB device  -> attach board 10c4:ea60:A usbip",
		"        Attach as a serial port  -> attach board 10c4:ea60:A serial",
		"        (grey) Attach as a USB device  -> attach board 10c4:ea60:B\n",
	} {
		if !strings.Contains(got, want) {
			t.Errorf("menu lacks %q:\n%s", want, got)
		}
	}
}

// A machine paired in the app leaves "Not paired yet" at the next redraw, and
// this computer itself is never offered.
func TestStillUnpaired(t *testing.T) {
	o := ui.Overview{Key: "self", Peers: []ui.PeerRow{{Name: "workshop", Key: "k2"}}}
	got := stillUnpaired([]ui.Found{{Name: "me", Key: "self"}, {Name: "loft", Key: "k1"}, {Name: "workshop", Key: "k2"}, {Name: "old", Key: ""}}, o)
	if len(got) != 2 || got[0].Name != "loft" || got[1].Name != "old" {
		t.Fatalf("got %+v", got)
	}
}

func TestMenuNoService(t *testing.T) {
	got := menuText(buildMenu(snapshot{Err: "not running"}))
	if !strings.Contains(got, "service not reachable") || !strings.Contains(got, "-> open") || !strings.Contains(got, "\nStart at login  -> start-at-login") {
		t.Fatal(got)
	}
	if got := menuText(buildMenu(snapshot{Err: "not running", AtLogin: true})); !strings.Contains(got, "[x] Start at login") {
		t.Fatal(got)
	}
}
