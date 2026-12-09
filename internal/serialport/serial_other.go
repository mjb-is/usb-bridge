//go:build !linux && !windows

package serialport

// Open is not available on this platform.
func Open(path string) (Port, error) { return nil, ErrUnsupported }
