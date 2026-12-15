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
* **Open usb-bridge**: the desktop app. If it is already open, its window
  comes to the front (the same for **Not paired yet**, with the pairing
  dialog opened there).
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

Put `usbbridge-gui` in the same folder: **Open usb-bridge** and **Pair
with** start it from there (or from your PATH).

Right click the icon for the menu; a left click opens the desktop app.

The icon uses the StatusNotifierItem standard. Cinnamon (Linux Mint), the
Raspberry Pi OS desktop and KDE Plasma show it. GNOME needs an extension for it (AppIndicator and
KStatusNotifierItem Support).

A USB serial device attached as a USB device appears as `/dev/ttyACM0` or
`/dev/ttyUSB0`. To open it without sudo your user must be in the `dialout`
group (`sudo usermod -aG dialout $USER`, then log in again), as for any
serial adapter. A serial port attachment (`tcp://127.0.0.1:7000`) needs no
group.

## Command line

| Option | What it does |
|---|---|
| `--start-at-login on` or `off` | Sets the same choice as the tick, then exits. On Windows run it as Administrator. |
| `--print` | Prints the menu once as text and exits. |
| `--dir DIR` | Controls the service with this state directory (for tests). |
