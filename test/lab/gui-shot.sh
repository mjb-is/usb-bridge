#!/bin/bash
# Run the Linux GUI headless (Xvfb) as the desktop user via the usb-bridge
# group, against the installed service, and take screenshots. Steps run in
# order, with a screenshot after each:
#   x,y      click at x,y
#   t:TEXT   type TEXT
#   k:KEY    press KEY (xdotool names, e.g. Return, Tab)
#   w:N      wait N seconds (no screenshot)
#   gui-shot.sh OUTDIR [step ...]
set -u
out=${1:?outdir}; shift
rm -rf "$out"; mkdir -p "$out"
pkill -f '[X]vfb :99' 2>/dev/null
Xvfb :99 -screen 0 1280x800x24 >/dev/null 2>&1 &
sleep 1
export DISPLAY=:99
sg usb-bridge -c "dbus-launch $HOME/src/dist/usbbridge-gui" >"$out/gui.log" 2>&1 &
sleep 7
import -window root "$out/0.png"
n=1
for s in "$@"; do
  case "$s" in
  t:*) xdotool type --delay 40 "${s#t:}"; sleep 0.5 ;;
  k:*) xdotool key "${s#k:}"; sleep 2 ;;
  w:*) sleep "${s#w:}"; continue ;;
  *) xdotool mousemove "${s%,*}" "${s#*,}" click 1; sleep 2.5 ;;
  esac
  import -window root "$out/$n.png"
  n=$((n+1))
done
pkill -f '[u]sbbridge-gui' 2>/dev/null
pkill -f '[X]vfb :99' 2>/dev/null
ls "$out"
