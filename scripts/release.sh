#!/bin/bash
# Build release archives for every supported target into dist/.
#   scripts/release.sh VERSION
set -euo pipefail
version=${1:?version, e.g. 0.1.0}
cd "$(dirname "$0")/.."
rm -rf dist
mkdir -p dist
ld="-s -w -X main.version=$version"
for target in linux/amd64 linux/arm64 windows/amd64; do
  os=${target%/*}; arch=${target#*/}
  name=usbbridge-$version-$os-$arch
  mkdir -p "dist/$name"
  exe=usbbridge; [ "$os" = windows ] && exe=usbbridge.exe
  CGO_ENABLED=0 GOOS=$os GOARCH=$arch go build -trimpath -ldflags "$ld" -o "dist/$name/$exe" ./cmd/usbbridge
  cp README.md "dist/$name/"
  if [ "$os" = linux ]; then
    cp packaging/linux/usb-bridge.service packaging/linux/install.sh "dist/$name/"
    chmod 0755 "dist/$name/install.sh" "dist/$name/usbbridge"
    tar -C dist -czf "dist/$name.tar.gz" "$name"
  else
    (cd dist && zip -qr "$name.zip" "$name")
  fi
  rm -rf "dist/$name"
done
(cd dist && sha256sum ./* > SHA256SUMS)
ls -l dist
