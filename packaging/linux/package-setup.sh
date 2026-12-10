#!/bin/sh
# Setup steps shared by the .deb, .rpm and Arch packages, called from their
# install scripts:  package-setup.sh install | upgrade | remove
# Never fails the package operation: problems are reported as warnings.
action=${1:-install}
unit=usb-bridge.service
systemd_up() { [ -d /run/systemd/system ]; }

warn() { echo "usb-bridge: $*" >&2; }

modules() {
  missing=""
  for m in usbip-host vhci-hcd; do
    modprobe "$m" 2>/dev/null || missing="$missing $m"
  done
  [ -z "$missing" ] && return 0
  if command -v systemd-detect-virt >/dev/null 2>&1 && systemd-detect-virt -q -c; then
    warn "kernel module(s)${missing} not loaded: this is a container, so the host must load them."
    return 0
  fi
  warn "kernel module(s)${missing} not available on this kernel."
  if [ -r /etc/os-release ]; then
    . /etc/os-release
    case " ${ID:-} ${ID_LIKE:-} " in
    *" fedora "*|*" rhel "*) warn "install them with: sudo dnf install kernel-modules-extra (then reboot if the kernel was updated)" ;;
    *" ubuntu "*) warn "install them with: sudo apt install linux-modules-extra-\$(uname -r)" ;;
    *" debian "*) warn "the -cloud kernels have no USB/IP drivers: use the standard kernel (linux-image-amd64 or -arm64)" ;;
    esac
  fi
  warn "the service still runs; sharing or attaching needs the modules."
}

case "$action" in
install|upgrade)
  if command -v systemd-sysusers >/dev/null 2>&1; then
    systemd-sysusers usb-bridge.conf >/dev/null 2>&1 || groupadd -f -r usb-bridge 2>/dev/null
  else
    groupadd -f -r usb-bridge 2>/dev/null
  fi
  modules
  if systemd_up; then
    systemctl daemon-reload >/dev/null 2>&1
    if [ "$action" = install ]; then
      systemctl enable --now "$unit" >/dev/null 2>&1 || warn "could not start $unit (see: journalctl -u usb-bridge)"
    else
      systemctl try-restart "$unit" >/dev/null 2>&1
    fi
  fi
  if [ "$action" = install ]; then
    cat <<'EOF'
usb-bridge is installed and its service is running. Next:
  sudo usbbridge status                show this machine
  sudo usermod -aG usb-bridge $USER    use usbbridge without sudo (log in again)
  firewall: allow TCP 3241 in on a machine that shares devices
Web page for a machine with no screen: set USBBRIDGE_OPTS in
/etc/default/usb-bridge (see the comments there), then
  sudo systemctl restart usb-bridge
EOF
  fi
  ;;
remove)
  if systemd_up; then
    systemctl disable --now "$unit" >/dev/null 2>&1
  fi
  # The daemon removes its host routes when it stops; this catches any a
  # crash left (only routes it recorded and marked as its own).
  [ -x /usr/bin/usbbridge ] && /usr/bin/usbbridge rto-cleanup >/dev/null 2>&1 || true
  ;;
*)
  warn "unknown action $action"
  ;;
esac
exit 0
