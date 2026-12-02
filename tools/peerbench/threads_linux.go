//go:build linux

package main

import (
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// localThreads returns CPU seconds per thread name (summed for equal names)
// from /proc/PID/task/*/{comm,schedstat} (nanosecond run time).
func localThreads(pid int) (map[string]float64, error) {
	tasks, err := os.ReadDir("/proc/" + strconv.Itoa(pid) + "/task")
	if err != nil {
		return nil, err
	}
	var text strings.Builder
	for _, t := range tasks {
		dir := filepath.Join("/proc", strconv.Itoa(pid), "task", t.Name())
		comm, err1 := os.ReadFile(filepath.Join(dir, "comm"))
		stat, err2 := os.ReadFile(filepath.Join(dir, "schedstat"))
		if err1 != nil || err2 != nil {
			continue // exited during the snapshot
		}
		f := strings.Fields(string(stat))
		if len(f) > 0 {
			text.WriteString(strings.TrimSpace(string(comm)) + " " + f[0] + "\n")
		}
	}
	return parseThreadLines(text.String(), "gogo-server"), nil
}

func localRSS(pid int) int64 {
	b, err := os.ReadFile("/proc/" + strconv.Itoa(pid) + "/status")
	if err != nil {
		return -1
	}
	return parseRSS(string(b), "VmRSS:")
}

// localSwitches returns voluntary plus involuntary context switches per
// thread name from /proc/PID/task/*/status.
func localSwitches(pid int) map[string]float64 {
	tasks, err := os.ReadDir("/proc/" + strconv.Itoa(pid) + "/task")
	if err != nil {
		return nil
	}
	out := map[string]float64{}
	for _, t := range tasks {
		dir := filepath.Join("/proc", strconv.Itoa(pid), "task", t.Name())
		comm, err1 := os.ReadFile(filepath.Join(dir, "comm"))
		status, err2 := os.ReadFile(filepath.Join(dir, "status"))
		if err1 != nil || err2 != nil {
			continue
		}
		name := strings.TrimSpace(string(comm))
		if name == "gogo-server" {
			name = "main"
		}
		for _, line := range strings.Split(string(status), "\n") {
			f := strings.Fields(line)
			if len(f) == 2 && (f[0] == "voluntary_ctxt_switches:" || f[0] == "nonvoluntary_ctxt_switches:") {
				n, _ := strconv.ParseFloat(f[1], 64)
				out[name] += n
			}
		}
	}
	return out
}
