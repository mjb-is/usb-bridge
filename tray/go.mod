module github.com/mjb-is/usb-bridge/tray

go 1.26.0

replace github.com/mjb-is/usb-bridge => ../

// godbus answering D-Bus calls in order, for Linux panels that use
// libdbusmenu-gtk: see third_party/README.md.
replace github.com/godbus/dbus/v5 => ./third_party/godbus

require (
	fyne.io/systray v1.12.2
	github.com/godbus/dbus/v5 v5.1.0
	github.com/mjb-is/usb-bridge v0.0.0-00010101000000-000000000000
	golang.org/x/sys v0.50.0
)
