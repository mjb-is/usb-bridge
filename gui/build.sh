#!/bin/bash
# Build the desktop GUI without the Wails CLI (plain go build with Wails'
# build tags). Linux needs GTK 3 and WebKitGTK 4.1 development packages;
# Windows builds cross-compile with no C toolchain, for amd64 (default) or
# arm64 (GUI_ARCH=arm64; Wails drives WebView2 through plain Windows calls,
# so the same code builds for both).
# The Linux build uses cgo, so it builds for the machine it runs on: run it on
# an arm64 machine (CI uses ubuntu-24.04-arm) for the Linux arm64 app.
#   [GUI_ARCH=amd64|arm64] gui/build.sh [linux|windows|all] [VERSION]
set -euo pipefail
cd "$(dirname "$0")"
target=${1:-all}; version=${2:-dev}
garch=${GUI_ARCH:-amd64}
mkdir -p ../dist
ld="-s -w -X main.version=$version"
if [ "$target" = linux ] || [ "$target" = all ]; then
  CGO_ENABLED=1 go build -trimpath -tags desktop,production,webkit2_41 -ldflags "$ld" -o ../dist/usbbridge-gui .
  echo "built ../dist/usbbridge-gui"
fi
if [ "$target" = windows ] || [ "$target" = all ]; then
  # The resource file (icon, manifest asking for Administrator) is generated
  # by go-winres from winres/; rsrc_windows_<arch>.syso is picked up by go build.
  if [ -d winres ]; then go run github.com/tc-hib/go-winres@v0.3.3 make --arch amd64,arm64 --product-version="$version" --file-version="$version" >/dev/null; fi
  CGO_ENABLED=0 GOOS=windows GOARCH=$garch go build -trimpath -tags desktop,production -ldflags "$ld -H windowsgui" -o ../dist/usbbridge-gui.exe .
  echo "built ../dist/usbbridge-gui.exe ($garch)"
fi
