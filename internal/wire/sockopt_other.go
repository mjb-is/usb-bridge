//go:build !linux && !windows

package wire

import "syscall"

func controlSocket(_, _ string, _ syscall.RawConn) error { return nil }
