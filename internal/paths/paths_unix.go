//go:build !windows

package paths

import (
	"os"
	"os/user"
	"path/filepath"
	"strconv"
)

// ControlGroup is the Unix group whose members may use the control socket
// (the GUI and TUI run as a normal desktop user). When the group does not
// exist, only root can.
const ControlGroup = "usb-bridge"

// Default returns the system paths.
func Default() Paths {
	return Paths{Dir: "/var/lib/usb-bridge", Socket: "/run/usb-bridge/ctl.sock"}
}

func controlGID() (int, bool) {
	g, err := user.LookupGroup(ControlGroup)
	if err != nil {
		return 0, false
	}
	gid, err := strconv.Atoi(g.Gid)
	return gid, err == nil
}

func secureDir(dir string) error {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return err
	}
	return os.Chmod(dir, 0o700)
}

// secureSocket makes the socket owner-only, or owner plus ControlGroup when
// that group exists. Its directory gets matching traversal rights; the state
// directory itself (keys, config) always stays root-only.
func secureSocket(path string) error {
	gid, ok := controlGID()
	if !ok || os.Geteuid() != 0 {
		return os.Chmod(path, 0o600)
	}
	dir := filepath.Dir(path)
	if err := os.Chown(dir, 0, gid); err != nil {
		return err
	}
	if err := os.Chmod(dir, 0o750); err != nil {
		return err
	}
	if err := os.Chown(path, 0, gid); err != nil {
		return err
	}
	return os.Chmod(path, 0o660)
}
