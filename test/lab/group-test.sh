#!/bin/bash
# Install for real, then use the control socket as a normal user through the
# usb-bridge group (no sudo), and check a user outside the group is refused.
set -u
~/src/test/lab/ub.sh stop
bash scripts/release.sh 0.0.0-lab >/dev/null || { echo "RELEASE BUILD FAIL"; exit 1; }
work=$(mktemp -d)
tar -C "$work" -xzf dist/usbbridge-0.0.0-lab-linux-amd64.tar.gz
sudo "$work/usbbridge-0.0.0-lab-linux-amd64/install.sh"
sleep 2
ls -ld /run/usb-bridge /run/usb-bridge/ctl.sock /var/lib/usb-bridge
ok1=no; ok2=no
out=$(sg usb-bridge -c "usbbridge status" 2>&1)
echo "$out" | head -2
echo "$out" | grep -q '^Node:' && ok1=yes
sudo useradd -M nobodytest 2>/dev/null
out2=$(sudo -u nobodytest usbbridge status 2>&1)
echo "outsider: $(echo "$out2" | head -1)"
echo "$out2" | grep -q 'permission denied' && ok2=yes
sudo userdel nobodytest 2>/dev/null
sudo "$work/usbbridge-0.0.0-lab-linux-amd64/install.sh" uninstall >/dev/null
sudo gpasswd -d "${TEST_USER:-$(id -un)}" usb-bridge >/dev/null 2>&1
sudo groupdel usb-bridge 2>/dev/null
sudo rm -rf /var/lib/usb-bridge "$work" dist
echo "group member allowed: $ok1, outsider refused: $ok2"
if [ $ok1 = yes ] && [ $ok2 = yes ]; then echo "GROUP TEST PASS"; else echo "GROUP TEST FAIL"; fi
