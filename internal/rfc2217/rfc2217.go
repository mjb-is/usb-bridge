// Package rfc2217 serves a serial port over a byte stream with the Telnet
// COM port control option (RFC 2217), the server side of what pyserial's
// rfc2217:// URL speaks. It behaves like the ESP32 firmware's serial bridge:
// 0xFF in data is doubled both ways, BINARY, SGA and COM-PORT-OPTION are
// accepted and every other option is refused once, and the modem state goes
// to the client once it agrees COM-PORT-OPTION and on every change.
package rfc2217

import (
	"errors"
	"io"
	"sync"
	"time"

	"github.com/mjb-is/usb-bridge/internal/serialport"
)

// Telnet bytes.
const (
	iac  = 255
	dont = 254
	do   = 253
	wont = 252
	will = 251
	sb   = 250
	se   = 240

	optBinary  = 0
	optSGA     = 3
	optComPort = 44
)

// COM-PORT-OPTION commands, client to server. The server answers with the
// same number plus 100.
const (
	cSignature    = 0
	cBaud         = 1
	cDataSize     = 2
	cParity       = 3
	cStopSize     = 4
	cControl      = 5
	cLineState    = 6
	cModemState   = 7
	cSuspend      = 8
	cResume       = 9
	cLineMask     = 10
	cModemMask    = 11
	cPurge        = 12
	replyOffset   = 100
	maxSB         = 512
	modemPoll     = 100 * time.Millisecond
	signatureText = "usb-bridge"
)

type server struct {
	port  serialport.Port
	rw    io.ReadWriter
	abort func()

	wmu sync.Mutex // writes to the stream

	mu         sync.Mutex
	cond       *sync.Cond // signalled when suspended or closed changes
	line       serialport.Line
	dtr, rts   bool
	brk        bool
	modemMask  uint8
	lastModem  uint8
	comActive  bool
	suspended  bool
	closed     bool
	we, they   map[byte]bool
	refusedOpt map[byte]bool
}

func supported(opt byte) bool { return opt == optBinary || opt == optSGA || opt == optComPort }

// Serve carries the stream rw to and from port until either side ends, then
// calls abort (which must unblock reads and writes on rw) and closes port.
// The error is the one that ended it first (io.EOF for a normal close).
func Serve(rw io.ReadWriter, port serialport.Port, abort func()) error {
	s := &server{
		port: port, rw: rw, abort: abort,
		line: serialport.DefaultLine, dtr: true, rts: true, modemMask: 0xff,
		we: map[byte]bool{}, they: map[byte]bool{}, refusedOpt: map[byte]bool{},
	}
	s.cond = sync.NewCond(&s.mu)
	var once sync.Once
	var first error
	end := func(err error) {
		once.Do(func() {
			first = err
			s.mu.Lock()
			s.closed = true
			s.cond.Broadcast()
			s.mu.Unlock()
			if abort != nil {
				abort()
			}
			port.Close()
		})
	}
	var wg sync.WaitGroup
	wg.Add(3)
	go func() { defer wg.Done(); end(s.portToStream()) }()
	go func() { defer wg.Done(); end(s.streamToPort()) }()
	go func() { defer wg.Done(); end(s.pollModem()) }()
	wg.Wait()
	return first
}

func (s *server) write(b []byte) error {
	s.wmu.Lock()
	defer s.wmu.Unlock()
	_, err := s.rw.Write(b)
	return err
}

// escape doubles every 0xFF.
func escape(dst, src []byte) []byte {
	for _, c := range src {
		dst = append(dst, c)
		if c == iac {
			dst = append(dst, iac)
		}
	}
	return dst
}

func (s *server) portToStream() error {
	buf := make([]byte, 4096)
	var out []byte
	for {
		n, err := s.port.Read(buf)
		if n > 0 {
			s.mu.Lock()
			for s.suspended && !s.closed {
				s.cond.Wait() // the client asked for a pause
			}
			closed := s.closed
			s.mu.Unlock()
			if closed {
				return io.EOF
			}
			out = escape(out[:0], buf[:n])
			if werr := s.write(out); werr != nil {
				return werr
			}
		}
		if err != nil {
			return err
		}
	}
}

func (s *server) sendOpt(verb, opt byte) error { return s.write([]byte{iac, verb, opt}) }

// reply sends a COM-PORT-OPTION subnegotiation answering command cmd.
func (s *server) reply(cmd byte, data ...byte) error {
	b := []byte{iac, sb, optComPort, cmd + replyOffset}
	b = escape(b, data)
	b = append(b, iac, se)
	return s.write(b)
}

func (s *server) streamToPort() error {
	const (
		stData = iota
		stIAC
		stVerb
		stSB
		stSBIAC
	)
	st := stData
	var verb byte
	var sbBuf []byte
	buf := make([]byte, 4096)
	var data []byte
	flush := func() error {
		if len(data) == 0 {
			return nil
		}
		_, err := s.port.Write(data)
		data = data[:0]
		return err
	}
	for {
		n, err := s.rw.Read(buf)
		for _, c := range buf[:n] {
			switch st {
			case stData:
				if c == iac {
					st = stIAC
				} else {
					data = append(data, c)
				}
			case stIAC:
				switch c {
				case iac:
					data = append(data, iac)
					st = stData
				case will, wont, do, dont:
					verb, st = c, stVerb
				case sb:
					sbBuf, st = sbBuf[:0], stSB
				default:
					st = stData // NOP, GA and the rest need no answer
				}
			case stVerb:
				st = stData
				if ferr := flush(); ferr != nil {
					return ferr
				}
				if oerr := s.option(verb, c); oerr != nil {
					return oerr
				}
			case stSB:
				if c == iac {
					st = stSBIAC
				} else if len(sbBuf) < maxSB {
					sbBuf = append(sbBuf, c)
				}
			case stSBIAC:
				switch c {
				case se:
					st = stData
					if ferr := flush(); ferr != nil {
						return ferr
					}
					if serr := s.subneg(sbBuf); serr != nil {
						return serr
					}
				case iac:
					if len(sbBuf) < maxSB {
						sbBuf = append(sbBuf, iac)
					}
					st = stSB
				default:
					st = stSB
				}
			}
		}
		if ferr := flush(); ferr != nil {
			return ferr
		}
		if err != nil {
			return err
		}
	}
}

// option answers WILL, WONT, DO and DONT. State is tracked so that a repeated
// request is never answered twice, which keeps two negotiating ends from
// looping.
func (s *server) option(verb, opt byte) error {
	switch verb {
	case will:
		if !supported(opt) {
			return s.refuse(dont, opt)
		}
		if s.they[opt] {
			return nil
		}
		s.they[opt] = true
		if err := s.sendOpt(do, opt); err != nil {
			return err
		}
		if opt == optComPort {
			return s.comAgreed()
		}
	case do:
		if !supported(opt) {
			return s.refuse(wont, opt)
		}
		if s.we[opt] {
			return nil
		}
		s.we[opt] = true
		if err := s.sendOpt(will, opt); err != nil {
			return err
		}
		if opt == optComPort {
			return s.comAgreed()
		}
	case wont:
		if s.they[opt] {
			delete(s.they, opt)
			return s.sendOpt(dont, opt)
		}
	case dont:
		if s.we[opt] {
			delete(s.we, opt)
			return s.sendOpt(wont, opt)
		}
	}
	return nil
}

func (s *server) refuse(verb, opt byte) error {
	if s.refusedOpt[opt] {
		return nil
	}
	s.refusedOpt[opt] = true
	return s.sendOpt(verb, opt)
}

// comAgreed runs when the client has agreed COM-PORT-OPTION: it learns the
// modem state now and on every change.
func (s *server) comAgreed() error {
	s.mu.Lock()
	already := s.comActive
	s.comActive = true
	s.mu.Unlock()
	if already {
		return nil
	}
	st, err := s.port.Modem()
	if err != nil {
		return nil // an adapter without modem lines: nothing to report
	}
	s.mu.Lock()
	s.lastModem = st
	s.mu.Unlock()
	return s.reply(cModemState, st) // the line states, no deltas
}

func (s *server) pollModem() error {
	t := time.NewTicker(modemPoll)
	defer t.Stop()
	for range t.C {
		s.mu.Lock()
		if s.closed {
			s.mu.Unlock()
			return io.EOF
		}
		active, prev, mask := s.comActive, s.lastModem, s.modemMask
		s.mu.Unlock()
		if !active {
			continue
		}
		cur, err := s.port.Modem()
		if err != nil {
			continue
		}
		if cur == prev {
			continue
		}
		rep := report(prev, cur)
		s.mu.Lock()
		s.lastModem = cur
		s.mu.Unlock()
		if (rep&0x0f&mask)|((prev^cur)&0xf0&mask) == 0 {
			continue // changes the client did not ask about
		}
		if err := s.reply(cModemState, rep); err != nil {
			return err
		}
	}
	return nil
}

// report builds a MODEMSTATE byte: the line states and the delta bits.
func report(prev, cur uint8) uint8 {
	rep := cur & 0xf0
	ch := prev ^ cur
	if ch&serialport.ModemCTS != 0 {
		rep |= 0x01
	}
	if ch&serialport.ModemDSR != 0 {
		rep |= 0x02
	}
	if prev&serialport.ModemRI != 0 && cur&serialport.ModemRI == 0 {
		rep |= 0x04 // trailing edge of the ring indicator
	}
	if ch&serialport.ModemDCD != 0 {
		rep |= 0x08
	}
	return rep
}

var errBadSB = errors.New("malformed COM-PORT-OPTION subnegotiation")

// subneg handles one subnegotiation (the bytes between IAC SB and IAC SE).
func (s *server) subneg(p []byte) error {
	if len(p) < 2 || p[0] != optComPort {
		return nil // another option: ignore
	}
	cmd, arg := p[1], p[2:]
	switch cmd {
	case cSignature:
		if len(arg) == 0 {
			return s.reply(cSignature, []byte(signatureText)...)
		}
		return nil // the client's own signature: nothing to do
	case cBaud:
		if len(arg) != 4 {
			return errBadSB
		}
		v := uint32(arg[0])<<24 | uint32(arg[1])<<16 | uint32(arg[2])<<8 | uint32(arg[3])
		l := s.current()
		if v != 0 {
			l.Baud = v
			s.apply(l)
		}
		l = s.current()
		return s.reply(cBaud, byte(l.Baud>>24), byte(l.Baud>>16), byte(l.Baud>>8), byte(l.Baud))
	case cDataSize:
		if len(arg) != 1 {
			return errBadSB
		}
		l := s.current()
		if arg[0] != 0 {
			l.DataBits = arg[0]
			s.apply(l)
		}
		return s.reply(cDataSize, s.current().DataBits)
	case cParity:
		if len(arg) != 1 {
			return errBadSB
		}
		l := s.current()
		if arg[0] != 0 {
			l.Parity = serialport.Parity(arg[0])
			s.apply(l)
		}
		return s.reply(cParity, byte(s.current().Parity))
	case cStopSize:
		if len(arg) != 1 {
			return errBadSB
		}
		l := s.current()
		if arg[0] != 0 {
			l.StopBits = arg[0]
			s.apply(l)
		}
		return s.reply(cStopSize, s.current().StopBits)
	case cControl:
		if len(arg) != 1 {
			return errBadSB
		}
		return s.control(arg[0])
	case cModemState:
		// A poll: answer with the state now, no deltas.
		st, err := s.port.Modem()
		if err != nil {
			st = 0
		}
		s.mu.Lock()
		s.lastModem = st
		s.mu.Unlock()
		return s.reply(cModemState, st)
	case cLineState:
		return nil
	case cSuspend:
		s.mu.Lock()
		s.suspended = true
		s.mu.Unlock()
		return nil // no answer, as the RFC says
	case cResume:
		s.mu.Lock()
		s.suspended = false
		s.cond.Broadcast()
		s.mu.Unlock()
		return nil
	case cLineMask:
		if len(arg) != 1 {
			return errBadSB
		}
		return s.reply(cLineMask, arg[0])
	case cModemMask:
		if len(arg) != 1 {
			return errBadSB
		}
		s.mu.Lock()
		s.modemMask = arg[0]
		s.mu.Unlock()
		return s.reply(cModemMask, arg[0])
	case cPurge:
		if len(arg) != 1 {
			return errBadSB
		}
		v := arg[0]
		if v >= 1 && v <= 3 {
			s.port.Purge(v&1 != 0, v&2 != 0)
		}
		return s.reply(cPurge, v)
	}
	return nil
}

func (s *server) current() serialport.Line {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.line
}

// apply tries new line settings. A refused change leaves the settings in
// force, which the caller reports back.
func (s *server) apply(l serialport.Line) {
	if err := s.port.SetLine(l); err != nil {
		return
	}
	s.mu.Lock()
	s.line = l
	s.mu.Unlock()
}

// control handles SET-CONTROL: flow control (always none), break, DTR, RTS.
func (s *server) control(v byte) error {
	s.mu.Lock()
	dtr, rts, brk := s.dtr, s.rts, s.brk
	s.mu.Unlock()
	switch v {
	case 0, 1, 2, 3, 17, 19: // outbound flow control: only "none"
		return s.reply(cControl, 1)
	case 13, 14, 15, 16, 18: // inbound flow control: only "none"
		return s.reply(cControl, 14)
	case 4:
		return s.reply(cControl, boolVal(brk, 5, 6))
	case 5, 6:
		if err := s.port.SetBreak(v == 5); err == nil {
			s.mu.Lock()
			s.brk = v == 5
			s.mu.Unlock()
		}
		s.mu.Lock()
		brk = s.brk
		s.mu.Unlock()
		return s.reply(cControl, boolVal(brk, 5, 6))
	case 7:
		return s.reply(cControl, boolVal(dtr, 8, 9))
	case 8, 9:
		if err := s.port.SetDTR(v == 8); err == nil {
			s.mu.Lock()
			s.dtr = v == 8
			s.mu.Unlock()
		}
		s.mu.Lock()
		dtr = s.dtr
		s.mu.Unlock()
		return s.reply(cControl, boolVal(dtr, 8, 9))
	case 10:
		return s.reply(cControl, boolVal(rts, 11, 12))
	case 11, 12:
		if err := s.port.SetRTS(v == 11); err == nil {
			s.mu.Lock()
			s.rts = v == 11
			s.mu.Unlock()
		}
		s.mu.Lock()
		rts = s.rts
		s.mu.Unlock()
		return s.reply(cControl, boolVal(rts, 11, 12))
	}
	return nil
}

func boolVal(b bool, yes, no byte) byte {
	if b {
		return yes
	}
	return no
}
