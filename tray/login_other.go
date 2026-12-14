//go:build !windows

package main

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"syscall"
)

func autostartFile() (string, error) {
	dir, err := os.UserConfigDir()
	if err != nil {
		return "", err
	}
	return filepath.Join(dir, "autostart", "usbbridge-tray.desktop"), nil
}

func startAtLogin() bool {
	f, err := autostartFile()
	if err != nil {
		return false
	}
	_, err = os.Stat(f)
	return err == nil
}

func setStartAtLogin(on bool) error {
	f, err := autostartFile()
	if err != nil {
		return err
	}
	if !on {
		if err := os.Remove(f); err != nil && !errors.Is(err, fs.ErrNotExist) {
			return err
		}
		return nil
	}
	exe, err := os.Executable()
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(f), 0o755); err != nil {
		return err
	}
	return os.WriteFile(f, []byte(desktopEntry(exe)), 0o644)
}

func savedStartAtLogin() (on, saved bool) { return false, false }

func removeStartAtLogin() error { return setStartAtLogin(false) }

func startNow() error { return errors.New("--start-now is for the Windows installer") }

// lockFile stays open until the program ends, which keeps the lock.
var lockFile *os.File

// onlyOne is false when this user already runs the tray icon. Without a
// runtime directory there is nowhere to check, so it starts.
func onlyOne() bool {
	dir := os.Getenv("XDG_RUNTIME_DIR")
	if dir == "" {
		return true
	}
	f, err := os.OpenFile(filepath.Join(dir, fmt.Sprintf("usbbridge-tray%s.lock", os.Getenv("DISPLAY"))), os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return true
	}
	lockFile = f
	return syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) == nil
}
