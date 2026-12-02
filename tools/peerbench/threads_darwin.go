//go:build darwin && cgo

package main

/*
#include <libproc.h>
#include <sys/proc_info.h>
#include <stdlib.h>

// Fills names (64 bytes each) and cpu (user+system ns) for up to max
// threads of pid; returns the count or -1.
static int gogo_threads(int pid, char *names, unsigned long long *cpu, int max) {
	uint64_t ids[1024];
	int bytes = proc_pidinfo(pid, PROC_PIDLISTTHREADS, 0, ids, sizeof ids);
	if (bytes <= 0) return -1;
	int n = bytes / (int)sizeof ids[0], out = 0;
	for (int i = 0; i < n && out < max; i++) {
		struct proc_threadinfo info;
		if (proc_pidinfo(pid, PROC_PIDTHREADINFO, ids[i], &info, sizeof info) != (int)sizeof info) continue;
		for (int j = 0; j < 63; j++) names[out*64+j] = info.pth_name[j];
		names[out*64+63] = 0;
		cpu[out] = info.pth_user_time + info.pth_system_time;
		out++;
	}
	return out;
}

static long long gogo_rss(int pid) {
	struct proc_taskinfo info;
	if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, sizeof info) != (int)sizeof info) return -1;
	return (long long)info.pti_resident_size;
}
*/
import "C"

import (
	"fmt"
	"unsafe"
)

// localThreads returns CPU seconds per thread name (summed for equal names)
// of a local process.
func localThreads(pid int) (map[string]float64, error) {
	const max = 512
	names := make([]byte, max*64)
	cpu := make([]C.ulonglong, max)
	n := int(C.gogo_threads(C.int(pid), (*C.char)(unsafe.Pointer(&names[0])), &cpu[0], max))
	if n < 0 {
		return nil, fmt.Errorf("proc_pidinfo(%d) failed", pid)
	}
	out := map[string]float64{}
	for i := 0; i < n; i++ {
		name := C.GoString((*C.char)(unsafe.Pointer(&names[i*64])))
		if name == "" {
			name = "main"
		}
		out[name] += float64(cpu[i]) / 1e9
	}
	return out, nil
}

// localRSS is the current resident size; the peak comes from rusage at exit.
func localRSS(pid int) int64 { return int64(C.gogo_rss(C.int(pid))) }

// localSwitches is Linux only (context switches per thread).
func localSwitches(pid int) map[string]float64 { return nil }
