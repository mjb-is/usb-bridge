#!/bin/bash
# Build Linux packages (.deb, .rpm, Arch .pkg.tar.zst) for amd64 and arm64
# into dist/packages, with nfpm (https://nfpm.goreleaser.com).
#   scripts/packages.sh VERSION [ARCH...]      (default ARCH: amd64 arm64)
# NFPM may name the nfpm binary (default: nfpm on PATH). VERSION is semver,
# for example 0.2.0 or 0.2.0-rc.1.
set -euo pipefail
version=${1:?version, e.g. 0.2.0}
shift
arches=("$@")
[ ${#arches[@]} -eq 0 ] && arches=(amd64 arm64)
nfpm=${NFPM:-nfpm}
cd "$(dirname "$0")/.."
out=dist/packages
mkdir -p "$out"
for arch in "${arches[@]}"; do
  rm -rf "$out/stage"
  mkdir -p "$out/stage"
  CGO_ENABLED=0 GOOS=linux GOARCH=$arch go build -trimpath \
    -ldflags "-s -w -X main.version=$version" -o "$out/stage/usbbridge" ./cmd/usbbridge
  for fmt in deb rpm archlinux; do
    VERSION=$version ARCH=$arch "$nfpm" package \
      --config packaging/linux/nfpm.yaml --packager "$fmt" --target "$out/"
  done
done
rm -rf "$out/stage"
(cd "$out" && sha256sum -- *.deb *.rpm *.pkg.tar.zst > SHA256SUMS)
ls -l "$out"
