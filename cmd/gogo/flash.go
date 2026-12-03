package main

// gogo flash: writes an image to the ESP32-S3 image partition; given a
// directory or a source file, it builds it first (to a temporary image).
//
// The partition (platform/esp32s3/partitions.csv: `gogo`, data subtype 0x40
// at 0x210000, 1 MB) holds a 16-byte little-endian header
// {magic "GGIM" = 0x4D494747, image_bytes, crc32_ieee(image), 0} followed by
// the image (the compiler's current format version); the firmware (platform/esp32s3/main/image_part.c)
// checks all three before using the image, so a half-written partition is
// refused. The write itself is delegated to an external esptool.

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strings"

	"gogotools/compiler"
)

const (
	imageMagic  = 0x4F474F47 // word 0 of every gogo image
	partMagic   = 0x4D494747 // "GGIM": image partition header
	partOffset  = "0x210000" // `gogo` partition offset (partitions.csv)
	partSize    = 0x100000   // `gogo` partition size
	partHdrSize = 16
	flashUsage  = "usage: gogo flash [flags] <file" + sourceExt + "|dir|app" + imageExt + ">"
)

// checkImage reports why img cannot go into the image partition, or nil.
func checkImage(img []byte) error {
	switch {
	case len(img) < 4 || binary.LittleEndian.Uint32(img) != imageMagic:
		return errors.New("not a gogo image (bad magic)")
	case len(img)%4 != 0:
		return errors.New("not a gogo image (size is not a multiple of 4)")
	case len(img) < 8:
		return errors.New("not a gogo image (truncated header)")
	case compiler.CheckVersion(binary.LittleEndian.Uint32(img[4:])) != nil:
		return compiler.CheckVersion(binary.LittleEndian.Uint32(img[4:]))
	case len(img) > partSize-partHdrSize:
		return fmt.Errorf("image is %d bytes, the partition holds at most %d", len(img), partSize-partHdrSize)
	}
	return nil
}

// packImage returns the partition header followed by img, or nil if img
// is not a gogo image that fits the partition (see checkImage).
func packImage(img []byte) []byte {
	if checkImage(img) != nil {
		return nil
	}
	out := make([]byte, partHdrSize+len(img))
	le := binary.LittleEndian
	le.PutUint32(out[0:], partMagic)
	le.PutUint32(out[4:], uint32(len(img)))
	le.PutUint32(out[8:], crc32.ChecksumIEEE(img))
	le.PutUint32(out[12:], 0)
	copy(out[partHdrSize:], img)
	return out
}

// portOS is the OS whose serial ports boardPorts lists; the tests fix it
// to darwin, so their fake globs see the same patterns on every host.
var portOS = runtime.GOOS

// sysRoot is the sysfs root boardPorts reads on Linux.
var sysRoot = "/sys"

// boardPortGlobs are the serial ports a board shows up as, per OS: the
// ESP32-S3's USB-Serial/JTAG port is a CDC ACM device.
func boardPortGlobs(goos string) []string {
	switch goos {
	case "darwin":
		return []string{"/dev/cu.usbmodem*"}
	case "linux":
		return []string{"/dev/ttyACM*"}
	}
	return nil
}

// boardPorts lists the serial ports on goos that may be a board: the
// matches of boardPortGlobs. On Linux a port whose USB device sysfs (under
// sys) shows is not Espressif's (vendor 0x303a, the mapping usbreset uses)
// is left out, and named in others; a port sysfs says nothing about is
// kept. The ports are sorted. An OS without globs is an error.
func boardPorts(goos string, glob func(string) ([]string, error), sys string) (ports, others []string, err error) {
	globs := boardPortGlobs(goos)
	if globs == nil {
		return nil, nil, fmt.Errorf("cannot list serial ports on %s", goos)
	}
	for _, g := range globs {
		m, err := glob(g)
		if err != nil {
			return nil, nil, err
		}
		for _, p := range m {
			if goos == "linux" {
				if d, err := sysfsUSBDevice(sys, filepath.Base(p)); err == nil && d.vendor != espressifVID {
					others = append(others, p)
					continue
				}
			}
			ports = append(ports, p)
		}
	}
	sort.Strings(ports)
	return ports, others, nil
}

// noBoardFound says what was looked for: the globs, and the ports that
// matched but are not Espressif devices.
func noBoardFound(goos string, others []string) string {
	s := fmt.Sprintf("no board found (%s)", strings.Join(boardPortGlobs(goos), ", "))
	if len(others) > 0 {
		s += fmt.Sprintf("; not Espressif devices: %s", strings.Join(others, ", "))
	}
	return s
}

// detectPort returns the single board serial port (boardPorts).
func detectPort(glob func(string) ([]string, error)) (string, error) {
	ports, others, err := boardPorts(portOS, glob, sysRoot)
	if err != nil {
		return "", fmt.Errorf("gogo: %v; pass -port (e.g. -port COM5)", err)
	}
	switch len(ports) {
	case 1:
		return ports[0], nil
	case 0:
		return "", fmt.Errorf("gogo: %s; connect it or pass -port", noBoardFound(portOS, others))
	}
	return "", fmt.Errorf("gogo: several boards found (%s); pick one with -port", strings.Join(ports, ", "))
}

// flasher holds the side effects of `gogo flash` so tests can replace them.
// run returns an esptoolExitError when esptool failed (execEsptool); if
// the board's USB device is then silent, the write is retried once after
// a USB reset.
type flasher struct {
	glob   func(string) ([]string, error)
	run    func(name string, args []string) error
	usb    usbEnv
	errOut io.Writer
}

func defaultFlasher() flasher {
	return flasher{
		glob: filepath.Glob,
		run: func(name string, args []string) error {
			return execEsptool(name, args, os.Stdin, os.Stdout, os.Stderr)
		},
		usb:    defaultUSBEnv(),
		errOut: os.Stderr,
	}
}

// findEsptool returns esptool (or esptool.py) from PATH.
func findEsptool() (string, error) {
	for _, name := range []string{"esptool", "esptool.py"} {
		if p, err := exec.LookPath(name); err == nil {
			return p, nil
		}
	}
	return "", errors.New("gogo flash: esptool not found in PATH; pass -esptool (e.g. after `. ~/esp/esp-idf/export.sh`)")
}

// flash implements `gogo flash`.
func (f flasher) flash(args []string) error {
	fs := newFlags("flash")
	port := fs.String("port", "", "")
	esptool := fs.String("esptool", "", "")
	targetFlag := fs.String("target", "", "")
	getPath := addPathFlag(fs)
	noReset := addNoUSBResetFlag(fs)
	pos, err := parseFlags(fs, args, flashUsage)
	if err != nil {
		return err
	}
	if len(pos) != 1 {
		return usageError("flash", "want one image, directory or "+sourceExt+" file", flashUsage)
	}
	file := pos[0]
	fi, err := statProgram("flash", file)
	if err != nil {
		return err
	}
	tc, err := resolveTarget(*targetFlag, flagSet(fs, "target"), file)
	if err != nil {
		return err
	}
	source := fi.IsDir() || isSourceFile(file)
	if !source && getPath().set {
		return usageError("flash", "-path is for building a directory or "+sourceExt+" file, not for an image", flashUsage)
	}
	if *port == "" {
		*port = tc.port
	}
	img, err := boardImage("flash", tc, file, source, getPath().path())
	if err != nil {
		return err
	}
	return f.flashImage(img, *port, *esptool, *noReset)
}

// boardImage is the image of program file for board target tc: built
// from source (a directory or a source file) or read from an image file,
// which must not be built for host.
func boardImage(cmd string, tc targetConf, file string, source bool, path []string) ([]byte, error) {
	if source {
		if tc.linuxBoard() {
			return nil, fmt.Errorf("gogo %s: target %s (from %s) is a Raspberry Pi, which runs programs in gogo-server, not from flash: use 'gogo run' (or 'gogo run -simulate' on this computer)", cmd, tc.name, tc.from)
		}
		if !tc.board() {
			return nil, fmt.Errorf("gogo %s: the target is host (from %s): say which board the program is for, with --target sticks3 (or cardputer), or target = \"sticks3\" in a gogo.toml next to it (see 'gogo help target')", cmd, tc.from)
		}
		return compileFor(file, path, tc, false)
	}
	img, err := os.ReadFile(file)
	if err != nil {
		return nil, err
	}
	if err := checkImage(img); err != nil {
		return nil, fmt.Errorf("gogo %s: %s: %v", cmd, file, err)
	}
	if imageIsWide(img) {
		return nil, fmt.Errorf("gogo %s: %s is built for target host (a server), not for a board: build it with --target sticks3 (or cardputer)", cmd, file)
	}
	return img, nil
}

// flashImage writes img to the board on port (default: the only board
// connected) with esptool (default: on PATH).
func (f flasher) flashImage(img []byte, port, esptool string, noReset bool) error {
	if err := checkImage(img); err != nil {
		return fmt.Errorf("gogo flash: %v", err)
	}
	var err error
	if port == "" {
		if port, err = detectPort(f.glob); err != nil {
			return err
		}
	}
	if esptool == "" {
		if esptool, err = findEsptool(); err != nil {
			return err
		}
	}
	// Retried only when esptool failed and the board's USB device is
	// silent: the retry rewrites the whole partition, header first, and
	// if it fails too the header's CRC makes the firmware refuse the
	// half-written image (esptoolExitError).
	errOut := f.errOut
	if errOut == nil {
		errOut = io.Discard
	}
	usb := newUSBRecovery(f.usb, noReset, errOut)
	if err := usb.retry(port, func() error { return writeImage(f.run, esptool, port, img, nil) }); err != nil {
		return fmt.Errorf("gogo flash: %w", err)
	}
	return nil
}

// writeImage writes img (a gogo image that passed checkImage) with its
// partition header to the image partition. opts are esptool options put
// before the command (gogo setup passes --after watchdog-reset).
func writeImage(run func(string, []string) error, esptool, port string, img []byte, opts []string) error {
	tmp, err := os.CreateTemp("", "gogo-flash-*.bin")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	_, err = tmp.Write(packImage(img))
	if cerr := tmp.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		return err
	}
	args := append(append([]string{"--port", port}, opts...), imageWriteArgs(tmp.Name())...)
	if err := run(esptool, args); err != nil {
		return fmt.Errorf("%s: %w", esptool, err)
	}
	return nil
}

// imageWriteArgs is the esptool command that writes a packed image file.
func imageWriteArgs(file string) []string {
	return []string{"write-flash", partOffset, file}
}
