//go:build windows

package paths

import (
	"fmt"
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
	if _, err := os.Stat(dir); err == nil {
		// It already exists. Standard users may create folders under
		// ProgramData: if someone else made it first, its contents (a planted
		// config or key) cannot be trusted, whatever ACL we put on it now.
		if err := checkOwner(dir); err != nil {
			return err
		}
	}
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

// checkOwner refuses a directory not owned by Administrators or SYSTEM.
func checkOwner(dir string) error {
	sd, err := windows.GetNamedSecurityInfo(dir, windows.SE_FILE_OBJECT, windows.OWNER_SECURITY_INFORMATION)
	if err != nil {
		return err
	}
	owner, _, err := sd.Owner()
	if err != nil {
		return err
	}
	if owner.IsWellKnown(windows.WinBuiltinAdministratorsSid) || owner.IsWellKnown(windows.WinLocalSystemSid) {
		return nil
	}
	return fmt.Errorf("state directory %s is owned by %s, not Administrators or SYSTEM; refusing to use it (delete it and start again)", dir, owner.String())
}

// The socket inherits the directory's protected DACL.
func secureSocket(string) error { return nil }
