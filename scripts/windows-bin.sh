#!/bin/bash
# Cross build the Windows binaries the installer needs into dist/windows:
# usbbridge.exe (service and command line) and usbbridge-gui.exe (desktop app).
#   scripts/windows-bin.sh VERSION
set -euo pipefail
version=${1:?version, e.g. 0.2.0}
cd "$(dirname "$0")/.."
mkdir -p dist/windows
CGO_ENABLED=0 GOOS=windows GOARCH=amd64 go build -trimpath -ldflags "-s -w -X main.version=$version" \
  -o dist/windows/usbbridge.exe ./cmd/usbbridge
bash gui/build.sh windows "$version" >/dev/null
mv dist/usbbridge-gui.exe dist/windows/usbbridge-gui.exe
ls -l dist/windows
