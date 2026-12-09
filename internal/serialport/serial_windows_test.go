//go:build windows

package serialport

import (
	"errors"
	"testing"

	"golang.org/x/sys/windows"
)

func TestOpenMissingPortFails(t *testing.T) {
	p, err := Open("COM250")
	if err == nil {
		p.Close()
		t.Skip("COM250 exists on this machine")
	}
	// The daemon retries while the port is not there yet: the error must
	// say file not found, not something it would give up on.
	if !errors.Is(err, windows.ERROR_FILE_NOT_FOUND) {
		t.Fatalf("got %v, want file not found", err)
	}
}

func TestLevelFn(t *testing.T) {
	if levelFn(true, windows.SETDTR, windows.CLRDTR) != windows.SETDTR || levelFn(false, windows.SETRTS, windows.CLRRTS) != windows.CLRRTS {
		t.Fatal("levelFn picks the wrong function")
	}
}
