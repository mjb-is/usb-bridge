#!/bin/bash
# arm64 package check on an amd64 machine, run as root inside a throwaway
# container: package metadata, then the arm64 binary from the .deb under
# qemu-aarch64 pairing with a native amd64 daemon and refusing an unpaired one.
#   pkg-arm64-inside.sh ARM64_DEB ARM64_RPM ARM64_ARCHPKG AMD64_DEB VERSION
set -uo pipefail
deb=$1 rpm=$2 apkg=$3 amd=$4 ver=$5
pass=0; fail=0
check() { local n=$1; shift; if "$@" >/dev/null 2>&1; then echo "PASS  $n"; pass=$((pass+1)); else echo "FAIL  $n"; fail=$((fail+1)); fi; }
DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends qemu-user file rpm zstd >/dev/null 2>&1
w=/root/a64; rm -rf $w; mkdir -p $w/deb $w/amd $w/arch
check "deb architecture arm64" bash -c "dpkg-deb -f '$deb' Architecture | grep -qx arm64"
check "rpm architecture aarch64" bash -c "rpm -qp --qf '%{ARCH}' '$rpm' 2>/dev/null | grep -qx aarch64"
tar --zstd -xf "$apkg" -C $w/arch .PKGINFO usr/bin/usbbridge 2>/dev/null
check "Arch package arch aarch64" grep -q '^arch = aarch64' $w/arch/.PKGINFO
dpkg-deb -x "$deb" $w/deb
dpkg-deb -x "$amd" $w/amd
check "deb binary is an aarch64 ELF" bash -c "file $w/deb/usr/bin/usbbridge | grep -q aarch64"
check "Arch binary is an aarch64 ELF" bash -c "file $w/arch/usr/bin/usbbridge | grep -q aarch64"
A="qemu-aarch64 $w/deb/usr/bin/usbbridge"
N=$w/amd/usr/bin/usbbridge
check "arm64 binary runs (version $ver)" bash -c "$A version | grep -q ' $ver\$'"
# arm64 daemon (sharer side) and native daemon (pairs with it); a second
# native daemon stays unpaired.
$A --dir $w/s-arm daemon --name pi-arm --listen 127.0.0.1:3291 >$w/arm.log 2>&1 &
$N --dir $w/s-amd daemon --name pc-amd --listen 127.0.0.1:3292 >$w/amd.log 2>&1 &
$N --dir $w/s-x daemon --name stranger --listen 127.0.0.1:3293 >$w/x.log 2>&1 &
for _ in $(seq 1 60); do [ -S $w/s-arm/ctl.sock ] && [ -S $w/s-amd/ctl.sock ] && [ -S $w/s-x/ctl.sock ] && break; sleep 0.5; done
check "arm64 daemon up" test -S $w/s-arm/ctl.sock
check "arm64 status: paired only" bash -c "$A --dir $w/s-arm status | grep -q 'paired machines only'"
code=$($A --dir $w/s-arm pair-code | awk '/^Pairing code:/{print $3}')
check "amd64 pairs with the arm64 node" bash -c "$N --dir $w/s-amd pair 127.0.0.1:3291 $code | grep -q 'Paired with pi-arm'"
check "amd64 lists the arm64 node's devices" $N --dir $w/s-amd remote pi-arm
check "unpaired node refused by the arm64 node" bash -c "$N --dir $w/s-x pair 127.0.0.1:3291 AAAA-BBBB-CCCC 2>&1 | grep -q 'not accepting pairing'"
code=$($N --dir $w/s-amd pair-code | awk '/^Pairing code:/{print $3}')
check "arm64 pairs to amd64 with reverse connect" bash -c "$A --dir $w/s-arm pair 127.0.0.1:3292 $code --reverse | grep -q 'Paired with pc-amd'"
kill %1 %2 %3 2>/dev/null
wait 2>/dev/null
echo
echo "arm64 package test: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
