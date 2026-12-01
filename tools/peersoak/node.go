package main

import (
	"bufio"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

// domainState is what the driver knows about one local domain of a node.
type domainState struct {
	boot         uint64
	state        string
	lifecycle    string
	memPeak      uint64
	steps        uint64
	ops          map[string]uint64 // role -> last ops of this boot
	lastProgress time.Time
	stalled      bool
}

// budgetLine is one "server budget node=..." line.
type budgetLine struct {
	used, peak, items, peakItems uint64
	refusedData, refusedControl  uint64
}

// node is one gogo-server process slot: a fixed identity, address and state
// directory, restarted as new incarnations.
type node struct {
	idx       int
	id        string
	port      int
	config    string
	transient bool

	inc        int
	cmd        *exec.Cmd
	alive      bool
	started    time.Time
	signal     string // the last signal the driver sent this incarnation
	exited     chan struct{}
	log        *os.File
	finalDrain map[string]string

	domains    map[uint32]*domainState
	probeAck   uint64
	probeAt    time.Time
	ioStalled  bool
	active     int
	activeAt   time.Time
	discovery  map[string]string
	queue      map[string]uint64
	blocking   map[string]uint64
	budgets    map[string]budgetLine
	budgetPeak map[string]uint64 // max peak per budget node over all incarnations
	zeroSeen   map[string]bool   // per check window: name -> observed idle
	rebuildOK  int               // rebuild_ready lines since the last SIGHUP
	rebuilds   int

	rssKB      uint64
	rssMaxKB   uint64
	rssQuiet   []uint64     // RSS at the end of each quiet window, this incarnation
	rssBase    uint64       // first quiet sample after warmup
	rssTrend   [][2]float64 // (hours since start, KiB) of quiet samples after warmup
	rssFlagged bool
}

func (n *node) name() string { return fmt.Sprintf("n%d", n.idx) }

// kv parses space-separated key=value fields.
func kv(s string) map[string]string {
	out := map[string]string{}
	for _, f := range strings.Fields(s) {
		if k, v, ok := strings.Cut(f, "="); ok {
			out[k] = v
		}
	}
	return out
}

func u64(s string) uint64 {
	v, _ := strconv.ParseUint(s, 10, 64)
	return v
}

// periodic lines are parsed but not copied into the node log.
var periodic = []string{"server io_probe_ack=", "server blocking ", "server discovery=", "server leave_received=",
	"server diag ", "server diag_summary ", "server local_channels=", "server queue_frames=", "server budget node=",
	"server budget_refusal ", "server fs domain="}

func (s *soak) startNode(n *node) error {
	args := []string{"--peer-config", n.config, "--stats-ms", strconv.Itoa(s.cfg.statsMs),
		"--memory-mb", strconv.Itoa(s.cfg.memoryMB)}
	for d := 1; d <= s.cfg.domains; d++ {
		args = append(args, "--domain", fmt.Sprintf("%d:%s", d, s.cfg.image))
		for _, set := range s.settings(d) {
			args = append(args, "--set", fmt.Sprintf("%d:%s", d, set))
		}
		if s.cfg.fs {
			args = append(args, "--fs", fmt.Sprintf("%d:/flash=%s", d, s.fsDir(n, d)))
		}
	}
	if s.cfg.slowCPU > 0 && s.cfg.domains >= 2 {
		args = append(args, "--cpu-limit", fmt.Sprintf("%d:%d", s.cfg.domains, s.cfg.slowCPU))
	}
	args = append(args, s.cfg.extraArgs...)
	cmd := exec.Command(s.cfg.bin, args...)
	cmd.Env = s.env
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		return err
	}
	stderr, err := cmd.StderrPipe()
	if err != nil {
		return err
	}
	s.mu.Lock()
	n.inc++
	logPath := filepath.Join(s.cfg.out, "nodes", fmt.Sprintf("%s.%d.log", n.name(), n.inc))
	f, err := os.Create(logPath)
	if err != nil {
		s.mu.Unlock()
		return err
	}
	if err := cmd.Start(); err != nil {
		f.Close()
		s.mu.Unlock()
		return err
	}
	n.cmd, n.alive, n.started, n.signal, n.log = cmd, true, time.Now(), "", f
	n.exited = make(chan struct{})
	n.finalDrain = nil
	n.domains = map[uint32]*domainState{}
	for d := 1; d <= s.cfg.domains; d++ {
		n.domains[uint32(d)] = &domainState{ops: map[string]uint64{}, lastProgress: n.started}
	}
	n.probeAck, n.probeAt, n.ioStalled = 0, n.started, false
	n.active, n.activeAt = -1, n.started
	n.discovery, n.queue, n.blocking, n.budgets = map[string]string{}, map[string]uint64{}, map[string]uint64{}, map[string]budgetLine{}
	n.zeroSeen = map[string]bool{}
	n.rssQuiet, n.rssBase, n.rssFlagged, n.rssKB, n.rssTrend = nil, 0, false, 0, nil
	inc, pid := n.inc, cmd.Process.Pid
	s.event("node_start", n, map[string]any{"pid": pid, "args": strings.Join(args, " ")})
	s.mu.Unlock()

	var readers sync.WaitGroup
	readers.Add(2)
	go func() { defer readers.Done(); s.read(n, inc, stdout, 1) }()
	go func() { defer readers.Done(); s.read(n, inc, stderr, 2) }()
	go func() {
		readers.Wait()
		err := cmd.Wait()
		s.exitedNode(n, inc, cmd, err)
	}()
	return nil
}

func (s *soak) read(n *node, inc int, r io.Reader, stream int) {
	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 64*1024), 1024*1024)
	for sc.Scan() {
		s.line(n, inc, stream, sc.Text())
	}
}

// exitedNode classifies a process exit against what the driver asked for.
func (s *soak) exitedNode(n *node, inc int, cmd *exec.Cmd, err error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	code, sig := 0, ""
	if st, ok := cmd.ProcessState.Sys().(syscall.WaitStatus); ok {
		if st.Signaled() {
			sig = st.Signal().String()
		} else {
			code = st.ExitStatus()
		}
	}
	fields := map[string]any{"code": code, "signal": sig, "requested": n.signal, "uptime_s": int(time.Since(n.started).Seconds())}
	if n.finalDrain != nil {
		fields["drain"] = n.finalDrain
	}
	s.event("node_exit", n, fields)
	switch {
	case n.signal == "KILL" && sig == "killed":
	case n.signal == "TERM" || n.signal == "STOP":
		if code != 0 || sig != "" {
			s.violation("exit-status", n, fmt.Sprintf("graceful stop exited code=%d signal=%s", code, sig))
		} else if n.finalDrain == nil {
			s.violation("exit-status", n, "graceful stop without final drain line")
		} else {
			if n.finalDrain["app_drain_timeout"] != "0" {
				s.violation("app-drain-timeout", n, "app_drain_timeout="+n.finalDrain["app_drain_timeout"]+" pending="+n.finalDrain["app_drain_pending"])
			}
			if n.finalDrain["drain_done"] != "1" {
				s.violation("transport-drain", n, "drain_done="+n.finalDrain["drain_done"])
			}
			if n.finalDrain["drain_timeout"] != "0" {
				s.warning("transport-drain-timeout", n, fmt.Sprintf("unflushed_frames=%s", n.finalDrain["unflushed_frames"]))
			}
		}
	default:
		s.violation("unexpected-exit", n, fmt.Sprintf("code=%d signal=%s err=%v", code, sig, err))
	}
	if n.inc == inc {
		n.alive = false
		if n.log != nil {
			n.log.Close()
			n.log = nil
		}
		close(n.exited)
	}
}

// line handles one output line of incarnation inc.
func (s *soak) line(n *node, inc, stream int, text string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if n.inc != inc {
		return
	}
	keep := true
	now := time.Now()
	if strings.Contains(text, "Sanitizer") || strings.Contains(text, "runtime error:") {
		s.violation("sanitizer", n, text)
	}
	if strings.HasPrefix(text, "[domain ") {
		head, rest, _ := strings.Cut(text, "] ")
		var d, boot uint64
		fmt.Sscanf(head, "[domain %d/%d", &d, &boot)
		switch {
		case strings.HasPrefix(rest, "soak stat "):
			keep = false
			f := kv(rest[len("soak stat "):])
			role := f["role"]
			key := fmt.Sprintf("%s.%d.%d.%d.%s", n.name(), inc, d, boot, role)
			s.totals[key] = f
			ds := n.domains[uint32(d)]
			if ds != nil {
				if ds.boot != boot {
					ds.boot, ds.ops = boot, map[string]uint64{}
				}
				ops := u64(f["ops"])
				if ops > ds.ops[role] {
					ds.lastProgress = now
					if ds.stalled {
						ds.stalled = false
						s.event("progress_resumed", n, map[string]any{"domain": d})
					}
				}
				ds.ops[role] = ops
			}
		case strings.HasPrefix(rest, "soak VIOLATION "):
			s.violation("app:"+kv(rest)["kind"], n, fmt.Sprintf("domain=%d/%d %s", d, boot, rest))
		case strings.HasPrefix(rest, "soak gap "):
			s.gaps++
			s.event("gap", n, map[string]any{"domain": d, "boot": boot, "text": rest})
		case strings.HasPrefix(rest, "gogo: actor <pid ") && strings.Contains(rest, " crashed: "):
			s.violation("actor-crash", n, fmt.Sprintf("domain=%d/%d %s", d, boot, rest))
		case strings.HasPrefix(rest, "FAIL") || strings.HasPrefix(rest, "panic"):
			s.violation("app-failure", n, text)
		}
	} else if strings.HasPrefix(text, "server ") {
		for _, p := range periodic {
			if strings.HasPrefix(text, p) {
				keep = false
			}
		}
		s.serverLine(n, text, now)
		if strings.HasPrefix(text, "server domain=") && strings.Contains(text, " state=running ") {
			keep = false
		}
	}
	if keep && n.log != nil {
		fmt.Fprintf(n.log, "%s %d %s\n", now.Format("15:04:05.000"), stream, text)
	}
}

func (s *soak) serverLine(n *node, text string, now time.Time) {
	f := kv(text)
	switch {
	case strings.HasPrefix(text, "server domain="):
		d := uint32(u64(f["domain"]))
		ds := n.domains[d]
		if ds == nil {
			return
		}
		boot := u64(f["boot"])
		if ds.boot != boot && boot != 0 {
			ds.boot, ds.ops = boot, map[string]uint64{}
		}
		ds.state, ds.lifecycle, ds.memPeak, ds.steps = f["state"], f["lifecycle"], u64(f["mem_peak"]), u64(f["steps"])
		if mb := ds.memPeak; mb > s.memPeakMax {
			s.memPeakMax = mb
		}
		if f["state"] == "failed" {
			s.violation("domain-failed", n, text)
		}
	case strings.HasPrefix(text, "server io_probe_ack="):
		ack := u64(f["io_probe_ack"])
		if ack != n.probeAck {
			n.probeAck, n.probeAt = ack, now
			n.ioStalled = false
		}
		n.active = int(u64(f["active"]))
		n.activeAt = now
	case strings.HasPrefix(text, "server blocking "):
		for _, k := range []string{"busy", "queued", "held_bytes", "late_dropped", "refused_queue", "refused_domain", "expired"} {
			n.blocking[k] = u64(f[k])
		}
		if s.checking && f["busy"] == "0" && f["queued"] == "0" && f["held_bytes"] == "0" {
			n.zeroSeen["blocking-pool"] = true
		}
	case strings.HasPrefix(text, "server discovery="):
		n.discovery = f
	case strings.HasPrefix(text, "server queue_frames="):
		for k, v := range f {
			if k != "server" {
				n.queue[k] = u64(v)
			}
		}
		if s.checking && f["queue_frames"] == "0" && f["queue_bytes"] == "0" && f["credit_waiting"] == "0" && f["credit_buffers"] == "0" {
			n.zeroSeen["queues"] = true
		}
	case strings.HasPrefix(text, "server budget node="):
		name := f["node"]
		b := budgetLine{used: u64(f["used"]), peak: u64(f["peak"]), items: u64(f["items"]), peakItems: u64(f["peak_items"]),
			refusedData: u64(f["refused_data"]), refusedControl: u64(f["refused_control"])}
		n.budgets[name] = b
		if b.peak > n.budgetPeak[name] {
			n.budgetPeak[name] = b.peak
		}
		if s.checking && b.used == 0 && b.items == 0 {
			n.zeroSeen["budget:"+name] = true
		}
		// The process node holds only TLS sessions when traffic is idle.
		if s.checking && name == "process" {
			if tls, ok := n.budgets["tls"]; ok && b.used == tls.used {
				n.zeroSeen["budget:process-minus-tls"] = true
			} else if !ok && b.used == 0 {
				n.zeroSeen["budget:process-minus-tls"] = true
			}
		}
	case strings.HasPrefix(text, "server rebuild domain="):
		n.rebuilds++
		if ds := n.domains[uint32(u64(f["domain"]))]; ds != nil {
			ds.lastProgress = now
		}
		s.event("rebuild", n, map[string]any{"domain": f["domain"], "boot": f["boot"]})
	case strings.HasPrefix(text, "server rebuild_ready "):
		n.rebuildOK++
		if ds := n.domains[uint32(u64(f["domain"]))]; ds != nil {
			ds.lastProgress = now
		}
		s.event("rebuild_ready", n, map[string]any{"domain": f["domain"], "boot": f["boot"]})
	case strings.HasPrefix(text, "server rebuild_failed "):
		s.violation("rebuild-failed", n, text)
	case strings.HasPrefix(text, "server drain_done="):
		n.finalDrain = f
	}
}

// rss returns the resident set size of pid in KiB, or 0.
func rss(pid int) uint64 {
	if runtime.GOOS == "linux" {
		data, err := os.ReadFile(fmt.Sprintf("/proc/%d/status", pid))
		if err != nil {
			return 0
		}
		for _, l := range strings.Split(string(data), "\n") {
			if strings.HasPrefix(l, "VmRSS:") {
				return u64(strings.Fields(l)[1])
			}
		}
		return 0
	}
	out, err := exec.Command("ps", "-o", "rss=", "-p", strconv.Itoa(pid)).Output()
	if err != nil {
		return 0
	}
	return u64(strings.TrimSpace(string(out)))
}

func (s *soak) signalNode(n *node, sig syscall.Signal, label string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if !n.alive || n.cmd == nil {
		return
	}
	if label != "HUP" {
		n.signal = label
	}
	_ = n.cmd.Process.Signal(sig)
}
