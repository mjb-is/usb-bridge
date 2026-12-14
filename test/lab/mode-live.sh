#!/bin/bash
# The using node chooses USB/IP or serial, and pairing both ways, end to end on
# one Linux machine: two Go nodes and the ESP32 node code (ubnode_host, with its
# fake CDC serial device) over real TLS connections and the real vhci driver.
# Run as root from the repo root:
#   mode-live.sh USBBRIDGE UBNODE_HOST
set -u
UB=${1:?usbbridge binary}
ESP=${2:?ubnode_host binary}
W=$(mktemp -d)
DEV=1209:0001:FAKE0001
pass=0 fail=0
pids=()
home() { "$UB" --dir "$W/home" "$@"; }
pc() { "$UB" --dir "$W/pc" "$@"; }
esp() { "$ESP" --dir "$W/esp" --name espfake "$@"; }
cleanup() {
  home detach espfake $DEV >/dev/null 2>&1
  sleep 1
  kill "${pids[@]}" 2>/dev/null
  wait 2>/dev/null
  rm -rf "$W"
}
trap cleanup EXIT
check() {
  local what=$1; shift
  if "$@" >/dev/null 2>&1; then pass=$((pass + 1)); echo "ok    $what"; else fail=$((fail + 1)); echo "FAIL  $what"; fi
}
waitfor() { # SECONDS COMMAND...
  local end=$((SECONDS + $1)); shift
  until "$@" >/dev/null 2>&1; do [ $SECONDS -lt $end ] || return 1; sleep 0.3; done
}
has() { grep -q "$1" <<<"$("${@:2}" 2>&1)"; }
hasnot() { ! has "$@"; }
tty_there() { ls /dev/serial/by-id/ 2>/dev/null | grep -q FAKE0001; }
tty_gone() { ! tty_there; }
code() { "$@" pair-code | sed -n 's/^Pairing code: //p'; }
echo_test() { # ADDRESS
  python3 - "$1" <<'EOF'
import os, socket, sys
h, p = sys.argv[1].rsplit(":", 1)
s = socket.create_connection((h, int(p)), 5)
s.settimeout(10)
want = b"U" + os.urandom(2000)
s.sendall(want)
got = b""
while len(got) < len(want):
    b = s.recv(4096)
    if not b:
        break
    got += b
sys.exit(0 if got == want else 1)
EOF
}

mkdir -p "$W/home" "$W/pc" "$W/esp"
"$UB" --dir "$W/home" daemon --name home --listen 127.0.0.1:3351 --no-mdns >"$W/home.log" 2>&1 & pids+=($!)
"$UB" --dir "$W/pc" daemon --name pc --listen 127.0.0.1:3352 --no-mdns >"$W/pc.log" 2>&1 & pids+=($!)
waitfor 10 home status
waitfor 10 pc status

echo "== the using node chooses the mode (ESP32 node code)"
check "ESP pairs with home" esp pair 127.0.0.1:3351 "$(code home)"
# Not through esp(): the pid would be a subshell's and the node would outlive us.
"$ESP" --dir "$W/esp" --name espfake run >"$W/esp.log" 2>&1 & pids+=($!)
check "home lists the device" waitfor 15 has "$DEV" home remote espfake
check "home knows the ESP only shares devices" grep -q '"share_only": *true' "$W/home/config.json"
check "attach --serial accepted" home attach espfake $DEV --serial
check "attached as a serial port" waitfor 20 has "tcp://127.0.0.1" home status
check "the ESP now offers it as serial" has "serial  " home remote espfake
check "and lists it as in use by home, with no program on the port" has "in use (by you)" home remote espfake
check "no USB device appeared" tty_gone
addr=$(home status | grep -o 'tcp://[0-9.:]*' | head -1)
check "2001 bytes there and back" echo_test "${addr#tcp://}"
check "detach" home detach espfake $DEV
check "attach --usbip accepted" home attach espfake $DEV --usbip
check "a USB serial device appears here" waitfor 20 tty_there
check "the ESP now offers it over USB/IP" has "USB/IP" home remote espfake
check "detach" home detach espfake $DEV
check "the USB device is gone" waitfor 10 tty_gone
check "attach with no choice takes it as offered" home attach espfake $DEV
check "a USB serial device appears here" waitfor 20 tty_there
check "detach" home detach espfake $DEV
waitfor 10 tty_gone
check "--serial with --usbip refused" hasnot "Attaching" home attach espfake $DEV --serial --usbip
check "--listen with --usbip refused" hasnot "Attaching" home attach espfake $DEV --usbip --listen 127.0.0.1:7050

echo "== pairing both ways (two Go nodes)"
check "pc pairs with home, one way" pc pair 127.0.0.1:3351 "$(code home)"
check "pc can ask home" pc remote home
check "home cannot ask pc" hasnot "BUSID" home remote pc
check "both-ways on" pc both-ways home on
check "home can ask pc now" waitfor 15 has "BUSID" home remote pc
check "both-ways off" pc both-ways home off
check "home cannot ask pc any more" hasnot "BUSID" home remote pc
check "pc can still ask home" pc remote home
check "unpair" pc unpair home
home unpair pc >/dev/null 2>&1
check "pair --both-ways" pc pair 127.0.0.1:3351 "$(code home)" --both-ways
check "pc can ask home" pc remote home
check "home can ask pc" waitfor 15 has "BUSID" home remote pc

echo "== an ESP32 only ever shares, whichever side types the code"
check "both ways refused for the paired ESP" has "only shares its own devices" home both-ways espfake on
mkdir -p "$W/esp2"
"$ESP" --dir "$W/esp2" --name espcode run --listen 3353 --code >"$W/esp2.log" 2>&1 & pids+=($!)
waitfor 10 grep -q "^Pairing code: " "$W/esp2.log"
c=$(sed -n 's/^Pairing code: \([^ ]*\).*/\1/p' "$W/esp2.log")
check "code of the ESP typed on pc, both ways asked: one way" has "Paired one way" pc pair 127.0.0.1:3353 "$c" --both-ways
check "pc lists its device" has "$DEV" pc remote espcode
check "pc keeps no connection open to it" hasnot '"reverse": *true' sed -n '/espcode/,/}/p' "$W/pc/config.json"

echo "$pass passed, $fail failed"
if [ $fail -gt 0 ]; then
  for l in home pc esp; do echo "-- $l"; tail -n 25 "$W/$l.log"; done
  exit 1
fi
echo MODE-LIVE-PASS
