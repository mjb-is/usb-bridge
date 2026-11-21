#!/bin/bash
# Screenshots of the real TUI in an xterm under Xvfb. Steps as in
# gui-shot.sh: "k:KEYS" sends keys (xdotool key names, space separated),
# "w:N" waits. A screenshot follows each k: step.
#   tui-shot.sh OUTDIR [step ...]
set -u
out=${1:?outdir}; shift
rm -rf "$out"; mkdir -p "$out"
command -v xterm >/dev/null || sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq xterm >/dev/null 2>&1
pkill -f '[X]vfb :98' 2>/dev/null
Xvfb :98 -screen 0 1100x620x24 >/dev/null 2>&1 &
sleep 1
export DISPLAY=:98
xterm -geometry 128x34+0+0 -fa 'DejaVu Sans Mono' -fs 11 -bg '#0f172a' -fg '#e2e8f0' \
  -e "sudo $HOME/usbbridge-test/usbbridge --dir /var/lib/usbbridge-test tui" &
sleep 3
import -window root "$out/0.png"
n=1
for s in "$@"; do
  case "$s" in
  w:*) sleep "${s#w:}"; continue ;;
  k:*) xdotool key --delay 150 ${s#k:}; sleep 2 ;;
  esac
  import -window root "$out/$n.png"
  n=$((n+1))
done
xdotool key q
sleep 1
pkill -f '[X]vfb :98' 2>/dev/null
ls "$out"
