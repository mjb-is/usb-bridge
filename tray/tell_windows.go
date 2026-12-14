package main

import "golang.org/x/sys/windows"

// tell shows why a click did not work. It does not wait for the answer.
func tell(text string) {
	t, err := windows.UTF16PtrFromString(text)
	if err != nil {
		return
	}
	c, _ := windows.UTF16PtrFromString("usb-bridge")
	go windows.MessageBox(0, t, c, windows.MB_OK|windows.MB_ICONWARNING|windows.MB_SETFOREGROUND)
}
