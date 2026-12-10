//go:build !linux

package rto

// NewKernel returns nil on platforms where this node cannot shorten the
// minimum retransmit timeout of a single connection; New with a nil Kernel
// returns a nil Manager, which does nothing. See docs/windows-tcp-rto.md for
// Windows.
func NewKernel() Kernel { return nil }
