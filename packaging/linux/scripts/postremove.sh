#!/bin/sh
# deb: postrm remove|purge|upgrade|...; rpm: %postun 0 (remove) or 1
# (upgrade); Arch: post_remove OLD-VERSION.
case "${1:-}" in
upgrade|failed-upgrade|abort-install|abort-upgrade|disappear|1) exit 0 ;;
esac
[ -d /run/systemd/system ] && systemctl daemon-reload >/dev/null 2>&1
if [ "${1:-}" = purge ]; then
  # Debian purge: forget the node key, pairings and shares too.
  rm -rf /var/lib/usb-bridge
  if getent group usb-bridge >/dev/null 2>&1; then
    groupdel usb-bridge >/dev/null 2>&1 || true
  fi
elif [ -d /var/lib/usb-bridge ]; then
  echo "usb-bridge removed. Its state (node key, pairings, shares) is kept in"
  echo "/var/lib/usb-bridge for a reinstall; delete that folder to forget it."
fi
exit 0
