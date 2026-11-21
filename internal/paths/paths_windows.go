//go:build windows

package paths

import (
	"os"
	"path/filepath"

	"golang.org/x/sys/windows"
)

// Default returns the system paths.
func Default() Paths {
	pd := os.Getenv("ProgramData")
	if pd == "" {
		pd = `C:\ProgramData`
	}
	dir := filepath.Join(pd, "usb-bridge")
	return Paths{Dir: dir, Socket: filepath.Join(dir, "ctl.sock")}
}

// Owned by Administrators; full control for SYSTEM and Administrators only,
// not inherited from ProgramData (where any user may create folders).
const sddl = "O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"

func secureDir(dir string) error {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return err
	}
	sd, err := windows.SecurityDescriptorFromString(sddl)
	if err != nil {
		return err
	}
	dacl, _, err := sd.DACL()
	if err != nil {
		return err
	}
	owner, _, err := sd.Owner()
	if err != nil {
		return err
	}
	// Taking ownership matters: a standard user who created the folder first
	// would otherwise stay owner and could rewrite the DACL later.
	return windows.SetNamedSecurityInfo(dir, windows.SE_FILE_OBJECT,
		windows.OWNER_SECURITY_INFORMATION|windows.DACL_SECURITY_INFORMATION|windows.PROTECTED_DACL_SECURITY_INFORMATION,
		owner, nil, dacl, nil)
}

// The socket inherits the directory's protected DACL.
func secureSocket(string) error { return nil }
