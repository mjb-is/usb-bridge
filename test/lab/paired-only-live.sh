#!/bin/bash
# Live test of the paired only listener with three daemon instances on one
# Linux machine (root via sudo, usbip modules, dummy_hcd + g_serial for a
# real USB serial device to share). Run from the repo root:
#   test/lab/paired-only-live.sh [BINARY]
# Instances: a (shares, port 3261), b (attaches, 3262), c (stranger, 3263).
# Every check looks at a real outcome; the script prints PASS/FAIL per check
# and a total, and exits non zero on any failure. It cleans up after itself.
set -uo pipefail
BIN=${1:-${USBBRIDGE_BIN:-$(command -v usbbridge || echo ./dist/usbbridge)}}
ROOT=/var/lib/usbbridge-po
PORTS=(3261 3262 3263)
NAMES=(a b c)
pass=0; fail=0
ok()  { echo "PASS  $1"; pass=$((pass+1)); }
bad() { echo "FAIL  $1${2:+: $2}"; fail=$((fail+1)); }
# check NAME CONDITION...: CONDITION is a command; its exit status decides.
check() { local n=$1; shift; if "$@"; then ok "$n"; else bad "$n"; fi; }
ub() { local i=$1; shift; sudo "$BIN" --dir "$ROOT/${NAMES[$i]}" "$@"; }
st() { sudo curl -s --unix-socket "$ROOT/${NAMES[$1]}/ctl.sock" http://x/status; }
jq_() { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
unit() { echo "ubpo-${NAMES[$1]}"; }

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
# Log of the running instance only (earlier runs used the same unit name).
log_of() {
  local inv
  inv=$(systemctl show -p InvocationID --value "$(unit "$1")")
  sudo journalctl _SYSTEMD_INVOCATION_ID="$inv" --no-pager -o cat
}

cleanup 2>/dev/null
sudo mkdir -p "$ROOT"
for i in 0 1 2; do start "$i" || { echo "could not start ${NAMES[$i]}"; exit 1; }; done

# 1. Default is on.
check "default paired only on" test "$(st 0 | jq_ 'd["paired_only"]')" = True
check "no pairing window at start" test "$(st 0 | jq_ 'd.get("pairing_until")')" = None

# 2. Pairing outside the window is refused in the handshake.
out=$(ub 2 pair 127.0.0.1:3261 AAAA-BBBB-CCCC 2>&1)
check "pair with no code active refused" grep -q "not accepting pairing" <<<"$out"

# 3. Pairing inside the window works, and closes the window.
code=$(code_of 0)
check "window open after pair-code" test "$(st 0 | jq_ 'd.get("pairing_until") is not None')" = True
out=$(ub 1 pair 127.0.0.1:3261 "$code" 2>&1)
check "b pairs inside the window" grep -q "Paired with a" <<<"$out"
check "window closed after pairing" test "$(st 0 | jq_ 'd.get("pairing_until")')" = None
out=$(ub 2 pair 127.0.0.1:3261 "$code" 2>&1)
check "used code: c refused in the handshake" grep -q "not accepting pairing" <<<"$out"

# 4. Unpaired (then forgotten) key: refused in the handshake with a clear message.
code=$(code_of 0)
ub 2 pair 127.0.0.1:3261 "$code" >/dev/null 2>&1
ub 0 unpair c >/dev/null
out=$(ub 2 remote a 2>&1)
check "unpaired key refused with a clear message" grep -q "does not accept this node's key" <<<"$out"

# 5. Paired node b lists and attaches a real USB device (g_serial on dummy_hcd).
sudo modprobe dummy_hcd && sudo modprobe g_serial
sleep 2
busid=""
for d in /sys/bus/usb/devices/*; do
  [ -f "$d/idVendor" ] || continue
  if [ "$(cat "$d/idVendor"):$(cat "$d/idProduct")" = "0525:a4a7" ]; then busid=$(basename "$d"); fi
done
check "gadget serial device present" test -n "$busid"
ub 0 share "$busid" >/dev/null 2>&1
check "b lists a's device" grep -q "0525:a4a7" <<<"$(ub 1 remote a 2>&1)"
before=$(ls /dev/ttyACM* 2>/dev/null | sort)
ub 1 attach a "$busid" >/dev/null 2>&1
tty=""
for _ in $(seq 1 40); do
  after=$(ls /dev/ttyACM* 2>/dev/null | sort)
  tty=$(comm -13 <(echo "$before") <(echo "$after") | head -1)
  [ -n "$tty" ] && break
  sleep 0.5
done
check "attached over the paired only listener ($tty)" test -n "$tty"
if [ -n "$tty" ] && [ -e /dev/ttyGS0 ]; then
  sleep 1
  sudo stty -F "$tty" raw -echo 115200
  sudo stty -F /dev/ttyGS0 raw -echo 115200
  msg="paired-only-$RANDOM-$RANDOM"
  sudo timeout 5 head -c ${#msg} /dev/ttyGS0 >/tmp/ubpo-rx 2>/dev/null &
  rx=$!
  sleep 0.5
  printf '%s' "$msg" | sudo tee "$tty" >/dev/null
  wait $rx
  check "data through the attached serial device" test "$(cat /tmp/ubpo-rx 2>/dev/null)" = "$msg"
  rm -f /tmp/ubpo-rx
else
  bad "data through the attached serial device" "no tty"
fi
ub 1 detach a "$busid" >/dev/null 2>&1

# 6. Reverse connect into a paired only node: a connects out to c.
code=$(code_of 2)
out=$(ub 0 pair 127.0.0.1:3263 "$code" --reverse 2>&1)
check "a pairs to c with --reverse" grep -q "Paired with c" <<<"$out"
sleep 2
check "c sees a's device through reverse connect" grep -q "0525:a4a7" <<<"$(ub 2 remote a 2>&1)"

# 7. Foreign TLS clients: refused in the handshake, then dropped before TLS.
tmp=$(mktemp -d)
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj /CN=x -days 1 \
  -keyout "$tmp/k" -out "$tmp/c" 2>/dev/null
# sleep keeps stdin open briefly so s_client reads the alert sent after the handshake.
probe() { sleep 1 | timeout 5 openssl s_client -connect 127.0.0.1:3262 -tls1_3 -cert "$tmp/c" -key "$tmp/k" -alpn usb-bridge/1 2>&1; }
first=$(probe)
check "foreign key gets a bad certificate alert" grep -qi "bad certificate" <<<"$first"
for _ in $(seq 1 6); do probe >/dev/null; done
later=$(probe)
check "after a burst the address is dropped before TLS (no server certificate)" bash -c '! grep -q "BEGIN CERTIFICATE\|Server certificate" <<<"$1"' _ "$later"
check "b reports a blocked address" test "$(st 1 | jq_ 'd["blocked"]')" -ge 1
# Flood: 300 more attempts must not flood the log.
for _ in $(seq 1 300); do timeout 2 bash -c "exec 3<>/dev/tcp/127.0.0.1/3262" 2>/dev/null; done
sleep 11
lines=$(log_of 1 | grep -c "refused connections from unpaired keys")
check "log stays quiet under a flood ($lines summary lines)" test "$lines" -le 2
check "flood counted (dropped before TLS)" test "$(st 1 | jq_ 'd["dropped"]')" -ge 250
rm -rf "$tmp"

# 8. Paired only off: the stranger gets through TLS and is refused by the reply.
ub 0 paired-only off >/dev/null
check "setting off shows in status" test "$(st 0 | jq_ 'd["paired_only"]')" = False
# c is paired to a only in the reverse direction (a paired with c's code), so
# a knows c; use b's view instead: make b forget a, then b is unknown to a.
ub 0 unpair b >/dev/null
out=$(ub 1 remote a 2>&1)
check "paired only off: unpaired node refused after TLS" grep -q "not paired with a" <<<"$out"
ub 0 paired-only on >/dev/null
out=$(ub 1 remote a 2>&1)
check "back on: refused in the handshake" grep -q "does not accept this node's key" <<<"$out"
ub 0 paired-only off >/dev/null
sudo systemctl stop "$(unit 0)"
start 0
check "setting saved across a restart (off)" test "$(st 0 | jq_ 'd["paired_only"]')" = False
ub 0 paired-only on >/dev/null

# 9. Web page in Home Assistant ingress mode is unaffected.
sudo systemctl stop "$(unit 0)"
start 0 --web 127.0.0.1:8261 --web-allow 172.30.32.2
sleep 1
ov=$(curl -s -X POST -H 'X-Requested-With: usbbridge' -H 'Content-Type: application/json' -d '[]' http://127.0.0.1:8261/api/GetOverview)
check "ingress web page answers with the setting" grep -q '"pairedOnly":true' <<<"$ov"
pc=$(curl -s -X POST -H 'X-Requested-With: usbbridge' -H 'Content-Type: application/json' -d '[]' http://127.0.0.1:8261/api/PairCode)
check "ingress web page issues a pairing code" grep -q '"code"' <<<"$pc"
check "web pairing code opens the window" test "$(st 0 | jq_ 'd.get("pairing_until") is not None')" = True

echo
echo "paired only live: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
