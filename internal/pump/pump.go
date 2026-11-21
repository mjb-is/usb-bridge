// Package pump copies a byte stream both ways between two connections and
// hands back simple traffic counters.
package pump

import (
	"io"
	"net"
	"sync"
	"sync/atomic"
)

// Stats counts bytes moved in each direction.
type Stats struct {
	AtoB atomic.Int64
	BtoA atomic.Int64
}

// Run copies a<->b until either side ends, then closes both. It returns the
// first error that is not a normal end of stream.
func Run(a, b net.Conn, st *Stats) error {
	if st == nil {
		st = &Stats{}
	}
	var once sync.Once
	var firstErr error
	closeBoth := func(err error) {
		once.Do(func() {
			firstErr = err
			a.Close()
			b.Close()
		})
	}
	var wg sync.WaitGroup
	wg.Add(2)
	cp := func(dst, src net.Conn, ctr *atomic.Int64) {
		defer wg.Done()
		_, err := io.Copy(counter{dst, ctr}, src)
		if err == nil {
			err = io.EOF
		}
		// USB/IP has no half-close semantics: once one direction ends the
		// session is over, so tear everything down.
		closeBoth(err)
	}
	go cp(b, a, &st.AtoB)
	go cp(a, b, &st.BtoA)
	wg.Wait()
	if firstErr == io.EOF {
		return nil
	}
	return firstErr
}

type counter struct {
	w io.Writer
	n *atomic.Int64
}

func (c counter) Write(p []byte) (int, error) {
	n, err := c.w.Write(p)
	c.n.Add(int64(n))
	return n, err
}
