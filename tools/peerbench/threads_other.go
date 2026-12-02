//go:build !linux && !(darwin && cgo)

package main

import "errors"

func localThreads(pid int) (map[string]float64, error) {
	return nil, errors.New("per-thread CPU unavailable on this platform")
}

func localRSS(pid int) int64 { return -1 }

// localSwitches is Linux only (context switches per thread).
func localSwitches(pid int) map[string]float64 { return nil }
