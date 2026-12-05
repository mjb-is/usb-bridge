#!/bin/sh
# deb: prerm remove|upgrade|deconfigure|failed-upgrade; rpm: %preun 0 (remove)
# or 1 (upgrade); Arch: pre_remove OLD-VERSION (only on removal).
case "${1:-}" in
upgrade|failed-upgrade|1) exit 0 ;;
esac
[ -x /usr/lib/usb-bridge/package-setup.sh ] && /usr/lib/usb-bridge/package-setup.sh remove
exit 0
