# Installing on Linux

Works on x86-64 and arm64 (including Raspberry Pi 4 and 5), with any kernel
from about 4.19 that has the USB/IP drivers.

## 1. Kernel drivers

usb-bridge needs two kernel modules: `usbip-host` (to share) and `vhci-hcd`
(to attach). Most distributions ship them, sometimes in an extra package:

| Distribution | Package with the modules |
|---|---|
| Debian 12 / 13 | the standard kernel (`linux-image-amd64` / `-arm64`). The `-cloud` kernels used by cloud images do not have them |
| Ubuntu, Linux Mint | `linux-modules-extra-$(uname -r)` (installed by default on desktop systems) |
| Fedora | `kernel-modules-extra` (`sudo dnf install kernel-modules-extra`, then reboot if the kernel was updated) |
| Raspberry Pi OS (bookworm, trixie) | the default kernel |
| Arch Linux | the default kernel (tested with 7.2, sharing and using) |

Check with:

```
sudo modprobe usbip-host && sudo modprobe vhci-hcd && echo OK
```

## 2. Install from a package (recommended)

The project's releases page has packages (until a release is published, build
them with `scripts/packages.sh VERSION`, which needs
[nfpm](https://nfpm.goreleaser.com)) for x86-64 (`amd64` / `x86_64`) and arm64
(`arm64` / `aarch64`, including Raspberry Pi OS 64-bit):

| Distribution | Install | Update | Remove |
|---|---|---|---|
| Debian, Ubuntu, Mint, Raspberry Pi OS | `sudo apt install ./usb-bridge_<version>-1_<arch>.deb` | the same with the new file | `sudo apt remove usb-bridge` (keeps pairings) or `sudo apt purge usb-bridge` (forgets them) |
| Fedora, RHEL family | `sudo dnf install ./usb-bridge-<version>-1.<arch>.rpm` | the same with the new file | `sudo dnf remove usb-bridge` |
| Arch Linux | `sudo pacman -U usb-bridge-<version>-1-<arch>.pkg.tar.zst` | the same with the new file | `sudo pacman -R usb-bridge` |

The package:

* installs `usbbridge` in `/usr/bin` and the systemd service `usb-bridge`,
  enables it and starts it (an update restarts it; devices reconnect by
  themselves),
* loads the kernel modules now and at every boot
  (`/usr/lib/modules-load.d/usb-bridge.conf`) and says which package to add
  when they are missing,
* creates the group `usb-bridge`. Add yourself to use `usbbridge` without
  sudo: `sudo usermod -aG usb-bridge $USER`, then log in again,
* installs `/etc/default/usb-bridge` for daemon options. It is a
  configuration file: your changes are kept on updates.

Web page on a machine with no screen: edit `/etc/default/usb-bridge`,
remove the `#` in front of `USBBRIDGE_OPTS` and set who may open it, for
example `USBBRIDGE_OPTS=--web :8443 --web-allow 192.168.1.0/24`, then
`sudo systemctl restart usb-bridge`. See [Headless installs](headless.md).

Removing keeps `/var/lib/usb-bridge` (node key, pairings, shares) for a
reinstall, except `apt purge`, which deletes it and the group. Note that
purge also deletes state left there by an earlier `install.sh`
installation.

The packages are not signed yet: `dnf` says it skipped the OpenPGP check
for a local file, which is expected.

## 2b. Install from the archive

Use this on distributions without a package above. Do not mix the two:
`install.sh` refuses to run when the package is installed. Download the
archive for your machine (`linux-amd64` or `linux-arm64`) from the releases
page, then:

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

The service runs as root: binding devices to the USB/IP drivers and
handing sockets to the kernel are root-only sysfs operations. The unit locks
everything else down (read-only system, no access to home directories,
private /tmp, no new privileges, only the network families it needs). The
desktop app and TUI run as your normal user and talk to the service through
its control socket.

## 3. Firewall

The node that shares must accept TCP 3241 from the nodes that attach.
For example with ufw: `sudo ufw allow 3241/tcp`. A node that only attaches
needs no inbound port.

## Updating

With a package: install the new package file. With the archive: run the new
archive's `install.sh`; it replaces the binary and restarts the service. Pairings and shares are kept. Attached devices reconnect by
themselves after the restart.

## Uninstalling

With a package: see the table above. With the archive:

```
sudo ./install.sh uninstall
```

This keeps `/var/lib/usb-bridge`. Delete it too to forget the node key and
all pairings.

## Running without the installer

The daemon is one static binary: `sudo usbbridge daemon` runs it in the
foreground. `--dir DIR` uses another state directory, which is how several
test nodes can run on one machine.
