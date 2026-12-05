#!/bin/bash
# Package install, upgrade and removal test, run as root INSIDE a throwaway
# container or VM (it installs and removes the usb-bridge package).
#   pkg-inside.sh deb|rpm|arch OLD_PACKAGE NEW_PACKAGE OLD_VERSION NEW_VERSION
# Prints PASS/FAIL per check and a total; exits non zero on any failure.
set -uo pipefail
kind=$1 old=$2 new=$3 oldv=$4 newv=$5
pass=0; fail=0
check() { local n=$1; shift; if "$@" >/dev/null 2>&1; then echo "PASS  $n"; pass=$((pass+1)); else echo "FAIL  $n"; fail=$((fail+1)); fi; }
inst() {
  case $kind in
  deb) DEBIAN_FRONTEND=noninteractive apt-get install -y -q "$1" ;;
  rpm) dnf install -y -q --setopt=install_weak_deps=False "$1" ;;
  arch) pacman -U --noconfirm "$1" ;;
  esac
}
remove() {
  case $kind in
  deb) DEBIAN_FRONTEND=noninteractive apt-get remove -y -q usb-bridge ;;
  rpm) dnf remove -y -q usb-bridge ;;
  arch) pacman -R --noconfirm usb-bridge ;;
  esac
}
active() { for _ in $(seq 1 30); do systemctl is-active -q usb-bridge && return 0; sleep 0.5; done; return 1; }
sock() { for _ in $(seq 1 30); do [ -S /run/usb-bridge/ctl.sock ] && return 0; sleep 0.5; done; return 1; }

echo "== install $oldv"
inst "$old" 2>&1 | tail -15
check "binary installed, version $oldv" bash -c "usbbridge version | grep -q ' $oldv\$'"
check "service enabled" systemctl is-enabled -q usb-bridge
check "service running" active
check "control socket up" sock
check "status works" usbbridge status
check "paired only on by default" bash -c "usbbridge status | grep -q 'paired machines only'"
check "group usb-bridge exists" getent group usb-bridge
check "modules-load file" test -f /usr/lib/modules-load.d/usb-bridge.conf
check "options file installed" grep -q USBBRIDGE_OPTS /etc/default/usb-bridge
check "state dir owner only" bash -c "[ \"\$(stat -c %a /var/lib/usb-bridge)\" = 700 ]"
fp=$(usbbridge status | awk '/^Key:/{print $2}')
check "node key made ($fp)" test -n "$fp"
# A local change to the options file must survive an upgrade.
echo "# local change kept across upgrades" >> /etc/default/usb-bridge
# Web page through the options file.
sed -i 's|^#USBBRIDGE_OPTS=.*|USBBRIDGE_OPTS=--web 127.0.0.1:8443 --web-allow any|' /etc/default/usb-bridge
systemctl restart usb-bridge
active
sleep 1
check "web page from the options file (HTTPS)" bash -c "curl -sk https://127.0.0.1:8443/ | grep -qi usb-bridge || wget -qO- --no-check-certificate https://127.0.0.1:8443/ | grep -qi usb-bridge"

echo "== upgrade to $newv"
pid_before=$(systemctl show -p MainPID --value usb-bridge)
inst "$new" 2>&1 | tail -15
check "version $newv after upgrade" bash -c "usbbridge version | grep -q ' $newv\$'"
check "still enabled" systemctl is-enabled -q usb-bridge
check "running after upgrade" active
check "service restarted by the upgrade" bash -c "[ \"\$(systemctl show -p MainPID --value usb-bridge)\" != $pid_before ]"
sock
check "same node key after upgrade" bash -c "usbbridge status | grep -q 'Key: *$fp'"
check "options file change kept" grep -q "local change kept" /etc/default/usb-bridge
check "web page option kept" grep -q '^USBBRIDGE_OPTS=--web' /etc/default/usb-bridge

echo "== remove"
remove 2>&1 | tail -8
check "binary removed" bash -c "! test -e /usr/bin/usbbridge"
check "unit removed" bash -c "! test -e /usr/lib/systemd/system/usb-bridge.service"
check "service stopped" bash -c "! systemctl is-active -q usb-bridge"
check "no daemon process left" bash -c "! pgrep -x usbbridge"
check "state kept on remove" test -f /var/lib/usb-bridge/node.key
check "helper removed" bash -c "! test -e /usr/lib/usb-bridge/package-setup.sh"
if [ "$kind" = deb ]; then
  DEBIAN_FRONTEND=noninteractive apt-get purge -y -q usb-bridge 2>&1 | tail -3
  check "purge removes state" bash -c "! test -e /var/lib/usb-bridge"
  check "purge removes the options file" bash -c "! test -e /etc/default/usb-bridge"
  check "purge removes the group" bash -c "! getent group usb-bridge"
  check "package fully gone" bash -c "! dpkg -s usb-bridge 2>/dev/null | grep -q '^Status: install'"
fi

echo
echo "package test ($kind): $pass passed, $fail failed"
[ "$fail" -eq 0 ]
