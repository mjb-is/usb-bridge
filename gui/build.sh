#!/bin/bash
# Build the desktop GUI without the Wails CLI (plain go build with Wails'
# build tags). Linux needs GTK 3 and WebKitGTK 4.1 development packages;
# Windows builds cross-compile with no C toolchain.
#   gui/build.sh [linux|windows|all] [VERSION]
set -euo pipefail
cd "$(dirname "$0")"
target=${1:-all}; version=${2:-dev}
mkdir -p ../dist
ld="-s -w -X main.version=$version"
if [ "$target" = linux ] || [ "$target" = all ]; then
  CGO_ENABLED=1 go build -trimpath -tags desktop,production,webkit2_41 -ldflags "$ld" -o ../dist/usbbridge-gui .
  echo "built ../dist/usbbridge-gui"
fi
if [ "$target" = windows ] || [ "$target" = all ]; then
  # The resource file (icon, manifest asking for Administrator) is generated
  # by go-winres from winres/; rsrc_windows_amd64.syso is picked up by go build.
  if [ -d winres ]; then go run github.com/tc-hib/go-winres@v0.3.3 make --product-version="$version" --file-version="$version" >/dev/null; fi
  CGO_ENABLED=0 GOOS=windows GOARCH=amd64 go build -trimpath -tags desktop,production -ldflags "$ld -H windowsgui" -o ../dist/usbbridge-gui.exe .
  echo "built ../dist/usbbridge-gui.exe"
fi
