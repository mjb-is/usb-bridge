module github.com/mjb-is/usb-bridge/tray

go 1.26.0

replace github.com/mjb-is/usb-bridge => ../

require (
	fyne.io/systray v1.12.2
	github.com/mjb-is/usb-bridge v0.0.0-00010101000000-000000000000
)

require (
	github.com/godbus/dbus/v5 v5.1.0 // indirect
	golang.org/x/sys v0.50.0 // indirect
)
