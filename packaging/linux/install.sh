#!/bin/sh
# Install usbbridge on Linux: binary to /usr/bin, systemd unit, kernel
# modules loaded at boot. Run as root from the directory holding the
# usbbridge binary and usb-bridge.service.
#   sudo ./install.sh            install and start
#   sudo ./install.sh uninstall  stop and remove (keeps /var/lib/usb-bridge)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
if [ "$(id -u)" -ne 0 ]; then echo "run as root" >&2; exit 1; fi
case "${1:-install}" in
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
  systemctl daemon-reload
  systemctl enable usb-bridge.service
  # restart, not just start: on an update the old binary may still be running
  systemctl restart usb-bridge.service
  echo "usb-bridge installed and running. Try: sudo usbbridge status"
  ;;
uninstall)
  systemctl disable --now usb-bridge.service 2>/dev/null || true
  rm -f /etc/systemd/system/usb-bridge.service /usr/bin/usbbridge /etc/modules-load.d/usb-bridge.conf
  systemctl daemon-reload
  echo "usb-bridge removed; state kept in /var/lib/usb-bridge (delete it to forget keys and pairings)"
  ;;
*) echo "usage: $0 [install|uninstall]" >&2; exit 2 ;;
esac
