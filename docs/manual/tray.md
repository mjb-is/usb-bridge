# Tray icon (usbbridge-tray)

A small icon by the clock for the everyday jobs: see which machines and
devices are there, attach and detach with two clicks, and open the desktop
app for the rest. It controls the local usb-bridge service; quitting it does
not detach anything.

## The menu

* **One line per paired machine**, with how many of its devices are attached
  here and how many are free. Open it to attach a device. For a USB serial
  adapter choose **Attach as a USB device** or **Attach as a serial port**.
  Two identical devices are told apart by the port they are plugged into.
* **Not paired yet**: usb-bridge machines found on this network. Choosing one
  opens the pairing dialog of the desktop app for it.
* **Attached here**: what is attached, where, and **Detach** for each, and
  **Detach all**.
* **Open usb-bridge**: the desktop app.
* **Start at login**: a tick, on or off.
* **Quit the tray icon**.

When something is refused, a message says why.

## Windows

The installer puts the icon in place and starts it, and it starts again each
time an administrator logs in. It needs Administrator rights, as the desktop
app does, but does not ask at every login: the installer sets it up as a
scheduled task ("usb-bridge tray icon").

Windows 11 hides new icons behind the arrow next to the clock. Drag the icon
from there to the taskbar to keep it in view.

Untick **Start at login** to stop it; updates keep the choice. For a silent
install without it: `msiexec /i usb-bridge-<version>-x64.msi /qn TRAY=0`. The
Start menu entry "usb-bridge tray icon" starts it by hand.

A line **USB devices need a driver here...** means usbip-win2 is not
installed. Serial adapters can still be attached as serial ports, which need
no driver. The line opens the desktop app, which says how to add it.

## Linux

Download `usbbridge-tray-VERSION-linux-amd64` or `-linux-arm64` from the
releases page, make it executable (`chmod +x`) and run it as your normal
user, who must be in the `usb-bridge` group. **Start at login** writes
`~/.config/autostart/usbbridge-tray.desktop`.

The icon uses the StatusNotifierItem standard. KDE Plasma shows it. GNOME
needs an extension for it (AppIndicator and KStatusNotifierItem Support).

## Command line

| Option | What it does |
|---|---|
| `--start-at-login on` or `off` | Sets the same choice as the tick, then exits. On Windows run it as Administrator. |
| `--print` | Prints the menu once as text and exits. |
| `--dir DIR` | Controls the service with this state directory (for tests). |
