# Installing on Windows

Windows 10 1903 or later, Windows 11, Windows Server 2019 or later, on x64
or ARM64. (The ARM64 build is made the same way as the x64 one and its
files are checked, but it has not been run on ARM64 hardware yet.)

## With the installer (recommended)

There are two files for each architecture (`x64` or `arm64` in the name):

* `usb-bridge-setup-<version>-x64.exe` (use this one) installs, in
  this order:
  1. the USB/IP client driver [usbip-win2](https://github.com/vadimgrn/usbip-win2)
     0.9.8.1 if it is missing (needed to plug in devices from other machines,
     not to use a serial adapter as a serial port;
     its own signed installer, which also installs the Microsoft Visual C++
     runtime it needs; USB devices pause for a moment);
  2. [usbipd-win](https://github.com/dorssel/usbipd-win) 5.3.0, only when
     "Share this computer's USB devices" is ticked (needed to share
     devices plugged into this computer; its own signed MSI);
  3. the usb-bridge installer below.
* `usb-bridge-<version>-x64.msi` installs usb-bridge alone, for machines that
  already have the drivers or are managed with MSI tools. (usbip-win2
  cannot be installed from inside an MSI: its Visual C++ runtime installer
  refuses to run while another installation is in progress. That is why
  the setup program exists.)

![Setup program](../images/setup-start.png)

The share choice is ticked already when usbipd-win is installed (for
example for WSL). The setup program then leaves that usbipd-win as it is
(it does not install its own copy over it), and unticking never removes it.
When usbipd-win was there already, port 3240 is also left open, so that
`usbipd attach --wsl` keeps working; tick "Block plain USB/IP" on the
Options page (or install the MSI with `BLOCKUSBIP=1`) to block it.

To share later, or to stop sharing, open Settings > Apps > usb-bridge >
Modify, tick or untick "Share this computer's USB devices" and choose
Change. Ticked installs usbipd-win when it is missing; unticked starts the
service with `--no-share`, which gives shared devices back (unbinds them)
and keeps them unshared until sharing is turned on again. usbipd-win stays
installed either way. The choice is kept on updates.

The usb-bridge installer installs:

* the usb-bridge service (LocalSystem, starts automatically, restarts
  after failures), with the `usbbridge` command on the system PATH,
* the desktop app with a Start menu entry "usb-bridge",
* the [tray icon](tray.md), which starts when an administrator logs in
  (`TRAY=0` on the command line, or its own menu, turns that off; the choice
  is kept on updates),
* a Windows Firewall rule for TCP 3241 (an option): needed when this
  computer shares devices or accepts reverse connections,
* a Windows Firewall rule that blocks inbound TCP 3240 (an option):
  usbipd-win listens on 3240 on every network interface, and its installer
  allows that port from the local subnet, so a device shared through
  usb-bridge would also be open there as plain, unauthenticated USB/IP.
  usb-bridge talks to usbipd-win on 127.0.0.1, which the firewall does not
  filter, so it keeps working. On by default, except on a first install
  where usbipd-win was there already (probably for WSL, which reaches it
  over the network: the block would stop `usbipd attach --wsl`). The
  choice is kept on updates,
* optionally the web page (HTTPS) on a port and for the addresses you
  choose (default port 8443, default address list `any`). The password is
  `admin` until changed on the page, and pairing and sharing from the page
  stay off until then.

![Installer options](../images/msi-options.png)

The Options page also says which USB/IP drivers are installed.

Updates: run the newer setup program or `.msi`; it replaces the old version and keeps the
options, pairings and shares. Uninstall from Settings > Apps (or
`msiexec /x usb-bridge-<version>-x64.msi`): it removes the service, the
program, the firewall rules and the PATH entry, and keeps
`C:\ProgramData\usb-bridge` (node key, pairings) for a reinstall; delete
that folder to forget them. When the service stops it gives back (unbinds
in usbipd-win) every shared device that is plugged in, so they are not left
open on port 3240 after removal. (A shared device that is unplugged at that
moment stays bound in usbipd-win: `usbipd unbind --all` clears it.)
usbip-win2 and usbipd-win stay installed as their own apps ("USBip" and
"usbipd-win" in Settings > Apps): remove them there if nothing else needs
them.

![Uninstall](../images/setup-modify.png)

Silent install, for example for a fleet:

```
usb-bridge-setup-<version>-x64.exe /quiet
usb-bridge-setup-<version>-x64.exe /quiet ShareDevices=1
```

The first installs usbip-win2 (when missing) and usb-bridge with the
default options; the second adds usbipd-win for sharing. Without
`ShareDevices`, a quiet run keeps the choice saved by an earlier install.
The same change as the Modify page, quietly:
`usb-bridge-setup-<version>-x64.exe /repair /quiet ShareDevices=1` (or
`ShareDevices=0` to stop sharing).
To choose the usb-bridge options as well, install the drivers with their
own installers and then the MSI:

```
USBip-0.9.8.1-x64.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART
msiexec /i usbipd-win_5.3.0_x64.msi /qn
msiexec /i usb-bridge-<version>-x64.msi /qn FIREWALL=1 BLOCKUSBIP=1 WEBPAGE=1 WEBPORT=8443 WEBALLOW=192.168.1.0/24
```

`FIREWALL` (default on), `BLOCKUSBIP` (default on), `SHARING` (default
on; `0` runs the service with `--no-share`) and `WEBPAGE` (default off) are
on with `1` and off with `0`. The options are remembered for later
updates.

usbip-win2 and usbipd-win can also be installed or removed while
usb-bridge runs: the service notices within seconds, with no restart. Until
they are there, the desktop app, the web page and `usbbridge status` say
what is missing and how to add it:

![Sharing needs usbipd-win](../images/gui-share-missing.png)

If usbipd-win was just installed and its service is not running yet,
restart Windows (usbipd-win's own installer says a restart is sometimes
needed before its service can start).

### Licences and signing

usb-bridge is GPL-3.0-or-later. The setup program carries the unmodified, signed
installers of usbip-win2 (BSD-2-Clause) and usbipd-win (GPL-3.0-only),
checked against the SHA-256 digests GitHub publishes for them. Both are
separate programs that usb-bridge runs as commands, not linked into it.
Their licences are installed in `C:\Program Files\usb-bridge\usbip-win2`
and `C:\Program Files\usb-bridge\usbipd-win`, with where to get the
source of the exact usbipd-win version included.

Signing: the setup program, the `.msi` and the programs in them are not
code signed yet, so
Windows SmartScreen may warn on the first run ("More info", "Run anyway").
The driver installers are signed by their publishers: usbip-win2 by
Cloudyne Systems, usbipd-win by "Open Source Developer, Frans van
Dorsselaer". Their kernel drivers are signed by Microsoft (Windows Hardware
Compatibility Publisher), so no test signing mode is needed and Secure
Boot stays on.

## By hand

### 1. Drivers

usb-bridge uses two existing open source projects for the kernel side:

| To... | Install | Notes |
|---|---|---|
| use devices from other machines | [usbip-win2](https://github.com/vadimgrn/usbip-win2/releases) | drivers are properly signed: no test-signing mode, Secure Boot stays on |
| share this machine's devices | [usbipd-win](https://github.com/dorssel/usbipd-win/releases) | also used by WSL |

Install whichever you need (or both). usbip-win2 restarts USB 3 hubs during
installation, so USB devices pause for a moment.

### 2. Install usb-bridge

Unzip the release, copy `usbbridge.exe` to `C:\Program Files\usb-bridge\`,
then from an Administrator prompt:

```
"C:\Program Files\usb-bridge\usbbridge.exe" service install
```

This installs and starts the `usb-bridge` service (automatic start, restarts
after failures). It runs as LocalSystem, the standard account for
services that drive device drivers: it runs usbipd-win and usbip-win2
commands, which need Administrator rights. The desktop app asks for
Administrator rights when it starts, to reach the service's control socket. State lives in `C:\ProgramData\usb-bridge`, accessible to
Administrators and SYSTEM only. The log is `usbbridge.log` in that folder.

Run `usbbridge` commands from an Administrator prompt.

### 3. Firewall

* If this machine shares devices, or accepts reverse connections, allow inbound TCP 3241:
  `New-NetFirewallRule -DisplayName "usb-bridge" -Direction Inbound -Protocol TCP -LocalPort 3241 -Action Allow`
* Block inbound TCP 3240. usbipd-win listens on 3240 on every network
  interface, so anything you share is also reachable there as plain,
  unauthenticated USB/IP. usb-bridge only uses 3240 on 127.0.0.1:
  `New-NetFirewallRule -DisplayName "block plain USB/IP" -Direction Inbound -Protocol TCP -LocalPort 3240 -Action Block`
  and disable usbipd-win's own allow rule.

## Device drivers on the using side

An attached device needs the same Windows driver it would need if plugged in
directly. Examples:

* Sonoff Zigbee 3.0 Dongle Plus and other CP210x adapters: the Silicon Labs
  CP210x VCP driver. Windows Update usually provides it on Windows 10/11;
  Windows Server does not.
* FTDI adapters: included with Windows.
* USB storage, keyboards, mice, printers: included with Windows.

## Updating

```
usbbridge service stop
copy /y usbbridge.exe "C:\Program Files\usb-bridge\"
usbbridge service start
```

Pairings and shares are kept; attached devices reconnect by themselves.

## Reconnecting

usbip-win2 has its own automatic reattach. usb-bridge turns it off for the
devices it attaches (it handles reconnection itself, including across
long outages).

## Uninstalling

```
usbbridge service uninstall
```

Then delete `C:\Program Files\usb-bridge` and, to forget the node key and
pairings, `C:\ProgramData\usb-bridge`.
