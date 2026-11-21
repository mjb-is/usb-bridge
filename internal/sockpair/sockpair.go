// Package sockpair makes a connected pair of loopback TCP sockets. One end is
// handed to the kernel USB/IP driver as a file descriptor, the other is pumped
// into the encrypted tunnel. The kernel drivers only accept stream sockets, and
// a loopback TCP pair is what the stock usbip tools give them too.
package sockpair

import (
	"errors"
	"net"
	"os"
	"time"
)

// Pair returns (kernelEnd, userEnd). The caller passes kernelEnd.Fd() to the
// driver and then closes kernelEnd; the kernel keeps its own reference.
func Pair() (*os.File, net.Conn, error) {
	ln, err := net.ListenTCP("tcp", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		return nil, nil, err
	}
	defer ln.Close()
	ln.SetDeadline(time.Now().Add(5 * time.Second))

	type res struct {
		c   *net.TCPConn
		err error
	}
	dialed := make(chan res, 1)
	go func() {
		c, err := net.DialTCP("tcp", nil, ln.Addr().(*net.TCPAddr))
		dialed <- res{c, err}
	}()
	for {
		acc, err := ln.AcceptTCP()
		if err != nil {
			if d := <-dialed; d.c != nil {
				d.c.Close()
			}
			return nil, nil, err
		}
		d := <-dialed
		if d.err != nil {
			acc.Close()
			return nil, nil, d.err
		}
		// Another local process could race us to the listener: only accept
		// the connection that our own dial made.
		if acc.RemoteAddr().String() != d.c.LocalAddr().String() {
			acc.Close()
			dialed <- d
			continue
		}
		f, err := acc.File() // dup of the fd, independent of acc
		acc.Close()
		if err != nil {
			d.c.Close()
			return nil, nil, err
		}
		if f == nil {
			d.c.Close()
			return nil, nil, errors.New("sockpair: no file")
		}
		return f, d.c, nil
	}
}
