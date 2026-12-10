#!/bin/sh
# Install usbbridge on Linux: binary to /usr/bin, systemd unit, kernel
# modules loaded at boot. Run as root from the directory holding the
# usbbridge binary and usb-bridge.service.
#   sudo ./install.sh                    install and start
#   sudo ./install.sh --web [PORT]       also serve the web page (HTTPS, default port 8443)
#        [--web-allow LIST]              who may reach it: any (default), or addresses and ranges
#                                        such as 192.168.1.0/24,10.0.0.5
#   sudo ./install.sh --no-web           turn the web page off again
#   sudo ./install.sh uninstall          stop and remove (keeps /var/lib/usb-bridge)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
if [ "$(id -u)" -ne 0 ]; then echo "run as root" >&2; exit 1; fi
defaults=/etc/default/usb-bridge

action=install
web=""        # "": leave as it is, on, off
port=8443
allow=any
while [ $# -gt 0 ]; do
  case "$1" in
  install|uninstall) action=$1 ;;
  --web)
    web=on
    case "${2:-}" in [0-9]*) port=$2; shift ;; esac
    ;;
  --web-allow)
    [ $# -ge 2 ] || { echo "--web-allow needs a list" >&2; exit 2; }
    allow=$2; shift ;;
  --no-web) web=off ;;
  *) echo "usage: $0 [install|uninstall] [--web [PORT]] [--web-allow LIST] [--no-web]" >&2; exit 2 ;;
  esac
  shift
done
case "$port" in *[!0-9]*|"") echo "bad port $port" >&2; exit 2 ;; esac
case "$allow" in *[!0-9A-Za-z.:/,]*) echo "bad --web-allow list" >&2; exit 2 ;; esac

# Installed from a .deb, .rpm or Arch package? Then the package manager owns
# the files: update or remove it with the package manager instead.
packaged() {
  { command -v dpkg >/dev/null 2>&1 && dpkg -S /usr/bin/usbbridge >/dev/null 2>&1; } ||
  { command -v rpm >/dev/null 2>&1 && rpm -qf /usr/bin/usbbridge >/dev/null 2>&1; } ||
  { command -v pacman >/dev/null 2>&1 && pacman -Qo /usr/bin/usbbridge >/dev/null 2>&1; }
}
if packaged; then
  echo "usb-bridge is installed from a package here: update or remove it with the" >&2
  echo "package manager (apt, dnf or pacman), not with install.sh." >&2
  exit 1
fi

case "$action" in
install)
  # Members of this group may use the control socket (GUI, TUI, CLI without sudo).
  groupadd -f -r usb-bridge
  if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
    usermod -aG usb-bridge "$SUDO_USER"
    echo "added $SUDO_USER to group usb-bridge (log out and in again to use it without sudo)"
  fi
  install -m 0755 "$here/usbbridge" /usr/bin/usbbridge
  install -m 0644 "$here/usb-bridge.service" /etc/systemd/system/usb-bridge.service
  printf 'usbip-host\nvhci-hcd\n' > /etc/modules-load.d/usb-bridge.conf
  for m in usbip-host vhci-hcd; do
    modprobe "$m" 2>/dev/null || echo "warning: kernel module $m not available (see README: package per distribution)" >&2
  done
  case "$web" in
  on)
    printf '# usb-bridge daemon options (written by install.sh)\nUSBBRIDGE_OPTS=--web :%s --web-allow %s\n' "$port" "$allow" > "$defaults"
    chmod 0644 "$defaults"
    ;;
  off)
    rm -f "$defaults"
    ;;
  esac
  systemctl daemon-reload
  systemctl enable usb-bridge.service
  # restart, not just start: on an update the old binary may still be running
  systemctl restart usb-bridge.service
  echo "usb-bridge installed and running. Try: sudo usbbridge status"
  if [ -f "$defaults" ] && grep -q -- '--web' "$defaults"; then
    p=$(sed -n 's/.*--web :\([0-9]*\).*/\1/p' "$defaults")
    ip=$(hostname -I 2>/dev/null | awk '{print $1}')
    echo
    echo "Web page: https://${ip:-THIS-MACHINE}:${p:-8443}/"
    echo "  The browser warns once about the self-signed certificate; the daemon log"
    echo "  shows its SHA-256 to compare (journalctl -u usb-bridge | grep certificate)."
    echo "  Password: admin until changed. Change it on the page: pairing and sharing"
    echo "  from the page stay off until then. Forgotten: sudo usbbridge web reset-password"
    echo "  Open TCP port ${p:-8443} in the firewall if there is one (for example: sudo ufw allow ${p:-8443}/tcp)."
  fi
  ;;
uninstall)
  systemctl disable --now usb-bridge.service 2>/dev/null || true
  # routes a crashed daemon left behind (only ones it recorded as its own)
  [ -x /usr/bin/usbbridge ] && /usr/bin/usbbridge rto-cleanup >/dev/null 2>&1 || true
  rm -f /etc/systemd/system/usb-bridge.service /usr/bin/usbbridge /etc/modules-load.d/usb-bridge.conf "$defaults"
  systemctl daemon-reload
  echo "usb-bridge removed; state kept in /var/lib/usb-bridge (delete it to forget keys and pairings)"
  ;;
esac
