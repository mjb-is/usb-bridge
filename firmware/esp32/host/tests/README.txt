go_vectors.txt holds bytes and strings produced by the Go node's own
packages (pairing, wire, usbip), so the C tests compare against the real
implementation rather than against this firmware's reading of it.

To regenerate: copy ../tools/govectors.go.txt to cmd/ubvec/main.go in a
scratch copy of the repository (it imports internal packages, so it must
live inside the module), run `go run ./cmd/ubvec > go_vectors.txt`, and do
not commit the Go file.
