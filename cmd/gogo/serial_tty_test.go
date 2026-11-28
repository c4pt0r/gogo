//go:build darwin || (linux && (amd64 || arm64 || arm || 386 || riscv64))

package main

import (
	"bytes"
	"errors"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
)

// TestSerialCloseEndsReader: closing a port opened as openSerial opens it
// closes its descriptor at once, although the console's reader is blocked
// in Read, so a later open in the same process gets every reply. With a
// blocking descriptor the reader outlived Close and took most of them
// (`gogo setup` on a board already on its firmware: its Wi-Fi scan got no
// answer after boardFirmware's info).
func TestSerialCloseEndsReader(t *testing.T) {
	m, slave := openPty(t)
	defer m.Close()
	// Keep the slave open throughout, as a device stays while the board
	// is plugged in (the last close of a pty slave hangs it up).
	keep, err := syscall.Open(slave, syscall.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer syscall.Close(keep)
	var st0 syscall.Stat_t
	if err := syscall.Fstat(keep, &st0); err != nil {
		t.Fatal(err)
	}

	// A fake board on the master: silent at first (boardFirmware's first
	// info try times out), then answering every request.
	var answer atomic.Bool
	go func() {
		buf := make([]byte, 512)
		for {
			n, err := m.Read(buf)
			if err != nil {
				return
			}
			for _, b := range buf[:n] {
				if b == '\n' && answer.Load() {
					m.Write([]byte("\x02ok fw=v0.3.0 board=sticks3\n"))
				}
			}
		}
	}()

	f, err := openTTY(slave)
	if err != nil {
		t.Fatal(err)
	}
	fd := int(f.Fd())
	c := newConsole(f)
	if _, _, err := c.request("info", nil, 200*time.Millisecond); err != errNoAnswer {
		t.Fatalf("silent board: %v, want errNoAnswer", err)
	}
	if err := c.Close(); err != nil {
		t.Fatal(err)
	}
	// Right after Close, the descriptor is closed (or, if the number was
	// taken again since, no longer this tty).
	var st syscall.Stat_t
	if err := syscall.Fstat(fd, &st); err == nil && st.Rdev == st0.Rdev {
		t.Fatalf("descriptor %d still open on %s after Close", fd, slave)
	}

	answer.Store(true)
	ok := 0
	for i := 0; i < 20; i++ {
		f, err := openTTY(slave)
		if err != nil {
			t.Fatal(err)
		}
		c := newConsole(f)
		_, text, err := c.request("info", nil, time.Second)
		c.Close()
		if err != nil {
			t.Errorf("try %d: %v", i+1, err)
			continue
		}
		if text != "fw=v0.3.0 board=sticks3" {
			t.Errorf("try %d: reply %q", i+1, text)
			continue
		}
		ok++
	}
	if ok != 20 {
		t.Fatalf("%d of 20 requests answered", ok)
	}
}

// TestSerialClosedBeforeUSBReset: a retried exchange that got no answer
// has closed its descriptor by the time recover resets the USB device
// (portHolders leaves gogo's own pid out, so nothing else would notice).
func TestSerialClosedBeforeUSBReset(t *testing.T) {
	m, slave := openPty(t)
	defer m.Close()
	keep, err := syscall.Open(slave, syscall.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer syscall.Close(keep)
	var st0 syscall.Stat_t
	if err := syscall.Fstat(keep, &st0); err != nil {
		t.Fatal(err)
	}
	go func() { // a board that reads its input and never answers
		buf := make([]byte, 512)
		for {
			if _, err := m.Read(buf); err != nil {
				return
			}
		}
	}()
	var fds []int
	op := func() error { // as gogo device's exchange
		f, err := openTTY(slave)
		if err != nil {
			return err
		}
		defer f.Close()
		fds = append(fds, int(f.Fd()))
		c := newBoardConn(f)
		defer c.close()
		_, _, err = c.request("info", nil, 100*time.Millisecond)
		return err
	}
	resets := 0
	env := usbEnv{
		probe: func(string) (bool, error) { return true, nil },
		reset: func(string) (string, error) {
			resets++
			for _, fd := range fds {
				var st syscall.Stat_t
				if err := syscall.Fstat(fd, &st); err == nil && st.Rdev == st0.Rdev {
					t.Errorf("descriptor %d still open on %s during the USB reset", fd, slave)
				}
			}
			return "test device", nil
		},
	}
	var errOut bytes.Buffer
	err = newUSBRecovery(env, false, &errOut).retry(slave, op)
	if resets != 1 || !errors.Is(err, errNoAnswer) {
		t.Fatalf("resets %d, err %v", resets, err)
	}
}
