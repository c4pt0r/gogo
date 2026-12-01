package main

// gogo monitor: non-interactive serial capture from the board.
//
//	gogo monitor [-port P] [-timeout seconds] [-until text] [-reset]
//
// Copies the board's console to stdout for -timeout seconds (default 10), or
// until a line containing -until has arrived. -reset first resets the chip
// (RTS pulse, as esptool's hard reset does on the USB-Serial/JTAG port), so
// the capture starts at boot. Without -reset, opening and closing the port
// never touches the chip: the modem lines (reset/boot strap on this port)
// are only changed by -reset. -port defaults like `gogo flash`. -t is the
// old name of -timeout, kept (unlisted, with a note on stderr) for one
// release.
//
// A capture that received nothing at all may be a silent USB link
// (usbreset.go): if the board's USB device then fails to answer a control
// request too (usbProbe), it is reset and the capture runs once more;
// -no-usb-reset turns that off.

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"time"
)

const monitorUsage = "usage: gogo monitor [flags]"

type monitorOpts struct {
	port  string
	dur   time.Duration
	until string
	reset bool
	oldT  bool // the deprecated -t was used
	// noUSBReset: -no-usb-reset
	noUSBReset bool
}

// secondsFlag is a positive number of seconds.
type secondsFlag struct{ d *time.Duration }

func (s secondsFlag) String() string {
	if s.d == nil {
		return ""
	}
	return s.d.String()
}
func (s secondsFlag) Set(v string) error {
	secs, err := strconv.ParseFloat(v, 64)
	if err != nil || !(secs > 0 && secs < 1e9) {
		return fmt.Errorf("want a positive number of seconds")
	}
	*s.d = time.Duration(secs * float64(time.Second))
	return nil
}

func parseMonitorArgs(args []string) (monitorOpts, error) {
	o := monitorOpts{dur: 10 * time.Second}
	fs := newFlags("monitor")
	fs.StringVar(&o.port, "port", "", "")
	fs.Var(secondsFlag{&o.dur}, "timeout", "")
	fs.Var(secondsFlag{&o.dur}, "t", "") // deprecated: -timeout
	fs.StringVar(&o.until, "until", "", "")
	fs.BoolVar(&o.reset, "reset", false, "")
	fs.BoolVar(&o.noUSBReset, "no-usb-reset", false, "")
	pos, err := parseFlags(fs, args, monitorUsage)
	if err != nil {
		return o, err
	}
	if len(pos) != 0 {
		return o, usageError("monitor", "no arguments expected", monitorUsage)
	}
	o.oldT = flagSet(fs, "t")
	return o, nil
}

// capture copies r to w until dur has passed, r ends, or (with until != "")
// a complete line containing until has been copied; nothing after that
// line is written.
func capture(r io.Reader, w io.Writer, dur time.Duration, until string) error {
	chunks := make(chan []byte)
	done := make(chan error, 1)
	stop := make(chan struct{}) // the reader ends at its next chunk once capture returned
	defer close(stop)
	go func() {
		for {
			buf := make([]byte, 4096)
			n, err := r.Read(buf)
			if n > 0 {
				select {
				case chunks <- buf[:n]:
				case <-stop:
					return
				}
			}
			if err != nil {
				if err == io.EOF {
					err = nil
				}
				done <- err
				return
			}
		}
	}()
	timer := time.NewTimer(dur)
	defer timer.Stop()
	var line []byte // the incomplete last line, for the until match
	for {
		select {
		case b := <-chunks:
			if until == "" {
				if _, err := w.Write(b); err != nil {
					return err
				}
				continue
			}
			for len(b) > 0 {
				i := bytes.IndexByte(b, '\n')
				part := b
				if i >= 0 {
					part = b[:i+1]
				}
				if _, err := w.Write(part); err != nil {
					return err
				}
				b = b[len(part):]
				line = append(line, part...)
				if i >= 0 {
					if bytes.Contains(line, []byte(until)) {
						return nil
					}
					line = line[:0]
				}
			}
		case err := <-done:
			return err
		case <-timer.C:
			return nil
		}
	}
}

func monitorCmd(args []string) error {
	o, err := parseMonitorArgs(args)
	if err != nil {
		return err
	}
	if o.oldT {
		fmt.Fprintln(os.Stderr, "gogo monitor: -t is deprecated, use -timeout")
	}
	if o.port == "" {
		if o.port, err = detectPort(filepath.Glob); err != nil {
			return err
		}
	}
	return monitorRun(o, defaultMonitorEnv())
}

// defaultMonitorEnv is the serial port, the chip reset and the terminal.
func defaultMonitorEnv() monitorEnv {
	return monitorEnv{
		open:   func(p string) (io.ReadWriteCloser, error) { return openSerial(p) },
		reset:  func(rw io.ReadWriteCloser) error { return resetChip(rw.(*os.File)) },
		out:    os.Stdout,
		errOut: os.Stderr,
		usb:    defaultUSBEnv(),
	}
}

// monitorEnv holds the side effects of gogo monitor, replaced in tests.
type monitorEnv struct {
	open        func(string) (io.ReadWriteCloser, error)
	reset       func(io.ReadWriteCloser) error
	out, errOut io.Writer
	usb         usbEnv
}

// monitorRun opens the port and captures; a capture that got nothing from
// a board whose USB device is silent (env.usb.probe) is run again after a
// USB reset.
func monitorRun(o monitorOpts, env monitorEnv) error {
	once := func() (int64, error) {
		f, err := env.open(o.port)
		if err != nil {
			return 0, err
		}
		defer f.Close()
		// On a retry after a USB reset the chip is reset again: the first
		// reset's control request could not reach a silent device.
		if o.reset {
			if err := env.reset(f); err != nil {
				return 0, err
			}
		}
		cw := &countWriter{w: env.out}
		err = capture(f, cw, o.dur, o.until)
		return cw.n, err
	}
	n, err := once()
	if err != nil || n > 0 || env.usb.probe == nil {
		return err
	}
	usb := newUSBRecovery(env.usb, o.noUSBReset, env.errOut)
	if usb.off {
		return nil
	}
	// Silence on a healthy link is a quiet program, and one gogo cannot
	// probe is taken for one: nothing to say.
	var pe probeError
	if rerr := usb.recover(o.port); rerr == errLinkHealthy || errors.As(rerr, &pe) {
		return nil
	} else if rerr != nil {
		return fmt.Errorf("gogo monitor: nothing arrived from the board\n  %v", rerr)
	}
	_, err = once()
	return err
}

// countWriter counts the bytes written through it.
type countWriter struct {
	w io.Writer
	n int64
}

func (c *countWriter) Write(p []byte) (int, error) {
	n, err := c.w.Write(p)
	c.n += int64(n)
	return n, err
}
