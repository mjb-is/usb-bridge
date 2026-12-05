#!/bin/bash
# Remove every trace of a lab test node from a borrowed machine: stop and wipe
# the transient unit and its state, unload the USB/IP modules if nothing else
# uses them, delete ~/usbbridge-test. Run as root: cleanup-node.sh USER_HOME
set -u
home=${1:-${SUDO_USER:+/home/$SUDO_USER}}
home=${home:-$HOME}
systemctl stop usbbridge-test 2>/dev/null || true
systemctl reset-failed usbbridge-test 2>/dev/null || true
rm -rf /var/lib/usbbridge-test /run/usb-bridge
for m in vhci_hcd usbip_host usbip_core; do
  if lsmod | grep -q "^$m "; then modprobe -r "$m" 2>/dev/null && echo "unloaded $m" || echo "kept $m (in use)"; fi
done
rm -rf "$home/usbbridge-test"
echo "cleanup done on $(uname -n)"
