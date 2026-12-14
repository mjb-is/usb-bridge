package main

import (
	"encoding/xml"
	"fmt"
	"strings"
)

// Starting the tray at login. On Windows the service's control socket is for
// administrators, so the tray runs elevated: a logon task with highest
// privileges starts it without asking, for every administrator who logs in.
// On Linux it is a desktop entry in the user's autostart folder.

// loginCommand handles --start-at-login. "default" is what the Windows
// installer runs: on, unless it was turned off before. "remove" is for
// uninstalling: the task and the saved choice go.
func loginCommand(what string) error {
	switch what {
	case "on":
		return setStartAtLogin(true)
	case "off":
		return setStartAtLogin(false)
	case "default":
		if on, saved := savedStartAtLogin(); saved && !on {
			return nil
		}
		return setStartAtLogin(true)
	case "remove":
		return removeStartAtLogin()
	}
	return fmt.Errorf("--start-at-login takes on, off, default or remove, not %q", what)
}

// taskXML is the Windows logon task: run exe, elevated, in the session of any
// member of the Administrators group (S-1-5-32-544) who logs in.
func taskXML(exe string) string {
	var e strings.Builder
	xml.EscapeText(&e, []byte(exe))
	return `<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Description>Shows the usb-bridge tray icon when an administrator logs in.</Description>
  </RegistrationInfo>
  <Triggers><LogonTrigger><Enabled>true</Enabled></LogonTrigger></Triggers>
  <Principals>
    <Principal id="Author">
      <GroupId>S-1-5-32-544</GroupId>
      <RunLevel>HighestAvailable</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>Parallel</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowHardTerminate>true</AllowHardTerminate>
    <StartWhenAvailable>false</StartWhenAvailable>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <Enabled>true</Enabled>
    <Hidden>false</Hidden>
    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>
    <Priority>5</Priority>
  </Settings>
  <Actions Context="Author">
    <Exec><Command>` + e.String() + `</Command></Exec>
  </Actions>
</Task>
`
}

// desktopEntry is the Linux autostart file. Exec quoting follows the Desktop
// Entry Specification.
func desktopEntry(exe string) string {
	q := strings.NewReplacer(`\`, `\\\\`, `"`, `\\"`, "`", "\\\\`", `$`, `\\$`, `%`, `%%`).Replace(exe)
	return `[Desktop Entry]
Type=Application
Name=usb-bridge
Comment=USB devices shared over the network
Exec="` + q + `"
Terminal=false
X-GNOME-Autostart-enabled=true
`
}
