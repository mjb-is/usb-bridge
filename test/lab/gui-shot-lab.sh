#!/bin/bash
# Like gui-shot.sh but against the lab test node (root-only socket), so the
# GUI runs as root. For screenshots of a node with peers and sessions.
#   gui-shot-lab.sh OUTDIR [x,y | w:N ...]
set -u
out=${1:?outdir}; shift
rm -rf "$out"; mkdir -p "$out"
pkill -f '[X]vfb :99' 2>/dev/null
Xvfb :99 -screen 0 1280x800x24 >/dev/null 2>&1 &
sleep 1
sudo -b env DISPLAY=:99 XDG_RUNTIME_DIR=/tmp/ub-xdg-root WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS=1 \
  dbus-launch "$HOME/src/dist/usbbridge-gui" --dir /var/lib/usbbridge-test >"$out/gui.log" 2>&1
sleep 8
export DISPLAY=:99
import -window root "$out/0.png"
n=1
for s in "$@"; do
  case "$s" in
  w:*) sleep "${s#w:}"; continue ;;
  *) xdotool mousemove "${s%,*}" "${s#*,}" click 1; sleep 2.5 ;;
  esac
  import -window root "$out/$n.png"
  n=$((n+1))
done
sudo pkill -f '[u]sbbridge-gui' 2>/dev/null
pkill -f '[X]vfb :99' 2>/dev/null
ls "$out"
