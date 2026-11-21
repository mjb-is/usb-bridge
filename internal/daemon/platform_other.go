//go:build !linux && !windows

package daemon

// NewHostBackend returns nil: sharing is not supported on this platform.
func NewHostBackend() HostBackend { return nil }

// NewClientBackend returns nil: attaching is not supported on this platform.
func NewClientBackend() ClientBackend { return nil }
