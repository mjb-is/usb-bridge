#!/bin/bash
# Run the package test on several distributions at once (throwaway LXC
# containers, destroyed afterwards). Run as root on a Proxmox node in the
# folder with the packages, pkg-inside.sh and pkg-lxc.sh:
#   pkg-lxc-all.sh OLD_VERSION NEW_VERSION FIRST_VMID
set -uo pipefail
oldv=$1 newv=$2 base=$3
run() { # n template kind old new
  bash pkg-lxc.sh $((base + $1)) "$2" "$3" "$4" "$5" "$oldv" "$newv" > "log-$3-$1.txt" 2>&1
  echo "$2: $(tail -1 "log-$3-$1.txt")"
}
deb_o=usb-bridge_${oldv}-1_amd64.deb deb_n=usb-bridge_${newv}-1_amd64.deb
rpm_o=usb-bridge-${oldv}-1.x86_64.rpm rpm_n=usb-bridge-${newv}-1.x86_64.rpm
arch_o=usb-bridge-${oldv}-1-x86_64.pkg.tar.zst arch_n=usb-bridge-${newv}-1-x86_64.pkg.tar.zst
run 0 debian-12-standard_12.12-1_amd64.tar.zst deb "$deb_o" "$deb_n" &
run 1 debian-13-standard_13.6-1_amd64.tar.zst deb "$deb_o" "$deb_n" &
run 2 ubuntu-24.04-standard_24.04-2_amd64.tar.zst deb "$deb_o" "$deb_n" &
run 3 fedora-43-default_20260115_amd64.tar.xz rpm "$rpm_o" "$rpm_n" &
run 4 archlinux-base_20260420-1_amd64.tar.zst arch "$arch_o" "$arch_n" &
wait
