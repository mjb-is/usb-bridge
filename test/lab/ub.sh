#!/bin/bash
# Lab helper: run a test node as a transient systemd unit, isolated from any
# real installation (own state dir, own unit name, binary in ~/usbbridge-test).
#   ub.sh install            build ~/src into ~/usbbridge-test/usbbridge
#   ub.sh start NAME [PORT]  start the daemon (default port 3241)
#   ub.sh stop               stop it
#   ub.sh log [N]            last N log lines
#   ub.sh wipe               stop and delete the test state
#   ub.sh <cli args...>      run the CLI against the test node
set -euo pipefail
BIN=$HOME/usbbridge-test/usbbridge
DIR=/var/lib/usbbridge-test
UNIT=usbbridge-test
case "${1:-}" in
install)
  mkdir -p "$HOME/usbbridge-test"
  (cd "$HOME/src" && go build -ldflags "-X main.version=lab-$(date +%H%M%S)" -o "$BIN" ./cmd/usbbridge)
  echo "built $BIN"
  ;;
start)
  name=${2:?name}; port=${3:-3241}
  sudo systemctl stop $UNIT 2>/dev/null || true
  sudo systemctl reset-failed $UNIT 2>/dev/null || true
  sudo systemd-run --quiet --unit=$UNIT --collect "$BIN" --dir $DIR daemon --name "$name" --listen ":$port"
  for _ in $(seq 1 50); do sudo test -S $DIR/ctl.sock && break; sleep 0.1; done
  sudo test -S $DIR/ctl.sock || { sudo journalctl -u $UNIT --no-pager -n 30; exit 1; }
  echo "started $name on :$port"
  ;;
stop) sudo systemctl stop $UNIT 2>/dev/null || true ;;
log) sudo journalctl -u $UNIT --no-pager -o cat -n "${2:-40}" ;;
wipe)
  sudo systemctl stop $UNIT 2>/dev/null || true
  sudo rm -rf $DIR
  ;;
*) sudo "$BIN" --dir $DIR "$@" ;;
esac
