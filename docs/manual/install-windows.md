# Installing on Windows

Windows 10 1903 or later, Windows 11, Windows Server 2019 or later (x64).

## 1. Drivers

usb-bridge uses two existing open source projects for the kernel side:

| To... | Install | Notes |
|---|---|---|
| **use** devices from other machines | [usbip-win2](https://github.com/vadimgrn/usbip-win2/releases) | drivers are properly signed: no test-signing mode, Secure Boot stays on |
| **share** this machine's devices | [usbipd-win](https://github.com/dorssel/usbipd-win/releases) | also used by WSL |

Install whichever you need (or both). usbip-win2 restarts USB 3 hubs during
installation, so USB devices pause for a moment.

## 2. Install usb-bridge

Unzip the release, copy `usbbridge.exe` to `C:\Program Files\usb-bridge\`,
then from an **Administrator** prompt:

```
"C:\Program Files\usb-bridge\usbbridge.exe" service install
```

This installs and starts the `usb-bridge` service (automatic start, restarts
after failures). It runs as **LocalSystem**, the standard account for
services that drive device drivers: it runs usbipd-win and usbip-win2
commands, which need Administrator rights. The desktop app asks for
Administrator rights when it starts, to reach the service's control socket. State lives in `C:\ProgramData\usb-bridge`, accessible to
Administrators and SYSTEM only. The log is `usbbridge.log` in that folder.

Run `usbbridge` commands from an Administrator prompt.

## 3. Firewall

* If this machine **shares** devices, allow inbound TCP **3241**:
  `New-NetFirewallRule -DisplayName "usb-bridge" -Direction Inbound -Protocol TCP -LocalPort 3241 -Action Allow`
* **Block inbound TCP 3240.** usbipd-win listens on 3240 on every network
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
