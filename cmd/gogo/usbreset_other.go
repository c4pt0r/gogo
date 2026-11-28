//go:build !darwin && !(linux && (amd64 || arm64 || arm || 386 || riscv64))

package main

import "errors"

// Windows and the rest: no USB reset (it would need SetupAPI); the hint
// says to replug the board. defaultUSBEnv leaves reset and probe out, so
// an esptool failure gets no hint about the USB link.

const usbResetSupported = false

func portReady(port string) bool { return true }

var errNoUSBReset = errors.New("gogo cannot reset a USB device on this OS: " + replugHint)

func usbResetPort(port string) (string, error)   { return "", errNoUSBReset }
func usbProbe(port string) (bool, error)         { return false, errNoUSBReset }
func usbDescribe(port string) (usbDevice, error) { return usbDevice{}, errNoUSBReset }
func portHolders(port string) ([]int, error)     { return nil, nil }
