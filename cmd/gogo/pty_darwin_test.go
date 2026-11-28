package main

import (
	"os"
	"testing"
	"unsafe"
)

// openPty opens a pseudo-terminal: its master, and the path of its slave
// (a tty with the same line discipline as a serial port).
func openPty(t *testing.T) (*os.File, string) {
	m, err := os.OpenFile("/dev/ptmx", os.O_RDWR, 0)
	if err != nil {
		t.Skip(err)
	}
	if err := ioctl(int(m.Fd()), 0x20007454, nil); err != nil { // TIOCPTYGRANT
		t.Fatal(err)
	}
	if err := ioctl(int(m.Fd()), 0x20007452, nil); err != nil { // TIOCPTYUNLK
		t.Fatal(err)
	}
	var name [128]byte
	if err := ioctl(int(m.Fd()), 0x40807453, unsafe.Pointer(&name[0])); err != nil { // TIOCPTYGNAME
		t.Fatal(err)
	}
	n := 0
	for name[n] != 0 {
		n++
	}
	return m, string(name[:n])
}
