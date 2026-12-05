# Installing on Linux

Works on x86-64 and arm64 (including Raspberry Pi 4 and 5), with any kernel
from about 4.19 that has the USB/IP drivers.

## 1. Kernel drivers

usb-bridge needs two kernel modules: `usbip-host` (to share) and `vhci-hcd`
(to attach). Most distributions ship them, sometimes in an extra package:

| Distribution | Package with the modules |
|---|---|
| Debian 12 / 13 | the standard kernel (`linux-image-amd64` / `-arm64`). The `-cloud` kernels used by cloud images do **not** have them |
| Ubuntu, Linux Mint | `linux-modules-extra-$(uname -r)` (installed by default on desktop systems) |
| Fedora | `kernel-modules-extra` (`sudo dnf install kernel-modules-extra`, then reboot if the kernel was updated) |
| Raspberry Pi OS (bookworm, trixie) | the default kernel |
| Arch Linux | the default kernel (tested with 7.2, sharing and using) |

Check with:

```
sudo modprobe usbip-host && sudo modprobe vhci-hcd && echo OK
```

## 2. Install

Download the archive for your machine (`linux-amd64` or `linux-arm64`) from
the releases page, then:

```
tar xzf usbbridge-<version>-linux-<arch>.tar.gz
cd usbbridge-<version>-linux-<arch>
sudo ./install.sh
```

The installer:

* copies `usbbridge` to `/usr/bin`,
* installs and starts the systemd service `usb-bridge`,
* loads the kernel modules now and at every boot,
* creates the group `usb-bridge` and adds you to it (log out and in to use
  `usbbridge` without sudo).

On a machine with no screen add `--web` for the web page (HTTPS on port
8443, password `admin` until changed): `sudo ./install.sh --web`. See
[Headless installs](headless.md).

State (node key, config, pairings) lives in `/var/lib/usb-bridge`, readable
by root only.

The service runs as **root**: binding devices to the USB/IP drivers and
handing sockets to the kernel are root-only sysfs operations. The unit locks
everything else down (read-only system, no access to home directories,
private /tmp, no new privileges, only the network families it needs). The
desktop app and TUI run as your normal user and talk to the service through
its control socket.

## 3. Firewall

The node that **shares** must accept TCP **3241** from the nodes that attach.
For example with ufw: `sudo ufw allow 3241/tcp`. A node that only attaches
needs no inbound port.

## Updating

Run the new archive's `install.sh`; it replaces the binary and restarts the
service. Pairings and shares are kept. Attached devices reconnect by
themselves after the restart.

## Uninstalling

```
sudo ./install.sh uninstall
```

This keeps `/var/lib/usb-bridge`. Delete it too to forget the node key and
all pairings.

## Running without the installer

The daemon is one static binary: `sudo usbbridge daemon` runs it in the
foreground. `--dir DIR` uses another state directory, which is how several
test nodes can run on one machine.
