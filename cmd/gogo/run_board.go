package main

// gogo run on a board target: build the program for the board, install
// it ('gogo flash'), then show the board's output from boot ('gogo
// monitor -reset') until the program ends ("gogo: vm exited"), the
// timeout passes (-timeout; default none), or Ctrl-C.

import (
	"fmt"
	"time"
)

// vmExitedLine is what the board firmware prints when the program ended
// (platform/esp32s3/main/main.c).
const vmExitedLine = "gogo: vm exited"

// boardRunForever stands for "no timeout": the capture ends with the
// program or Ctrl-C.
const boardRunForever = 100 * 365 * 24 * time.Hour

// boardRun builds (source) or reads the program file for board target tc,
// flashes it with f and shows the board's output with mon.
func boardRun(f flasher, tc targetConf, file string, source bool, path pathFlag, port, esptool string, timeout time.Duration, noReset bool, mon monitorEnv) error {
	if !source && path.set {
		return usageError("run", "-path is for building a directory or "+sourceExt+" file, not for an image", runUsage)
	}
	img, err := boardImage("run", tc, file, source, path.path())
	if err != nil {
		return err
	}
	if port == "" {
		if port, err = detectPort(f.glob); err != nil {
			return err
		}
	}
	if err := f.flashImage(img, port, esptool, noReset); err != nil {
		return err
	}
	if timeout == 0 {
		timeout = boardRunForever
	}
	if mon.errOut != nil {
		fmt.Fprintf(mon.errOut, "gogo run: installed on the %s at %s; its output follows (Ctrl-C to stop)\n", tc.name, port)
	}
	return monitorRun(monitorOpts{port: port, dur: timeout, until: vmExitedLine, reset: true, noUSBReset: noReset}, mon)
}
