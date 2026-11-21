#!/bin/bash
# Mount the first partition of the disk with the given serial read-only and
# print the SHA-256 of a file on it (cross-OS check after a Windows client wrote it).
#   vfat-hash.sh SERIAL FILE
set -euo pipefail
serial=${1:?serial}; file=${2:?file}
dev=$(lsblk -dn -o NAME,SERIAL | awk -v s="$serial" '$2==s{print "/dev/"$1}')
[ -n "$dev" ] || { echo "no disk with serial $serial"; exit 1; }
sudo partprobe "$dev" 2>/dev/null || true
sleep 1
mnt=$(mktemp -d)
sudo mount -o ro "${dev}1" "$mnt"
sha256sum "$mnt/$file" | cut -d' ' -f1
sudo umount "$mnt"
rmdir "$mnt"
