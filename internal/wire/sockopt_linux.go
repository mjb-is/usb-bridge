//go:build linux

package wire

import (
	"syscall"

	"golang.org/x/sys/unix"
)

// controlSocket sets TCP_USER_TIMEOUT so that unacknowledged data fails the
// connection after UserTimeout instead of the kernel default of about 15
// minutes. Keepalive alone only covers idle connections.
func controlSocket(_, _ string, c syscall.RawConn) error {
	var serr error
	err := c.Control(func(fd uintptr) {
		serr = unix.SetsockoptInt(int(fd), unix.IPPROTO_TCP, unix.TCP_USER_TIMEOUT, int(UserTimeout.Milliseconds()))
	})
	if err != nil {
		return err
	}
	return serr
}
