#!/bin/bash
# SHA-256 of the first MB megabytes of the local disk with the given serial.
#   hash-serial.sh SERIAL MB
set -euo pipefail
serial=${1:?serial}; mb=${2:?mb}
dev=$(lsblk -dn -o NAME,SERIAL | awk -v s="$serial" '$2==s{print "/dev/"$1}')
[ -n "$dev" ] || { echo "no disk with serial $serial"; exit 1; }
echo "$dev $(sudo dd if="$dev" bs=1M count="$mb" iflag=direct status=none | sha256sum | cut -d' ' -f1)"
