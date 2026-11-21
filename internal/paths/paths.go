// Package paths knows where the daemon keeps its state and control socket.
package paths

import (
	"net"
	"os"
	"path/filepath"
)

// Paths for one node.
type Paths struct {
	Dir    string // state: config.json, node.key, node.crt
	Socket string // control socket
}

// Config is the config file path.
func (p Paths) Config() string { return filepath.Join(p.Dir, "config.json") }

// For returns paths for an explicit state dir (tests, several nodes on one box).
// The socket lives inside the dir.
func For(dir string) Paths { return Paths{Dir: dir, Socket: filepath.Join(dir, "ctl.sock")} }

// ListenControl creates the control socket, readable only by the owner.
func ListenControl(p Paths) (net.Listener, error) {
	if err := secureDir(filepath.Dir(p.Socket)); err != nil {
		return nil, err
	}
	os.Remove(p.Socket) // stale socket from a crash
	ln, err := net.Listen("unix", p.Socket)
	if err != nil {
		return nil, err
	}
	if err := secureSocket(p.Socket); err != nil {
		ln.Close()
		return nil, err
	}
	return ln, nil
}

// EnsureStateDir creates the state dir with owner-only access.
func EnsureStateDir(p Paths) error { return secureDir(p.Dir) }
