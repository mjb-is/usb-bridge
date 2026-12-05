#!/bin/sh
# deb: postinst configure [OLD-VERSION]; rpm: %post 1 (install) or 2 (upgrade);
# Arch: post_install NEW-VERSION.
action=install
case "${1:-}" in
configure) [ -n "${2:-}" ] && action=upgrade ;;
2) action=upgrade ;;
abort-upgrade|abort-remove|abort-deconfigure) action=upgrade ;;
esac
/usr/lib/usb-bridge/package-setup.sh "$action"
exit 0
