#!/bin/bash
# Control experiment: export a device with the STOCK Linux usbip tools (no
# usb-bridge), to tell our bugs apart from driver or emulation quirks.
#   stock-usbipd.sh start BUSID | stop BUSID
set -u
busid=${2:?busid}
case "${1:-}" in
start)
  sudo modprobe usbip-host
  sudo usbip bind -b "$busid"
  sudo pkill -x usbipd 2>/dev/null || true
  sudo usbipd -D
  sleep 1
  sudo usbip list -l | grep -A1 "$busid" || true
  echo "stock usbipd running on :3240"
  ;;
stop)
  sudo pkill -x usbipd 2>/dev/null || true
  sudo usbip unbind -b "$busid" 2>/dev/null || true
  echo "stock usbipd stopped"
  ;;
esac
