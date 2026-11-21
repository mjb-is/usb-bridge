#!/bin/bash
# Write a random pattern to an attached remote USB disk, read it back, compare.
#   disk-integrity.sh SERIAL [MB]
# Prints write and read throughput and the SHA-256 written.
set -euo pipefail
serial=${1:?serial}; mb=${2:-128}
dev=$(lsblk -dn -o NAME,SERIAL | awk -v s="$serial" '$2==s{print "/dev/"$1}')
[ -n "$dev" ] || { echo "no disk with serial $serial"; exit 1; }
pat=/tmp/pattern.bin
head -c $((mb*1024*1024)) /dev/urandom > $pat
want=$(sha256sum $pat | cut -d' ' -f1)
t0=$(date +%s.%N)
sudo dd if=$pat of="$dev" bs=1M oflag=direct conv=fsync status=none
t1=$(date +%s.%N)
sudo sh -c "echo 3 > /proc/sys/vm/drop_caches"
got=$(sudo dd if="$dev" bs=1M count=$mb iflag=direct status=none | sha256sum | cut -d' ' -f1)
t2=$(date +%s.%N)
echo "device $dev"
awk -v mb="$mb" -v a="$t0" -v b="$t1" -v c="$t2" 'BEGIN{printf "write %.1f MB/s, read %.1f MB/s\n", mb/(b-a), mb/(c-b)}'
echo "sha256 $want"
if [ "$want" = "$got" ]; then echo "INTEGRITY PASS"; else echo "INTEGRITY FAIL (read back $got)"; exit 1; fi
