#!/bin/bash
# Local CI: the same checks as .github/workflows/ci.yml. Run from the repo root.
set -euo pipefail
unformatted=$(gofmt -l .)
if [ -n "$unformatted" ]; then echo "gofmt needed:"; echo "$unformatted"; exit 1; fi
go vet ./...
GOOS=windows go vet ./...
GOOS=windows GOARCH=arm64 go vet ./...
go test -race -count=1 ./... | grep -v 'no test files'
GOOS=linux GOARCH=arm64 go build -o /dev/null ./cmd/usbbridge
GOOS=windows GOARCH=amd64 go build -o /dev/null ./cmd/usbbridge
GOOS=windows GOARCH=arm64 go build -o /dev/null ./cmd/usbbridge
echo LOCAL-CI-PASS
