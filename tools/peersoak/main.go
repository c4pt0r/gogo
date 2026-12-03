// Command peersoak runs a long mixed-load stability test ("soak") of the
// gogo fixed-shard peer runtime: a cluster of gogo-server processes (peer mode, mTLS) with
// discovery, every domain running tools/peersoak/app, under periodic
// faults (SIGHUP rolling rebuilds, kill -9 and restart, graceful SIGTERM
// restarts, discovery joins/leaves). It checks invariants continuously,
// writes a JSONL timeline and a summary into -out, and exits 1 on any
// violation. See runtime/server/PEER_SERVER.md ("Soak test").
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"math/rand"
	"net"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

type config struct {
	bin, image, out     string
	duration            time.Duration
	nodes, transient    int
	domains             int
	statsMs, memoryMB   int
	slowCPU             int
	quietPeriod, quiet  time.Duration
	faultEvery          time.Duration
	faults              map[string]bool
	warmup              time.Duration
	rssGrowthMB         int
	rssGrowthPct        int
	rssMaxMB            int
	stall               time.Duration
	san                 bool
	seed                int64
	appSettings         []string
	extraArgs           []string
	appDrainMs, drainMs int
	mesh                time.Duration
	fs                  bool
}

type soak struct {
	cfg     config
	env     []string
	nodes   []*node
	mu      sync.Mutex
	start   time.Time
	tl      *os.File
	rnd     *rand.Rand
	totals  map[string]map[string]string // node.inc.domain.boot.role -> last stat fields
	gaps    int
	viol    map[string]int
	violEx  map[string][]string
	warn    map[string]int
	faults  map[string]int
	quietOK int
	quietNG int

	checking    bool // inside the second half of a quiet window
	window      int64
	windowNodes map[*node]bool
	lastQuietAt time.Time
	memPeakMax  uint64
	meshBad     time.Time
	meshChange  time.Time
	faultBusy   bool
	stopping    bool
}

type listFlag []string

func (l *listFlag) String() string     { return strings.Join(*l, ",") }
func (l *listFlag) Set(v string) error { *l = append(*l, v); return nil }

func main() {
	var c config
	var faults string
	var sets, extra listFlag
	flag.StringVar(&c.bin, "bin", "build/gogo-server", "gogo-server binary")
	flag.StringVar(&c.image, "image", "build/peersoak.ggb", "soak application image (tools/peersoak/app, built with gogo build: target host)")
	flag.StringVar(&c.out, "out", "", "output directory (default /tmp/gogo-soak-<time>)")
	flag.DurationVar(&c.duration, "duration", 10*time.Minute, "load duration")
	flag.IntVar(&c.nodes, "nodes", 4, "permanent processes (node 0 is the long-lived bootstrap seed)")
	flag.IntVar(&c.transient, "transient", 1, "processes that repeatedly join and leave")
	flag.IntVar(&c.domains, "domains", 3, "VM domains per process; the last one is the slow consumer")
	flag.IntVar(&c.statsMs, "stats-ms", 1000, "gogo-server --stats-ms")
	flag.IntVar(&c.memoryMB, "memory-mb", 32, "gogo-server --memory-mb per domain")
	flag.IntVar(&c.slowCPU, "slow-cpu", 20, "--cpu-limit percent of the slow domain (0: none)")
	flag.DurationVar(&c.quietPeriod, "quiet-period", 5*time.Minute, "wall-clock period of quiet windows")
	flag.DurationVar(&c.quiet, "quiet", 20*time.Second, "quiet window length (load paused; idle invariants checked)")
	flag.DurationVar(&c.faultEvery, "fault-every", 40*time.Second, "mean interval between faults")
	flag.StringVar(&faults, "faults", "hup,kill,term,join", "enabled faults")
	flag.DurationVar(&c.warmup, "warmup", 10*time.Minute, "process age before its RSS baseline")
	flag.IntVar(&c.rssGrowthMB, "rss-growth-mb", 48, "allowed RSS growth over the baseline (plus -rss-growth-pct)")
	flag.IntVar(&c.rssGrowthPct, "rss-growth-pct", 25, "allowed RSS growth over the baseline, percent")
	flag.IntVar(&c.rssMaxMB, "rss-max-mb", 600, "hard per-process RSS limit")
	flag.DurationVar(&c.stall, "stall", 60*time.Second, "longest allowed per-domain progress gap during load")
	flag.DurationVar(&c.mesh, "mesh", 45*time.Second, "time after a membership change by which the mesh must be full")
	flag.BoolVar(&c.san, "san", false, "binary built with sanitizers: relaxed RSS limits, sanitizer environment")
	flag.Int64Var(&c.seed, "seed", 0, "random seed (0: time)")
	flag.IntVar(&c.appDrainMs, "app-drain-ms", 5000, "peer file app-drain-ms")
	flag.IntVar(&c.drainMs, "drain-ms", 2000, "peer file drain-ms")
	flag.BoolVar(&c.fs, "fs", false, "give every domain /flash on a directory under -out (--fs) and run the gogo/fs load role")
	flag.Var(&sets, "set", "extra soak.KEY=VALUE application setting for every domain (repeatable)")
	flag.Var(&extra, "arg", "extra gogo-server argument (repeatable)")
	ioThreads := flag.Int("io-threads", 0, "gogo-server --io-threads for every process (I/O shards; 0: the default)")
	flag.Parse()
	c.appSettings, c.extraArgs = sets, extra
	if *ioThreads > 0 {
		c.extraArgs = append(c.extraArgs, "--io-threads", strconv.Itoa(*ioThreads))
	}
	c.faults = map[string]bool{}
	for _, f := range strings.Split(faults, ",") {
		if f = strings.TrimSpace(f); f != "" && f != "none" {
			c.faults[f] = true
		}
	}
	if c.out == "" {
		c.out = "/tmp/gogo-soak-" + time.Now().Format("20060102-150405")
	}
	if c.seed == 0 {
		c.seed = time.Now().UnixNano()
	}
	if c.san {
		c.rssMaxMB *= 4
		c.rssGrowthMB *= 4
	}
	for _, p := range []*string{&c.bin, &c.image} {
		abs, err := filepath.Abs(*p)
		if err != nil {
			fatal(err)
		}
		*p = abs
	}
	if c.nodes < 2 || c.domains < 1 || c.domains > 32 {
		fatal(fmt.Errorf("need -nodes >= 2 and 1 <= -domains <= 32"))
	}
	s := &soak{cfg: c, rnd: rand.New(rand.NewSource(c.seed)), totals: map[string]map[string]string{},
		viol: map[string]int{}, violEx: map[string][]string{}, warn: map[string]int{}, faults: map[string]int{}}
	if err := s.setup(); err != nil {
		fatal(err)
	}
	os.Exit(s.run())
}

func fatal(err error) {
	fmt.Fprintln(os.Stderr, "peersoak:", err)
	os.Exit(2)
}

func freePort() (int, error) {
	l, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		return 0, err
	}
	defer l.Close()
	return l.Addr().(*net.TCPAddr).Port, nil
}

// fsDir is node n's /flash of domain d (-fs): it outlives the node's
// incarnations, so a restarted domain finds what the last one synced.
func (s *soak) fsDir(n *node, d int) string {
	return filepath.Join(s.cfg.out, "fs", n.name(), fmt.Sprintf("d%d", d))
}

// settings returns the application settings of domain d.
func (s *soak) settings(d int) []string {
	out := []string{
		fmt.Sprintf("soak.quiet_period_ms=%d", s.cfg.quietPeriod.Milliseconds()),
		fmt.Sprintf("soak.quiet_ms=%d", s.cfg.quiet.Milliseconds()),
	}
	if d == s.cfg.domains && d > 1 {
		out = append(out, "soak.slow=1", "soak.callers=1")
	}
	if s.cfg.fs {
		out = append(out, "soak.fs=1")
	}
	return append(out, s.cfg.appSettings...)
}

func (s *soak) setup() error {
	c := s.cfg
	for _, d := range []string{c.out, filepath.Join(c.out, "nodes"), filepath.Join(c.out, "state")} {
		if err := os.MkdirAll(d, 0700); err != nil {
			return err
		}
	}
	tl, err := os.Create(filepath.Join(c.out, "timeline.jsonl"))
	if err != nil {
		return err
	}
	s.tl = tl
	lifetime := c.duration + 72*time.Hour
	ca, err := newClusterCA(filepath.Join(c.out, "state"), lifetime)
	if err != nil {
		return err
	}
	cluster := strings.Repeat("5a", 16)
	total := c.nodes + c.transient
	ports := make([]int, total)
	for i := range ports {
		if ports[i], err = freePort(); err != nil {
			return err
		}
	}
	for i := 0; i < total; i++ {
		n := &node{idx: i, id: fmt.Sprintf("%032x", 0x50a0+i), port: ports[i], transient: i >= c.nodes,
			budgetPeak: map[string]uint64{}}
		state := filepath.Join(c.out, "state", n.name())
		if err := os.MkdirAll(state, 0700); err != nil {
			return err
		}
		for d := 1; c.fs && d <= c.domains; d++ {
			if err := os.MkdirAll(s.fsDir(n, d), 0700); err != nil {
				return err
			}
		}
		if err := os.WriteFile(filepath.Join(state, "peer.id"), []byte("gogo-peer-id-v1\n"+n.id+"\n"), 0600); err != nil {
			return err
		}
		security, err := ca.leaf(filepath.Join(c.out, "state"), n.id, cluster, lifetime)
		if err != nil {
			return err
		}
		conf := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\n", cluster, state, n.port, n.port)
		conf += security
		conf += fmt.Sprintf("peer-name=soak%d\nallow-peer-cidr=127.0.0.0/8\nmax-peers=16\nmax-pending=16\nmax-discovery=4\n", i)
		conf += fmt.Sprintf("discovery-ms=1000\nmember-ttl-ms=15000\ndrain-ms=%d\napp-drain-ms=%d\n", c.drainMs, c.appDrainMs)
		if i == 0 {
			conf += "discovery=bootstrap\n"
		} else {
			conf += fmt.Sprintf("discovery=join\nseed=127.0.0.1:%d\n", ports[0])
			if i != 1 {
				conf += fmt.Sprintf("seed=127.0.0.1:%d\n", ports[1])
			}
		}
		n.config = filepath.Join(c.out, "state", n.name()+".conf")
		if err := os.WriteFile(n.config, []byte(conf), 0600); err != nil {
			return err
		}
		s.nodes = append(s.nodes, n)
	}
	s.env = os.Environ()
	if c.san {
		leaks := "1"
		if runtime.GOOS == "darwin" {
			leaks = "0"
		}
		s.env = append(s.env, "ASAN_OPTIONS=detect_leaks="+leaks+":quarantine_size_mb=32:malloc_context_size=10",
			"UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
	}
	return nil
}

// event appends one timeline record; callers hold s.mu.
func (s *soak) event(kind string, n *node, fields map[string]any) {
	rec := map[string]any{"t": float64(time.Since(s.start).Milliseconds()) / 1000, "ts": time.Now().UTC().Format(time.RFC3339), "ev": kind}
	if n != nil {
		rec["node"], rec["inc"] = n.name(), n.inc
	}
	for k, v := range fields {
		rec[k] = v
	}
	data, _ := json.Marshal(rec)
	s.tl.Write(append(data, '\n'))
}

func (s *soak) violation(kind string, n *node, detail string) {
	s.viol[kind]++
	if len(s.violEx[kind]) < 5 {
		who := "-"
		if n != nil {
			who = fmt.Sprintf("%s.%d", n.name(), n.inc)
		}
		s.violEx[kind] = append(s.violEx[kind], who+" "+detail)
	}
	s.event("violation", n, map[string]any{"kind": kind, "detail": detail})
	fmt.Fprintf(os.Stderr, "%s VIOLATION %s %v %s\n", time.Now().Format("15:04:05"), kind, nodeName(n), detail)
}

func (s *soak) warning(kind string, n *node, detail string) {
	s.warn[kind]++
	s.event("warning", n, map[string]any{"kind": kind, "detail": detail})
}

func nodeName(n *node) string {
	if n == nil {
		return "-"
	}
	return fmt.Sprintf("%s.%d", n.name(), n.inc)
}

func (s *soak) alive() []*node {
	var out []*node
	for _, n := range s.nodes {
		if n.alive {
			out = append(out, n)
		}
	}
	return out
}

func (s *soak) run() int {
	s.start = time.Now()
	s.mu.Lock()
	s.event("start", nil, map[string]any{"config": fmt.Sprintf("%+v", s.cfg), "seed": s.cfg.seed, "pid": os.Getpid()})
	s.mu.Unlock()
	fmt.Fprintf(os.Stderr, "peersoak: out=%s duration=%s seed=%d\n", s.cfg.out, s.cfg.duration, s.cfg.seed)
	for i := 0; i < s.cfg.nodes; i++ {
		if err := s.startNode(s.nodes[i]); err != nil {
			fatal(err)
		}
		if i == 0 {
			time.Sleep(time.Second)
		}
	}
	s.mu.Lock()
	s.meshChange = time.Now()
	s.mu.Unlock()
	stop := make(chan os.Signal, 2)
	signal.Notify(stop, syscall.SIGINT, syscall.SIGTERM)
	tick := time.NewTicker(time.Second)
	defer tick.Stop()
	deadline := s.start.Add(s.cfg.duration)
	nextFault := time.Now().Add(s.cfg.faultEvery)
	lastSample, lastRSS := time.Time{}, time.Time{}
	interrupted := false
loop:
	for {
		select {
		case <-stop:
			interrupted = true
			break loop
		case now := <-tick.C:
			if now.After(deadline) {
				break loop
			}
			if now.Sub(lastRSS) >= 5*time.Second {
				lastRSS = now
				s.sampleRSS()
			}
			s.quietWindows(now)
			s.checkProgress(now)
			s.checkMesh(now)
			if now.Sub(lastSample) >= time.Minute {
				lastSample = now
				s.sample()
			}
			if len(s.cfg.faults) > 0 && now.After(nextFault) && s.faultAllowed(now) {
				s.mu.Lock()
				busy := s.faultBusy
				s.mu.Unlock()
				if !busy {
					s.fault()
					jitter := time.Duration(s.rnd.Int63n(int64(s.cfg.faultEvery)))
					nextFault = now.Add(s.cfg.faultEvery/2 + jitter)
				}
			}
		}
	}
	return s.finish(interrupted)
}

// quietStart returns the wall-clock start of the quiet window that follows
// or contains now, and whether now is inside it.
func (s *soak) quietPhase(now time.Time) (phase, period, quiet int64) {
	period, quiet = s.cfg.quietPeriod.Milliseconds(), s.cfg.quiet.Milliseconds()
	return now.UnixMilli() % period, period, quiet
}

// faultAllowed keeps faults (and their recovery) out of quiet windows.
func (s *soak) faultAllowed(now time.Time) bool {
	phase, period, quiet := s.quietPhase(now)
	guard := min(int64(45000), (period-quiet)/3)
	return phase < period-quiet-guard && phase > 5000
}

// quietWindows checks the idle invariants in the second half of each quiet
// window: every data budget node, queue and the blocking pool must be seen
// idle at least once by every process that lived through the whole window.
func (s *soak) quietWindows(now time.Time) {
	phase, period, quiet := s.quietPhase(now)
	index := now.UnixMilli() / period
	s.mu.Lock()
	defer s.mu.Unlock()
	inside := phase >= period-quiet/2
	if inside && !s.checking {
		s.checking, s.window = true, index
		s.windowNodes = map[*node]bool{}
		quietStart := now.Add(-time.Duration(phase-(period-quiet)) * time.Millisecond)
		for _, n := range s.alive() {
			if n.started.Before(quietStart) {
				s.windowNodes[n] = true
				n.zeroSeen = map[string]bool{}
			}
		}
		return
	}
	if !s.checking || (inside && index == s.window) {
		return
	}
	s.checking = false
	s.lastQuietAt = now
	for n := range s.windowNodes {
		if !n.alive || n.inc == 0 {
			continue
		}
		// The incarnation must be the same that entered the window.
		var missing []string
		want := []string{"queues", "blocking-pool", "budget:bridge.tx", "budget:net.rx", "budget:net.tx", "budget:process-minus-tls"}
		for d := 1; d <= s.cfg.domains; d++ {
			want = append(want, fmt.Sprintf("budget:domain.%d.rx", d))
		}
		for _, w := range want {
			if !n.zeroSeen[w] {
				missing = append(missing, w)
			}
		}
		n.rssQuiet = append(n.rssQuiet, n.rssKB)
		fields := map[string]any{"rss_kb": n.rssKB, "not_idle": missing}
		if len(missing) > 0 {
			s.quietNG++
			b := map[string]any{}
			for name, line := range n.budgets {
				b[name] = map[string]uint64{"used": line.used, "items": line.items}
			}
			fields["budgets"], fields["queue"] = b, n.queue
			s.violation("not-idle", n, strings.Join(missing, ","))
		} else {
			s.quietOK++
		}
		s.event("quiet_check", n, fields)
		s.checkRSSTrend(n)
	}
}

// checkRSSTrend compares quiet-window RSS with the incarnation's first
// quiet sample after warmup.
func (s *soak) checkRSSTrend(n *node) {
	if time.Since(n.started) < s.cfg.warmup || len(n.rssQuiet) == 0 {
		return
	}
	last := n.rssQuiet[len(n.rssQuiet)-1]
	n.rssTrend = append(n.rssTrend, [2]float64{time.Since(n.started).Hours(), float64(last)})
	if n.rssBase == 0 {
		n.rssBase = last
		s.event("rss_baseline", n, map[string]any{"rss_kb": last})
		return
	}
	limit := n.rssBase + n.rssBase*uint64(s.cfg.rssGrowthPct)/100 + uint64(s.cfg.rssGrowthMB)*1024
	if last > limit && !n.rssFlagged {
		n.rssFlagged = true
		s.violation("rss-growth", n, fmt.Sprintf("quiet rss %d KiB > baseline %d KiB + allowance (limit %d)", last, n.rssBase, limit))
	}
}

func (s *soak) sampleRSS() {
	s.mu.Lock()
	var pids []int
	var ns []*node
	for _, n := range s.alive() {
		pids = append(pids, n.cmd.Process.Pid)
		ns = append(ns, n)
	}
	s.mu.Unlock()
	values := make([]uint64, len(pids))
	for i, p := range pids {
		values[i] = rss(p)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	for i, n := range ns {
		if !n.alive || n.cmd.Process.Pid != pids[i] || values[i] == 0 {
			continue
		}
		n.rssKB = values[i]
		if values[i] > n.rssMaxKB {
			n.rssMaxKB = values[i]
		}
		if values[i] > uint64(s.cfg.rssMaxMB)*1024 && !n.rssFlagged {
			n.rssFlagged = true
			s.violation("rss-limit", n, fmt.Sprintf("rss %d KiB > %d MiB", values[i], s.cfg.rssMaxMB))
		}
	}
}

// checkProgress flags domains whose load made no progress for -stall
// during load phases, and stalled I/O owners.
func (s *soak) checkProgress(now time.Time) {
	s.mu.Lock()
	defer s.mu.Unlock()
	phase, period, quiet := s.quietPhase(now)
	if phase >= period-quiet {
		return
	}
	quietEnd := now.Add(-time.Duration(phase) * time.Millisecond)
	for _, n := range s.alive() {
		if now.Sub(n.started) < s.cfg.stall {
			continue
		}
		for d, ds := range n.domains {
			since := ds.lastProgress
			if quietEnd.After(since) {
				since = quietEnd
			}
			if now.Sub(since) > s.cfg.stall && !ds.stalled {
				ds.stalled = true
				s.violation("stall", n, fmt.Sprintf("domain %d boot %d: no completed operation for %s (state=%s lifecycle=%s)",
					d, ds.boot, now.Sub(ds.lastProgress).Round(time.Second), ds.state, ds.lifecycle))
			}
		}
		if now.Sub(n.probeAt) > 30*time.Second && !n.ioStalled {
			n.ioStalled = true
			s.violation("io-stall", n, fmt.Sprintf("io_probe_ack unchanged for %s", now.Sub(n.probeAt).Round(time.Second)))
		}
	}
}

// checkMesh requires a full mesh (every live process connected to every
// other) once membership has been stable for -mesh.
func (s *soak) checkMesh(now time.Time) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if now.Sub(s.meshChange) < s.cfg.mesh || s.faultBusy {
		s.meshBad = time.Time{}
		return
	}
	alive := s.alive()
	var bad []string
	for _, n := range alive {
		if n.active != len(alive)-1 {
			bad = append(bad, fmt.Sprintf("%s active=%d", n.name(), n.active))
		}
	}
	if len(bad) == 0 {
		s.meshBad = time.Time{}
		return
	}
	if s.meshBad.IsZero() {
		s.meshBad = now
		return
	}
	if now.Sub(s.meshBad) > 15*time.Second {
		s.violation("mesh", nil, fmt.Sprintf("want %d connections each: %s", len(alive)-1, strings.Join(bad, " ")))
		s.meshBad = time.Time{}
		s.meshChange = now
	}
}

// sample writes a per-process snapshot to the timeline.
func (s *soak) sample() {
	s.mu.Lock()
	defer s.mu.Unlock()
	for _, n := range s.alive() {
		ops := map[string]uint64{}
		doms := map[string]any{}
		for d, ds := range n.domains {
			var sum uint64
			for _, v := range ds.ops {
				sum += v
			}
			ops[fmt.Sprint(d)] = sum
			doms[fmt.Sprint(d)] = map[string]any{"boot": ds.boot, "mem_peak": ds.memPeak, "lifecycle": ds.lifecycle}
		}
		peaks := map[string]uint64{}
		for name, b := range n.budgets {
			peaks[name] = b.peak
		}
		s.event("sample", n, map[string]any{"rss_kb": n.rssKB, "uptime_s": int(time.Since(n.started).Seconds()),
			"active": n.active, "members": n.discovery["members"], "discovery": n.discovery["discovery"],
			"ops": ops, "domains": doms, "budget_peak": peaks, "queue": n.queue, "blocking": n.blocking})
	}
}

// fault injects one randomly chosen enabled fault. Recovery runs in a
// goroutine; only one fault is in progress at a time.
func (s *soak) fault() {
	var kinds []string
	for k := range s.cfg.faults {
		kinds = append(kinds, k)
	}
	sort.Strings(kinds)
	kind := kinds[s.rnd.Intn(len(kinds))]
	s.mu.Lock()
	var victims []*node
	for _, n := range s.nodes {
		switch kind {
		case "hup":
			if n.alive {
				victims = append(victims, n)
			}
		case "kill", "term":
			// Node 0 is the long-lived process for the memory trend.
			if n.alive && n.idx != 0 && !n.transient {
				victims = append(victims, n)
			}
		case "join":
			if n.transient {
				victims = append(victims, n)
			}
		}
	}
	if len(victims) == 0 {
		s.mu.Unlock()
		return
	}
	n := victims[s.rnd.Intn(len(victims))]
	s.faultBusy = true
	s.faults[kind]++
	pause := time.Duration(1000+s.rnd.Intn(3000)) * time.Millisecond
	s.event("fault", n, map[string]any{"kind": kind, "restart_after_ms": pause.Milliseconds()})
	s.mu.Unlock()
	done := func() {
		s.mu.Lock()
		s.faultBusy = false
		s.meshChange = time.Now()
		s.mu.Unlock()
	}
	switch kind {
	case "hup":
		s.mu.Lock()
		n.rebuildOK = 0
		s.mu.Unlock()
		s.signalNode(n, syscall.SIGHUP, "HUP")
		go func() {
			defer done()
			limit := time.Now().Add(time.Duration(s.cfg.domains)*time.Duration(2*s.cfg.appDrainMs+5000)*time.Millisecond + 10*time.Second)
			for time.Now().Before(limit) {
				time.Sleep(250 * time.Millisecond)
				s.mu.Lock()
				ok, alive := n.rebuildOK >= s.cfg.domains, n.alive
				s.mu.Unlock()
				if ok || !alive {
					return
				}
			}
			s.mu.Lock()
			s.violation("rebuild-timeout", n, fmt.Sprintf("%d of %d domains ready", n.rebuildOK, s.cfg.domains))
			s.mu.Unlock()
		}()
	case "kill", "term":
		sig, label := syscall.SIGKILL, "KILL"
		if kind == "term" {
			sig, label = syscall.SIGTERM, "TERM"
		}
		s.mu.Lock()
		exited := n.exited
		s.mu.Unlock()
		s.signalNode(n, sig, label)
		go func() {
			defer done()
			if !s.waitExit(n, exited, time.Duration(s.cfg.appDrainMs+s.cfg.drainMs)*time.Millisecond+15*time.Second) {
				return
			}
			time.Sleep(pause)
			s.restart(n)
		}()
	case "join":
		s.mu.Lock()
		alive, exited := n.alive, n.exited
		s.mu.Unlock()
		if alive {
			s.signalNode(n, syscall.SIGTERM, "TERM")
			go func() {
				defer done()
				s.waitExit(n, exited, time.Duration(s.cfg.appDrainMs+s.cfg.drainMs)*time.Millisecond+15*time.Second)
			}()
		} else {
			go func() {
				defer done()
				s.restart(n)
			}()
		}
	}
}

func (s *soak) waitExit(n *node, exited chan struct{}, limit time.Duration) bool {
	select {
	case <-exited:
		return true
	case <-time.After(limit):
		s.mu.Lock()
		s.violation("stop-timeout", n, fmt.Sprintf("still running %s after %s", n.signal, limit))
		s.mu.Unlock()
		s.signalNode(n, syscall.SIGKILL, "KILL")
		<-exited
		return true
	}
}

func (s *soak) restart(n *node) {
	s.mu.Lock()
	stopping := s.stopping
	s.mu.Unlock()
	if stopping {
		return
	}
	if err := s.startNode(n); err != nil {
		s.mu.Lock()
		s.violation("restart", n, err.Error())
		s.mu.Unlock()
	}
}

// finish stops faults, stops every process gracefully and writes the
// summary. It returns the exit status.
func (s *soak) finish(interrupted bool) int {
	s.mu.Lock()
	s.stopping = true
	s.event("stopping", nil, map[string]any{"interrupted": interrupted})
	s.mu.Unlock()
	for i := 0; i < 600; i++ {
		s.mu.Lock()
		busy := s.faultBusy
		s.mu.Unlock()
		if !busy {
			break
		}
		time.Sleep(100 * time.Millisecond)
	}
	s.sample()
	s.mu.Lock()
	var waits []chan struct{}
	var stopped []*node
	for _, n := range s.alive() {
		n.signal = "STOP"
		_ = n.cmd.Process.Signal(syscall.SIGTERM)
		waits = append(waits, n.exited)
		stopped = append(stopped, n)
	}
	s.mu.Unlock()
	for i, w := range waits {
		s.waitExit(stopped[i], w, time.Duration(s.cfg.appDrainMs+s.cfg.drainMs)*time.Millisecond+20*time.Second)
	}
	return s.summary(interrupted)
}

func (s *soak) summary(interrupted bool) int {
	s.mu.Lock()
	defer s.mu.Unlock()
	roles := map[string]map[string]uint64{}
	for key, f := range s.totals {
		role := key[strings.LastIndex(key, ".")+1:]
		for _, group := range []string{"call", "send"} {
			if strings.HasPrefix(role, group) {
				role = group
			}
		}
		if roles[role] == nil {
			roles[role] = map[string]uint64{}
		}
		for k, v := range f {
			if k != "role" && k != "maxms" && k != "streams" {
				roles[role][k] += u64(v)
			} else if k == "maxms" && u64(v) > roles[role]["maxms"] {
				roles[role]["maxms"] = u64(v)
			}
		}
	}
	nodes := []map[string]any{}
	for _, n := range s.nodes {
		nodes = append(nodes, map[string]any{"node": n.name(), "incarnations": n.inc, "rebuilds": n.rebuilds,
			"rss_max_kb": n.rssMaxKB, "rss_quiet_kb_last_incarnation": n.rssQuiet, "rss_baseline_kb": n.rssBase,
			"rss_slope_kb_per_hour": slope(n.rssTrend), "budget_peak": n.budgetPeak})
	}
	total := 0
	for _, v := range s.viol {
		total += v
	}
	sum := map[string]any{"out": s.cfg.out, "seed": s.cfg.seed, "elapsed_s": int(time.Since(s.start).Seconds()),
		"interrupted": interrupted, "violations": s.viol, "violation_examples": s.violEx, "warnings": s.warn,
		"faults": s.faults, "quiet_checks_ok": s.quietOK, "quiet_checks_failed": s.quietNG, "gaps": s.gaps,
		"ops": roles, "vm_mem_peak_max": s.memPeakMax, "nodes": nodes, "pass": total == 0}
	s.event("summary", nil, sum)
	data, _ := json.MarshalIndent(sum, "", "  ")
	os.WriteFile(filepath.Join(s.cfg.out, "summary.json"), append(data, '\n'), 0644)
	var b strings.Builder
	verdict := "PASS"
	if total > 0 {
		verdict = "FAIL"
	}
	fmt.Fprintf(&b, "peersoak %s: %s elapsed, %d violations, seed %d\n", verdict, time.Since(s.start).Round(time.Second), total, s.cfg.seed)
	fmt.Fprintf(&b, "faults: %v\nquiet checks: %d ok, %d failed; send gaps: %d; max VM mem_peak %d\n", s.faults, s.quietOK, s.quietNG, s.gaps, s.memPeakMax)
	var rk []string
	for r := range roles {
		rk = append(rk, r)
	}
	sort.Strings(rk)
	for _, r := range rk {
		var kk []string
		for k := range roles[r] {
			kk = append(kk, k)
		}
		sort.Strings(kk)
		fmt.Fprintf(&b, "  %-8s", r)
		for _, k := range kk {
			fmt.Fprintf(&b, " %s=%d", k, roles[r][k])
		}
		b.WriteString("\n")
	}
	for _, n := range s.nodes {
		q := n.rssQuiet
		if len(q) > 8 {
			q = append(append([]uint64{}, q[:4]...), q[len(q)-4:]...)
		}
		fmt.Fprintf(&b, "  %s: incarnations=%d rebuilds=%d rss_max=%dMiB quiet_rss_kb=%v (%d windows) slope_after_warmup=%.0fKiB/h\n",
			n.name(), n.inc, n.rebuilds, n.rssMaxKB/1024, q, len(n.rssQuiet), slope(n.rssTrend))
	}
	var vk []string
	for k := range s.viol {
		vk = append(vk, k)
	}
	sort.Strings(vk)
	for _, k := range vk {
		fmt.Fprintf(&b, "VIOLATION %s x%d\n", k, s.viol[k])
		for _, e := range s.violEx[k] {
			fmt.Fprintf(&b, "    %s\n", e)
		}
	}
	for k, v := range s.warn {
		fmt.Fprintf(&b, "warning %s x%d\n", k, v)
	}
	os.WriteFile(filepath.Join(s.cfg.out, "summary.txt"), []byte(b.String()), 0644)
	fmt.Fprint(os.Stderr, b.String())
	s.tl.Close()
	if total > 0 {
		return 1
	}
	return 0
}

// slope is the least-squares slope of (x, y) points, 0 for fewer than 3.
func slope(points [][2]float64) float64 {
	if len(points) < 3 {
		return 0
	}
	var sx, sy, sxx, sxy float64
	for _, p := range points {
		sx, sy, sxx, sxy = sx+p[0], sy+p[1], sxx+p[0]*p[0], sxy+p[0]*p[1]
	}
	n := float64(len(points))
	d := n*sxx - sx*sx
	if d == 0 {
		return 0
	}
	return (n*sxy - sx*sy) / d
}
