//go:build !windows

package main

import (
	"fmt"
	"os"

	"github.com/godbus/dbus/v5"
)

// tell shows why a click did not work, as a desktop notification.
func tell(text string) {
	fmt.Fprintln(os.Stderr, "usbbridge-tray:", text)
	go func() {
		c, err := dbus.SessionBus() // shared with the icon: not closed here
		if err != nil {
			return
		}
		c.Object("org.freedesktop.Notifications", "/org/freedesktop/Notifications").Call(
			"org.freedesktop.Notifications.Notify", 0,
			"usb-bridge", uint32(0), "dialog-warning", "usb-bridge", text,
			[]string{}, map[string]dbus.Variant{}, int32(-1))
	}()
}
