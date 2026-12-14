#!/bin/bash
# Cross build the Windows binaries the installer needs into dist/windows-ARCH:
# usbbridge.exe (service and command line), usbbridge-gui.exe (desktop app) and
# usbbridge-tray.exe (tray icon).
#   scripts/windows-bin.sh VERSION [amd64|arm64]
set -euo pipefail
version=${1:?version, e.g. 0.2.0}
arch=${2:-amd64}
case "$arch" in amd64|arm64) ;; *) echo "arch must be amd64 or arm64" >&2; exit 2 ;; esac
cd "$(dirname "$0")/.."
out=dist/windows-$arch
mkdir -p "$out"
CGO_ENABLED=0 GOOS=windows GOARCH=$arch go build -trimpath -ldflags "-s -w -X main.version=$version" \
  -o "$out/usbbridge.exe" ./cmd/usbbridge
GUI_ARCH=$arch bash gui/build.sh windows "$version" >/dev/null
mv dist/usbbridge-gui.exe "$out/usbbridge-gui.exe"
bash tray/build.sh windows "$version" >/dev/null
mv "dist/usbbridge-tray-windows-$arch.exe" "$out/usbbridge-tray.exe"
rm -f dist/usbbridge-tray-windows-*.exe
ls -l "$out"
