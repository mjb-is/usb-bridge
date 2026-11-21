//go:build windows

package wire

import (
	"syscall"

	"golang.org/x/sys/windows"
)

// tcpMaxRT is TCP_MAXRT: seconds of retransmission before the connection fails.
const tcpMaxRT = 5

// controlSocket bounds retransmission time, the Windows counterpart of
// TCP_USER_TIMEOUT.
func controlSocket(_, _ string, c syscall.RawConn) error {
	var serr error
	err := c.Control(func(fd uintptr) {
		serr = windows.SetsockoptInt(windows.Handle(fd), windows.IPPROTO_TCP, tcpMaxRT, int(UserTimeout.Seconds()))
	})
	if err != nil {
		return err
	}
	return serr
}
