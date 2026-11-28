//go:build linux && (amd64 || arm64 || arm || 386 || riscv64)

package main

import (
	"syscall"
	"unsafe"
)

const (
	cbaud   = 0x100f     // CBAUD, not exported by package syscall
	crtscts = 0x80000000 // CRTSCTS, likewise
)

// Only where syscall.Termios has Ispeed and Ospeed (not on mips) and the
// termios ioctls are the asm-generic ones; elsewhere monitor_other.go
// says the serial port is not supported.

// setRaw: cfmakeraw + 8N1, CLOCAL, CREAD, no HUPCL, 115200 baud.
func setRaw(fd int) error {
	var t syscall.Termios
	if err := ioctl(fd, syscall.TCGETS, unsafe.Pointer(&t)); err != nil {
		return err
	}
	t.Iflag &^= syscall.IGNBRK | syscall.BRKINT | syscall.PARMRK | syscall.ISTRIP | syscall.INLCR | syscall.IGNCR | syscall.ICRNL | syscall.IXON | syscall.IXOFF
	t.Oflag &^= syscall.OPOST
	t.Lflag &^= syscall.ECHO | syscall.ECHONL | syscall.ICANON | syscall.ISIG | syscall.IEXTEN
	t.Cflag &^= syscall.CSIZE | syscall.PARENB | syscall.HUPCL | crtscts | cbaud
	t.Cflag |= syscall.CS8 | syscall.CLOCAL | syscall.CREAD | syscall.B115200
	t.Cc[syscall.VMIN] = 1
	t.Cc[syscall.VTIME] = 0
	t.Ispeed, t.Ospeed = syscall.B115200, syscall.B115200
	return ioctl(fd, syscall.TCSETS, unsafe.Pointer(&t))
}
