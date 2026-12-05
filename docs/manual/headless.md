# Headless installs: the web page

A Raspberry Pi in the loft, a thin client in a cupboard or a NUC with no
screen can be managed from a browser: the node serves the same screens as
the [desktop app](gui.md) on an HTTPS page with a password.

![Web page, logged in](../images/web-overview.png)

## Install

On Linux (Raspberry Pi OS, Debian, Ubuntu, Fedora, ...), from the release
archive:

```
sudo ./install.sh --web
```

That installs the service as usual and adds the web page on port 8443 for
every address (`/etc/default/usb-bridge` holds the options). Variations:

| Command | Result |
|---|---|
| `sudo ./install.sh --web 9443` | another port |
| `sudo ./install.sh --web --web-allow 192.168.1.0/24` | only the home network may reach it |
| `sudo ./install.sh --web --web-allow 192.168.1.20,10.8.0.0/24` | one PC and a VPN range |
| `sudo ./install.sh --no-web` | turn the page off again |

Installed from a `.deb`, `.rpm` or Arch package instead: edit
`/etc/default/usb-bridge` (its comments show the line), for example
`USBBRIDGE_OPTS=--web :8443 --web-allow 192.168.1.0/24`, then
`sudo systemctl restart usb-bridge`. The package keeps your change on
updates.

Open the firewall port if the machine has a firewall, for example
`sudo ufw allow 8443/tcp`.

On Windows: the installer has a "Web page" option (see
[Installing on Windows](install-windows.md)); or as Administrator:

```
usbbridge.exe service install --web :8443 --web-allow any
netsh advfirewall firewall add rule name="usb-bridge web" dir=in action=allow protocol=TCP localport=8443
```

By hand, any system: `usbbridge daemon --web :8443 --web-allow any`.

## First visit

1. Browse to `https://MACHINE:8443/` (the installer prints the address).
2. The browser warns about the certificate once. The page uses a
   certificate the node makes from its own key, which no authority has
   signed. To be sure it is the right machine, compare the SHA-256 the
   browser shows (certificate details) with the one in the log:
   `journalctl -u usb-bridge | grep certificate`. Then accept it.
3. Log in with the password `admin`.
4. An amber banner asks for a new password. Pairing, sharing and reverse
   connect are refused from the page until it is changed, so a machine
   left on the default cannot be taken over from the network. Choose
   "Change it now": 8 characters or more. Every other browser is logged
   out.

After that the page works like the desktop app: share devices, show a
pairing code, pair, attach and detach.

| Log in | The default password banner | Changing it |
|---|---|---|
| ![Log in](../images/web-login.png) | ![Banner](../images/web-banner.png) | ![Change password](../images/web-change-password.png) |

## Security

* **HTTPS by default**, TLS 1.2 or newer. The certificate names the host
  name, `NAME.local`, `localhost` and the machine's addresses at start.
  Your own certificate (for example from Let's Encrypt for a name in your
  domain): add `--web-cert FILE --web-key FILE` to the options. It is read
  again when the file changes, so renewals need no restart.
* **Password**: stored hashed (PBKDF2-HMAC-SHA256, 120000 rounds, random
  salt) in `web-password` in the state directory, readable by root only.
  No file means the default, `admin`.
* **Sessions**: a random token in a cookie that is HttpOnly, Secure and
  SameSite=Strict; it ends after 24 hours without use, after 7 days in any
  case, on Log out, and when the password changes (also from the command
  line).
* **Wrong passwords**: 5 from one address lock that address out for a
  minute, then 2, 4 and up to 15 minutes; 30 a minute from all addresses
  together pause logins for a minute. Wrong passwords are logged with the
  address.
* **Cross site requests**: every call needs the `X-Requested-With:
  usbbridge` header and the same origin, and only the page's own methods
  can be called.
* **Who may connect**: `--web-allow`. Without it only the machine itself
  (loopback) may. `any` is fine on a home network with the password set;
  on a machine with a public address, list your own networks instead, or
  keep the page on a VPN.

## Forgotten password

On the machine itself:

```
sudo usbbridge web reset-password
```

The password is `admin` again (with the banner, and pairing and sharing
off until it is changed) and every web login ends. A running service
notices by itself.

## Home Assistant

The [Home Assistant app](home-assistant.md) runs the same page behind Home
Assistant's ingress, which logs users in itself and talks plain HTTP to the
app. There the page has no login and no HTTPS of its own: the daemon sees
that `--web-allow` names only the ingress proxy (`172.30.32.x`) and turns
both off. Anything else keeps them on unless `--web-login off` or
`--web-tls off` is given (the log then warns).

## Options

| Option | Default | Meaning |
|---|---|---|
| `--web ADDR` | off | address and port, for example `:8443` |
| `--web-allow LIST` | loopback only | addresses, CIDR ranges, or `any` |
| `--web-login on\|off\|auto` | `auto` | the password (off only behind ingress) |
| `--web-tls on\|off\|auto` | `auto` | HTTPS (off only behind ingress) |
| `--web-cert FILE`, `--web-key FILE` | none | your own certificate and key (PEM) |
