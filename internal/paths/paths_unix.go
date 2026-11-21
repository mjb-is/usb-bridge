//go:build !windows

package paths

import "os"

// Default returns the system paths.
func Default() Paths {
	return Paths{Dir: "/var/lib/usb-bridge", Socket: "/run/usb-bridge/ctl.sock"}
}

func secureDir(dir string) error {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return err
	}
	return os.Chmod(dir, 0o700)
}

func secureSocket(path string) error { return os.Chmod(path, 0o600) }
