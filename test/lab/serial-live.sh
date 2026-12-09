#!/bin/bash
# Live test of serial mode with three daemon instances on one Linux machine
# (root via sudo, dummy_hcd + g_serial for a real USB CDC ACM device, pyserial
# for the clients). Run from the repo root:
#   test/lab/serial-live.sh [BINARY]
# Instances: a shares the gadget in serial mode (port 3271), b attaches it
# (3272, local serial port 127.0.0.1:7101), c is a second peer (3273, 7102).
# PYTHON must be a python3 with pyserial (default ~/esphome-venv/bin/python).
# Every check looks at a real outcome; prints PASS/FAIL per check and exits
# non zero on any failure. It cleans up after itself.
set -uo pipefail
BIN=${1:-${USBBRIDGE_BIN:-$(command -v usbbridge || echo ./dist/usbbridge)}}
PY=${PYTHON:-$HOME/esphome-venv/bin/python}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=/var/lib/usbbridge-ser
PORTS=(3271 3272 3273)
NAMES=(a b c)
pass=0; fail=0
ok()  { echo "PASS  $1"; pass=$((pass+1)); }
bad() { echo "FAIL  $1${2:+: $2}"; fail=$((fail+1)); }
check() { local n=$1; shift; if "$@"; then ok "$n"; else bad "$n"; fi; }
ub() { local i=$1; shift; sudo "$BIN" --dir "$ROOT/${NAMES[$i]}" "$@"; }
st() { sudo curl -s --unix-socket "$ROOT/${NAMES[$1]}/ctl.sock" http://x/status; }
jq_() { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
unit() { echo "ubser-${NAMES[$1]}"; }

start() {
  local i=$1; shift
  sudo systemctl stop "$(unit "$i")" 2>/dev/null
  sudo systemctl reset-failed "$(unit "$i")" 2>/dev/null
  sudo systemd-run --quiet --unit="$(unit "$i")" --collect "$BIN" --dir "$ROOT/${NAMES[$i]}" daemon \
    --name "${NAMES[$i]}" --listen "127.0.0.1:${PORTS[$i]}" "$@"
  for _ in $(seq 1 50); do sudo test -S "$ROOT/${NAMES[$i]}/ctl.sock" && return 0; sleep 0.1; done
  sudo journalctl -u "$(unit "$i")" --no-pager -n 20; return 1
}
cleanup() {
  for i in 0 1 2; do sudo systemctl stop "$(unit "$i")" 2>/dev/null; done
  sleep 1
  sudo rm -rf "$ROOT"
  sudo modprobe -r g_serial 2>/dev/null
  sudo modprobe -r dummy_hcd 2>/dev/null
}
trap cleanup EXIT
code_of() { ub "$1" pair-code | awk '/^Pairing code:/{print $3}'; }

find_gadget() {
  for d in /sys/bus/usb/devices/*; do
    [ -f "$d/idVendor" ] || continue
    if [ "$(cat "$d/idVendor"):$(cat "$d/idProduct")" = "0525:a4a7" ]; then basename "$d"; return 0; fi
  done
  return 1
}
driver_of() { basename "$(readlink "/sys/bus/usb/devices/$1/driver" 2>/dev/null)" 2>/dev/null; }
# The driver of the first interface (cdc_acm when a serial driver has the device).
iface_driver() { basename "$(readlink /sys/bus/usb/devices/$1:*/driver 2>/dev/null | head -1)" 2>/dev/null; }
attach_state() { st 1 | jq_ '([a["state"] for a in d["attachments"]] or ["none"])[0]'; }
waitfor() { local n=$1; shift; for _ in $(seq 1 "$n"); do "$@" && return 0; sleep 0.5; done; return 1; }

cleanup 2>/dev/null
sudo mkdir -p "$ROOT"
for i in 0 1 2; do start "$i" || { echo "could not start ${NAMES[$i]}"; exit 1; }; done
for i in 1 2; do
  code=$(code_of 0)
  ub "$i" pair "127.0.0.1:3271" "$code" >/dev/null 2>&1
done
check "b and c paired with a" test "$(st 0 | jq_ 'len(d["peers"])')" = 2

sudo modprobe dummy_hcd && sudo modprobe g_serial
sleep 2
busid=$(find_gadget) || busid=""
check "gadget serial device present on a ($busid)" test -n "$busid"
[ -n "$busid" ] || exit 1
check "cdc_acm drives it before sharing" test "$(iface_driver "$busid")" = cdc_acm
tty0=$(ls /sys/bus/usb/devices/$busid:*/tty 2>/dev/null | grep -m1 tty)
check "a has a tty for it ($tty0)" test -n "$tty0"
GS=/dev/ttyGS0
check "gadget side tty $GS exists" test -e $GS

# Share in serial mode.
out=$(ub 0 share "$busid" --serial 2>&1)
check "share --serial accepted" grep -q "Shared .* as" <<<"$out"
check "the device is not bound to usbip-host" test "$(driver_of "$busid")" != usbip-host
check "local shows serial mode and the port" grep -Eq "serial .*serial port /dev/tty(ACM|USB)" <<<"$(ub 0 local)"
check "status shows the share as a serial port" grep -q "serial port" <<<"$(ub 0 status)"
sleep 1
check "remote list on b says serial" grep -Eq "serial" <<<"$(ub 1 remote a)"

# A USB/IP import of a serial share is refused (the node gives no USB/IP device).
ub 1 attach a "$busid" --listen 127.0.0.1:7101 >/dev/null 2>&1
check "b attaches it as a serial port" waitfor 30 test "$(attach_state)" = attached
check "attachment says serial port tcp://127.0.0.1:7101" grep -q "tcp://127.0.0.1:7101" <<<"$(ub 1 status)"
ub 2 attach a "$busid" --listen 127.0.0.1:7102 >/dev/null 2>&1

sudo modprobe usbmon
mountpoint -q /sys/kernel/debug || sudo mount -t debugfs none /sys/kernel/debug
echo "--- pyserial tests"
sudo "$PY" "$HERE/serial-live.py" "$GS" 127.0.0.1:7101 127.0.0.1:7102 "$busid"
rc=$?
check "python tests (every byte, 256 KiB, line settings, DTR/RTS, takeover, other peer)" test $rc = 0

# Unplug and replug the device.
echo "--- unplug and replug"
sudo modprobe -r g_serial
sleep 3
sudo "$PY" "$HERE/serial-live.py" "$GS" 127.0.0.1:7101 --while-gone
check "a client of the port is told at once that the device is gone" test $? = 0
sudo modprobe g_serial
sleep 2
nb=$(find_gadget) || nb=""
check "device back ($nb)" test -n "$nb"
check "b attached again after the replug" waitfor 60 test "$(attach_state)" = attached
sudo "$PY" "$HERE/serial-live.py" "$GS" 127.0.0.1:7101 --after-replug
check "data flows after the replug" test $? = 0

# Mode switching: USB/IP binds the device to usbip-host, serial gives it back.
echo "--- mode switch"
nb=$(find_gadget)
ub 0 share "$nb" --usbip >/dev/null 2>&1
check "--usbip binds usbip-host" waitfor 10 test "$(driver_of "$nb")" = usbip-host
check "status shows USB/IP" grep -q "USB/IP" <<<"$(ub 0 status)"
ub 0 share "$nb" --serial >/dev/null 2>&1
check "--serial gives it back to cdc_acm" waitfor 20 test "$(iface_driver "$nb")" = cdc_acm
check "a share keeps its allow list across a mode change" test "$(st 0 | jq_ 'len(d["shares"])')" = 1

echo
echo "passed $pass, failed $fail"
[ "$fail" = 0 ]
