package main

import (
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"unicode/utf16"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/registry"
)

const (
	taskName = "usb-bridge tray icon"
	regKey   = `Software\usb-bridge`
	regValue = "TrayAtLogin"
)

// schtasks runs the system's task tool without a console window.
func schtasks(args ...string) error {
	dir, err := windows.GetSystemDirectory()
	if err != nil {
		return err
	}
	cmd := exec.Command(filepath.Join(dir, "schtasks.exe"), args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: windows.CREATE_NO_WINDOW}
	out, err := cmd.CombinedOutput()
	if err != nil {
		if s := strings.TrimSpace(string(out)); s != "" {
			return errors.New(s)
		}
	}
	return err
}

func startAtLogin() bool { return schtasks("/query", "/tn", taskName) == nil }

func setStartAtLogin(on bool) error {
	if on {
		exe, err := os.Executable()
		if err != nil {
			return err
		}
		f, err := os.CreateTemp("", "usbbridge-tray-*.xml")
		if err != nil {
			return err
		}
		defer os.Remove(f.Name())
		b := []byte{0xFF, 0xFE}
		for _, u := range utf16.Encode([]rune(taskXML(exe))) {
			b = append(b, byte(u), byte(u>>8))
		}
		_, err = f.Write(b)
		if err = errors.Join(err, f.Close()); err != nil {
			return err
		}
		if err := schtasks("/create", "/tn", taskName, "/xml", f.Name(), "/f"); err != nil {
			return fmt.Errorf("start at login: %w", err)
		}
	} else if startAtLogin() {
		if err := schtasks("/delete", "/tn", taskName, "/f"); err != nil {
			return fmt.Errorf("start at login: %w", err)
		}
	}
	k, _, err := registry.CreateKey(registry.LOCAL_MACHINE, regKey, registry.SET_VALUE)
	if err != nil {
		return err
	}
	defer k.Close()
	v := uint32(0)
	if on {
		v = 1
	}
	return k.SetDWordValue(regValue, v)
}

// savedStartAtLogin is the choice kept across updates.
func savedStartAtLogin() (on, saved bool) {
	k, err := registry.OpenKey(registry.LOCAL_MACHINE, regKey, registry.QUERY_VALUE)
	if err != nil {
		return false, false
	}
	defer k.Close()
	v, _, err := k.GetIntegerValue(regValue)
	return v != 0, err == nil
}

func removeStartAtLogin() error {
	var err error
	if startAtLogin() {
		err = schtasks("/delete", "/tn", taskName, "/f")
	}
	if k, e := registry.OpenKey(registry.LOCAL_MACHINE, regKey, registry.SET_VALUE); e == nil {
		k.DeleteValue(regValue)
		k.Close()
	}
	return err
}

// startNow starts the tray the way the next login does: the installer runs as
// the system account, which has no desktop of its own.
func startNow() error {
	if !startAtLogin() {
		return nil
	}
	return schtasks("/run", "/tn", taskName)
}

// onlyOne is false when this user's session already has the tray icon.
func onlyOne() bool {
	name, _ := windows.UTF16PtrFromString(`Local\usbbridge-tray`)
	_, err := windows.CreateMutex(nil, false, name) // held until the program ends
	return !errors.Is(err, windows.ERROR_ALREADY_EXISTS)
}
