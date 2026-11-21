#!/bin/bash
# Build a release, install it as the real hardened systemd service, prove it
# can bind and release a device through sysfs, then uninstall. Run in ~/src.
set -u
command -v zip >/dev/null || sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq zip >/dev/null 2>&1
~/src/test/lab/ub.sh stop
bash scripts/release.sh 0.0.0-lab >/dev/null || { echo "RELEASE BUILD FAIL"; exit 1; }
ls dist
work=$(mktemp -d)
tar -C "$work" -xzf dist/usbbridge-0.0.0-lab-linux-amd64.tar.gz
sudo "$work/usbbridge-0.0.0-lab-linux-amd64/install.sh"
sleep 2
systemctl is-active usb-bridge
sudo usbbridge status | head -4
sudo usbbridge share 46f4:0001:UBSTICK0002
sleep 1
drv=$(basename "$(readlink /sys/bus/usb/devices/2-2/driver)")
echo "2-2 driver while shared: $drv"
sudo usbbridge unshare 46f4:0001:UBSTICK0002
sleep 2
drv2=$(basename "$(readlink /sys/bus/usb/devices/2-2/driver)")
echo "2-2 driver after unshare: $drv2"
sudo "$work/usbbridge-0.0.0-lab-linux-amd64/install.sh" uninstall
sudo rm -rf /var/lib/usb-bridge "$work" dist
systemctl is-active usb-bridge
if [ "$drv" = usbip-host ] && [ "$drv2" = usb ]; then echo "INSTALL TEST PASS"; else echo "INSTALL TEST FAIL"; fi
~/src/test/lab/ub.sh start srv >/dev/null
