#!/bin/bash
# Run pkg-inside.sh in a throwaway Proxmox LXC container, then destroy it.
# Run as root on a Proxmox node, from a folder holding pkg-inside.sh and the
# packages:
#   pkg-lxc.sh VMID TEMPLATE deb|rpm|arch OLD_PKG NEW_PKG OLD_VERSION NEW_VERSION
# TEMPLATE is a name from 'pveam available' (downloaded to 'local' if needed).
# Uses local-lvm, 1 core, 512 MB, DHCP on vmbr0. The container is destroyed
# on exit, whatever happens.
set -uo pipefail
id=$1 tmpl=$2 kind=$3 old=$4 new=$5 oldv=$6 newv=$7
if pct status "$id" >/dev/null 2>&1 || qm status "$id" >/dev/null 2>&1; then
  echo "VMID $id is in use" >&2; exit 2
fi
if pvesh get /cluster/resources --type vm --output-format json | grep -q "\"vmid\":$id[,}]"; then
  echo "VMID $id is in use elsewhere in the cluster" >&2; exit 2
fi
if ! pveam list local | grep -q "$tmpl"; then
  pveam download local "$tmpl" >/dev/null || { echo "template download failed" >&2; exit 2; }
fi
cleanup() { pct stop "$id" >/dev/null 2>&1; pct destroy "$id" --purge >/dev/null 2>&1; }
trap cleanup EXIT
pct create "$id" "local:vztmpl/$tmpl" --hostname "usbb-pkgtest-$id" --memory 512 --swap 0 --cores 1 \
  --rootfs local-lvm:4 --net0 name=eth0,bridge=vmbr0,ip=dhcp --unprivileged 1 --features nesting=1 \
  --description "usb-bridge package test, throwaway: delete if found" >/dev/null || exit 2
pct start "$id" || exit 2
for _ in $(seq 1 60); do pct exec "$id" -- sh -c 'ip -4 route | grep -q default' 2>/dev/null && break; sleep 1; done
sleep 3
case $kind in
deb|arm64) pct exec "$id" -- sh -c 'DEBIAN_FRONTEND=noninteractive apt-get update -q >/dev/null && apt-get install -y -q curl >/dev/null' ;;
rpm) pct exec "$id" -- sh -c 'command -v curl >/dev/null || dnf install -y -q curl >/dev/null' ;;
arch) pct exec "$id" -- sh -c 'pacman-key --init >/dev/null 2>&1; pacman-key --populate archlinux >/dev/null 2>&1; command -v curl >/dev/null || pacman -Sy --noconfirm curl >/dev/null' ;;
esac
pct exec "$id" -- mkdir -p /root/t
if [ "$kind" = arm64 ]; then
  # OLD_PKG is a space separated list: arm64 .deb .rpm .pkg.tar.zst and the amd64 .deb.
  set -- $old
  for f in pkg-arm64-inside.sh "$@"; do pct push "$id" "$f" "/root/t/$(basename "$f")"; done
  pct exec "$id" -- bash /root/t/pkg-arm64-inside.sh "/root/t/$1" "/root/t/$2" "/root/t/$3" "/root/t/$4" "$newv"
  exit
fi
for f in pkg-inside.sh "$old" "$new"; do pct push "$id" "$f" "/root/t/$(basename "$f")"; done
pct exec "$id" -- bash /root/t/pkg-inside.sh "$kind" "/root/t/$(basename "$old")" "/root/t/$(basename "$new")" "$oldv" "$newv"
