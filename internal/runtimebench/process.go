package runtimebench

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// ProcessSnapshot reports Linux /proc observations. Missing data stays
// unavailable, rather than becoming a misleading zero. CPU units are OS
// clock ticks; the runner records getconf CLK_TCK in its environment record.
type ProcessSnapshot struct {
	Available bool              `json:"available"`
	RSSPeak   uint64            `json:"lifetime_peak_rss_bytes"`
	Threads   map[string]uint64 `json:"thread_cpu_ticks"`
}

func Snapshot(pid int) ProcessSnapshot {
	root := fmt.Sprintf("/proc/%d", pid)
	status, err := os.ReadFile(filepath.Join(root, "status"))
	if err != nil {
		return ProcessSnapshot{}
	}
	s := ProcessSnapshot{Available: true, Threads: map[string]uint64{}}
	for _, line := range strings.Split(string(status), "\n") {
		f := strings.Fields(line)
		if len(f) == 3 && f[0] == "VmHWM:" && f[2] == "kB" {
			n, err := strconv.ParseUint(f[1], 10, 64)
			if err == nil {
				s.RSSPeak = n * 1024
			}
		}
	}
	tasks, err := os.ReadDir(filepath.Join(root, "task"))
	if err != nil {
		s.Available = false
		return s
	}
	for _, task := range tasks {
		b, err := os.ReadFile(filepath.Join(root, "task", task.Name(), "stat"))
		if err != nil {
			continue // exited during the snapshot
		}
		end := strings.LastIndexByte(string(b), ')')
		if end < 0 {
			continue
		}
		f := strings.Fields(string(b[end+1:]))
		if len(f) < 20 {
			continue
		}
		u, eu := strconv.ParseUint(f[11], 10, 64)
		k, ek := strconv.ParseUint(f[12], 10, 64)
		if eu == nil && ek == nil {
			// Include start time so a recycled TID cannot inherit old CPU.
			s.Threads[task.Name()+"@"+f[19]] = u + k
		}
	}
	return s
}

func ProcessDelta(before, after ProcessSnapshot) map[string]any {
	delta := map[string]uint64{}
	var exited []string
	for id, ticks := range after.Threads {
		if ticks >= before.Threads[id] {
			delta[id] = ticks - before.Threads[id]
		}
	}
	for id := range before.Threads {
		if _, ok := after.Threads[id]; !ok {
			exited = append(exited, id)
		}
	}
	return map[string]any{"available": before.Available && after.Available,
		"thread_cpu_ticks": delta, "exited_threads_without_final_cpu": exited,
		"lifetime_peak_rss_bytes": after.RSSPeak}
}
