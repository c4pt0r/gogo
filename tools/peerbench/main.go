// peerbench runs the gogo-server peer-mode performance matrix (work package 11) and
// writes JSONL. The load generator is a gogo program running inside the
// measured processes (runtime/server/bench/peer); this driver configures
// and starts the processes (locally, or on a LAN host over ssh), samples
// per-thread CPU and RSS around the measurement window, keeps the last
// --stats-ms snapshot (budget peaks/queue watermarks/frame counters) and
// merges the latency histograms. Run from the repository root after
// `make peer-bench`; see docs/plans/2026-11-30-peer-performance.md.
//
// Scaling measurements (docs/plans/2026-12-02-server-scaling-measurements.md)
// add: -matrix scale (topology fanin: one server, N client processes; mode
// send: Send rounds), -cpus (taskset per process), -args (extra gogo-server
// arguments), -extra-peers (unreachable static peers), -size, -env (e.g.
// LD_PRELOAD of `make mutexprof`), -io-threads and -server-args (the
// measured process only: I/O shards and their --io-cpu lists, scaling phase
// 3; threads io is their sum, io_max the busiest), and -probe, a command run against each
// process during the window (tools/peerbench/probe.sh: perf stat/trace/
// record, futex waits, mutexprof). Per-thread context switches are recorded
// on Linux. tools/peerbench/statsum.py, perftop.py and mutexprof/report.py
// turn the results into tables.
package main

import (
	"bufio"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"flag"
	"fmt"
	"io"
	"math/big"
	"net"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

// Host is where processes run: the local machine or an ssh alias.
type Host struct {
	Name   string // "local" or ssh destination
	Remote bool
	IP     string // address peers dial
	Dir    string // repository/tree root holding the build directory
	Build  string // build directory under Dir (make BUILD=...)
}

func (h *Host) run(script string) (string, error) {
	var cmd *exec.Cmd
	if h.Remote {
		cmd = exec.Command("ssh", h.Name, script)
	} else {
		cmd = exec.Command("sh", "-c", script)
	}
	b, err := cmd.CombinedOutput()
	return strings.TrimSpace(string(b)), err
}

func (h *Host) uptime() string { s, _ := h.run("uptime"); return s }

// Case is one cell of the matrix.
type Case struct {
	Name     string `json:"name"`
	Topo     string `json:"topology"` // cpu, self, local, loopback, lan
	Security string `json:"security"` // hmac, tls
	Workers  int    `json:"workers"`  // domains (= worker threads) per process
	Mode     string `json:"mode"`     // closed, open
	Conc     int    `json:"conc"`     // client Actors per client domain (open: in-flight cap)
	Rate     int    `json:"rate"`     // open: scheduled requests/s per client domain
	Size     int    `json:"size"`     // payload bytes
	Work     int    `json:"work"`     // server spin iterations per request
	MS       int    `json:"ms"`
	WarmMS   int    `json:"warm_ms"`
	// Procs splits the Workers domains of a cpu/self case over this many
	// processes (a process holds at most 32 domains); 0 means 1.
	Procs int `json:"procs,omitempty"`
	// Place pins domain threads (Linux, gogo-server --cpu/--numa); empty is
	// OS placement. cpu: the n-th domain of the case on CPU n-1;
	// numa-same: every domain on node 0; numa-split: client domains on
	// node 0, server domains on node 1; cpu-same / cpu-split: one CPU per
	// domain, clients on node 0 and servers on node 0 / node 1 (first CPUs
	// of each node's cpulist). I/O and blocking threads are never pinned.
	Place string `json:"place,omitempty"`
	// Batch (mode "send"): each client Actor sends Batch one-way messages,
	// then one Call that returns after the echo Actor has taken them all
	// (per-pair order); ops count every message, latency is per round.
	Batch int `json:"batch,omitempty"`
}

// Measurement options (scaling work, docs/plans/2026-12-02-server-scaling-measurements.md).
var (
	optCPUs       = map[string]string{} // process name (server, client, client2.., a, all) -> taskset CPU list
	optArgs       []string              // extra gogo-server arguments for every process
	optServerArgs []string              // extra arguments for the measured process: server, or a (local cases)
	optExtraPeers int                   // unreachable static peers added to every config (route table size)
	optProbe      string                // shell command run against each probed process during the window
	optProbeProcs = map[string]bool{}   // process names to probe (empty: all)
	optProbeDir   = "build/probes"
	optRep        int
	optEnv        []string // extra environment for gogo-server processes; {name}, {case}, {rep}
	optCase       string
)

type domainSpec struct {
	id       int
	settings []string
	place    []string // gogo-server arguments, e.g. --cpu 1:3
}

type proc struct {
	name, id string
	host     *Host
	ip       string // listen/advertise address
	port     int
	domains  []domainSpec
	dir      string // run directory on host
	cmd      *exec.Cmd
	pid      int
	mu       sync.Mutex
	ready    int
	readyAt  time.Time
	benches  []string
	errors   []string
	stats    map[string]string // last line per stats key
	stderr   strings.Builder
	exited   chan struct{}
	peakRSS  int64
}

func (p *proc) clients() int {
	n := 0
	for _, d := range p.domains {
		for _, s := range d.settings {
			if s == "bench.role=client" || s == "bench.role=cpu" {
				n++
			}
		}
	}
	return n
}

func statsKey(line string) string {
	f := strings.Fields(line)
	if len(f) < 2 || f[0] != "server" {
		return ""
	}
	if strings.HasPrefix(f[1], "budget") && len(f) > 2 {
		return f[1] + " " + f[2]
	}
	if strings.HasPrefix(f[1], "domain=") {
		return f[1]
	}
	k := f[1]
	if i := strings.IndexByte(k, '='); i >= 0 {
		k = k[:i]
	}
	return k
}

func (p *proc) consume(r io.Reader, stdout bool) {
	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 1<<20), 1<<24)
	for sc.Scan() {
		line := sc.Text()
		p.mu.Lock()
		switch {
		case !stdout && strings.HasPrefix(line, "PEERBENCH-PID "):
			p.pid, _ = strconv.Atoi(strings.TrimSpace(line[len("PEERBENCH-PID "):]))
		case strings.Contains(line, "] BENCH-READY"):
			p.ready++
			p.readyAt = time.Now()
		case strings.Contains(line, "] BENCH "):
			p.benches = append(p.benches, line[strings.Index(line, "BENCH ")+6:])
		case strings.Contains(line, "BENCH-ERROR") || strings.Contains(line, "crashed"):
			p.errors = append(p.errors, line)
		case !stdout && strings.HasPrefix(line, "server "):
			if k := statsKey(line); k != "" {
				p.stats[k] = line
			}
		}
		if !stdout && !strings.HasPrefix(line, "server ") && p.stderr.Len() < 1<<16 {
			p.stderr.WriteString(line + "\n")
		}
		p.mu.Unlock()
	}
}

// cpuList is the taskset list of a process: by its name, by its role
// ("client" covers client2, client3...), or "all".
func cpuList(name string) string {
	if l, ok := optCPUs[name]; ok {
		return l
	}
	if strings.HasPrefix(name, "client") {
		if l, ok := optCPUs["client"]; ok {
			return l
		}
	}
	return optCPUs["all"]
}

func shellQuote(s string) string { return "'" + strings.ReplaceAll(s, "'", `'\''`) + "'" }

func (p *proc) start(binary string, statsMS int) error {
	args := []string{"--peer-config", p.dir + "/peer.conf", "--workers", strconv.Itoa(len(p.domains)), "--stats-ms", strconv.Itoa(statsMS)}
	image := p.host.Dir + "/" + p.host.Build + "/peer-bench.ggb"
	for _, d := range p.domains {
		args = append(args, "--domain", fmt.Sprintf("%d:%s", d.id, image))
		for _, s := range d.settings {
			args = append(args, "--set", fmt.Sprintf("%d:%s", d.id, s))
		}
		args = append(args, d.place...)
	}
	args = append(args, optArgs...)
	if p.name == "server" || p.name == "a" {
		args = append(args, optServerArgs...)
	}
	bin := p.host.Dir + "/" + p.host.Build + "/" + binary
	if list := cpuList(p.name); list != "" {
		args = append([]string{"-c", list, bin}, args...)
		bin = "taskset"
	}
	if p.host.Remote {
		var q []string
		for _, a := range append([]string{bin}, args...) {
			q = append(q, shellQuote(a))
		}
		p.cmd = exec.Command("ssh", p.host.Name, "echo PEERBENCH-PID $$ >&2; exec "+strings.Join(q, " "))
	} else {
		p.cmd = exec.Command(bin, args...)
		if len(optEnv) > 0 {
			p.cmd.Env = os.Environ()
			for _, kv := range optEnv {
				kv = strings.NewReplacer("{name}", p.name, "{case}", optCase, "{rep}", strconv.Itoa(optRep)).Replace(kv)
				if k, v, ok := strings.Cut(kv, "="); ok && k == "MUTEXPROF_DIR" {
					_ = os.MkdirAll(v, 0o755)
				}
				p.cmd.Env = append(p.cmd.Env, kv)
			}
		}
	}
	stdout, err := p.cmd.StdoutPipe()
	if err != nil {
		return err
	}
	stderr, err := p.cmd.StderrPipe()
	if err != nil {
		return err
	}
	p.stats = map[string]string{}
	p.exited = make(chan struct{})
	if err := p.cmd.Start(); err != nil {
		return err
	}
	if !p.host.Remote {
		p.pid = p.cmd.Process.Pid
	}
	var wg sync.WaitGroup
	wg.Add(2)
	go func() { defer wg.Done(); p.consume(stdout, true) }()
	go func() { defer wg.Done(); p.consume(stderr, false) }()
	go func() {
		wg.Wait()
		_ = p.cmd.Wait()
		if !p.host.Remote && p.cmd.ProcessState != nil {
			if ru, ok := p.cmd.ProcessState.SysUsage().(*syscall.Rusage); ok {
				p.peakRSS = int64(ru.Maxrss)
				if runtime.GOOS == "linux" {
					p.peakRSS *= 1024
				}
			}
		}
		close(p.exited)
	}()
	return nil
}

func parseThreadLines(text, mainName string) map[string]float64 {
	out := map[string]float64{}
	for _, line := range strings.Split(text, "\n") {
		f := strings.Fields(line)
		if len(f) != 2 {
			continue
		}
		ns, err := strconv.ParseFloat(f[1], 64)
		if err != nil {
			continue
		}
		name := f[0]
		if name == mainName {
			name = "main"
		}
		out[name] += ns / 1e9
	}
	return out
}

func parseRSS(status, key string) int64 {
	for _, line := range strings.Split(status, "\n") {
		f := strings.Fields(line)
		if len(f) == 3 && f[0] == key {
			n, _ := strconv.ParseInt(f[1], 10, 64)
			return n * 1024
		}
	}
	return -1
}

func (p *proc) threads() map[string]float64 {
	p.mu.Lock()
	pid := p.pid
	p.mu.Unlock()
	if pid == 0 {
		return nil
	}
	if p.host.Remote {
		s, err := p.host.run(fmt.Sprintf(`for t in /proc/%d/task/*; do echo "$(cat $t/comm) $(cut -d' ' -f1 $t/schedstat)"; done 2>/dev/null`, pid))
		if err != nil {
			return nil
		}
		return parseThreadLines(s, "gogo-server")
	}
	m, err := localThreads(pid)
	if err != nil {
		return nil
	}
	return m
}

func (p *proc) remoteHWM() int64 {
	s, err := p.host.run(fmt.Sprintf("cat /proc/%d/status", p.pid))
	if err != nil {
		return -1
	}
	return parseRSS(s, "VmHWM:")
}

func (p *proc) stop() {
	p.mu.Lock()
	pid := p.pid
	p.mu.Unlock()
	if p.host.Remote {
		if pid != 0 {
			_, _ = p.host.run(fmt.Sprintf("kill -TERM %d", pid))
		}
	} else if p.cmd.Process != nil {
		_ = p.cmd.Process.Signal(syscall.SIGTERM)
	}
	select {
	case <-p.exited:
	case <-time.After(15 * time.Second):
		if p.host.Remote && pid != 0 {
			_, _ = p.host.run(fmt.Sprintf("kill -KILL %d", pid))
		}
		_ = p.cmd.Process.Kill()
		<-p.exited
	}
}

// Histogram buckets of the fixture: exact below 32 us, then 16 per power of two.
func bucketUpper(i int) float64 {
	if i < 32 {
		return float64(i)
	}
	e := (i-32)/16 + 1
	v := (i-32)%16 + 16
	return float64(((v + 1) << e) - 1)
}

type hist map[int]uint64

func (h hist) add(s string) {
	for _, part := range strings.Split(s, ",") {
		kv := strings.SplitN(part, ":", 2)
		if len(kv) != 2 {
			continue
		}
		i, e1 := strconv.Atoi(kv[0])
		n, e2 := strconv.ParseUint(kv[1], 10, 64)
		if e1 == nil && e2 == nil {
			h[i] += n
		}
	}
}

func (h hist) quantile(q float64) float64 {
	var total uint64
	keys := make([]int, 0, len(h))
	for k, n := range h {
		total += n
		keys = append(keys, k)
	}
	if total == 0 {
		return 0
	}
	sort.Ints(keys)
	rank := uint64(q*float64(total) + 0.999999)
	var n uint64
	for _, k := range keys {
		n += h[k]
		if n >= rank {
			return bucketUpper(k)
		}
	}
	return bucketUpper(keys[len(keys)-1])
}

func fields(line string) map[string]string {
	m := map[string]string{}
	for _, f := range strings.Fields(line) {
		if i := strings.IndexByte(f, '='); i > 0 {
			m[f[:i]] = f[i+1:]
		}
	}
	return m
}

func num(s string) float64 { v, _ := strconv.ParseFloat(s, 64); return v }

// ---- configuration files ----

type ca struct {
	cert *x509.Certificate
	key  *ecdsa.PrivateKey
	der  []byte
}

func newCA() (*ca, error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return nil, err
	}
	t := &x509.Certificate{SerialNumber: big.NewInt(1), Subject: pkix.Name{CommonName: "peerbench CA"},
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(48 * time.Hour),
		IsCA: true, BasicConstraintsValid: true, KeyUsage: x509.KeyUsageCertSign | x509.KeyUsageCRLSign}
	der, err := x509.CreateCertificate(rand.Reader, t, t, &key.PublicKey, key)
	if err != nil {
		return nil, err
	}
	cert, err := x509.ParseCertificate(der)
	return &ca{cert, key, der}, err
}

func writePEM(path, kind string, der []byte) error {
	return os.WriteFile(path, pem.EncodeToMemory(&pem.Block{Type: kind, Bytes: der}), 0o600)
}

func (c *ca) leaf(stage, final, id, cluster string) (string, error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return "", err
	}
	u, _ := url.Parse("urn:gogo:peer:" + cluster + ":" + id)
	serial, _ := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 120))
	t := &x509.Certificate{SerialNumber: serial, Subject: pkix.Name{CommonName: "peerbench"},
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(48 * time.Hour),
		BasicConstraintsValid: true, KeyUsage: x509.KeyUsageDigitalSignature,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth, x509.ExtKeyUsageServerAuth}, URIs: []*url.URL{u}}
	der, err := x509.CreateCertificate(rand.Reader, t, c.cert, &key.PublicKey, c.key)
	if err != nil {
		return "", err
	}
	priv, err := x509.MarshalPKCS8PrivateKey(key)
	if err != nil {
		return "", err
	}
	if err := writePEM(filepath.Join(stage, "peer.pem"), "CERTIFICATE", der); err != nil {
		return "", err
	}
	if err := writePEM(filepath.Join(stage, "peer.key"), "PRIVATE KEY", priv); err != nil {
		return "", err
	}
	if err := writePEM(filepath.Join(stage, "ca.pem"), "CERTIFICATE", c.der); err != nil {
		return "", err
	}
	return fmt.Sprintf("security=mutual-tls\ntls-cert-file=%s/peer.pem\ntls-key-file=%s/peer.key\ntls-ca-file=%s/ca.pem\n", final, final, final), nil
}

var usedPorts = map[int]bool{}

var extraPorts []int

// extraPort is the address port of the n-th -extra-peers peer, the same in
// every process of a run (peer addresses must be distinct).
func extraPort(n int) int {
	for len(extraPorts) <= n {
		extraPorts = append(extraPorts, freePort())
	}
	return extraPorts[n]
}

// freePort returns a port the kernel just handed out, never the same one
// twice in a run (two peers of one case must not share an address).
func freePort() int {
	for i := 0; i < 100; i++ {
		l, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			break
		}
		port := l.Addr().(*net.TCPAddr).Port
		l.Close()
		if !usedPorts[port] {
			usedPorts[port] = true
			return port
		}
	}
	return 47000 + int(time.Now().UnixNano()%1000)
}

const cluster = "a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1"

// prepare writes each process's state dir and config (staged locally and
// copied for a remote host).
func prepare(procs []*proc, security, runID string) error {
	var authority *ca
	if security == "tls" {
		var err error
		if authority, err = newCA(); err != nil {
			return err
		}
	}
	for _, p := range procs {
		final := p.dir
		stage := final
		if p.host.Remote {
			stage = filepath.Join(os.TempDir(), "peerbench-stage-"+runID+"-"+p.name)
			final = p.dir
		}
		if err := os.MkdirAll(filepath.Join(stage, "state"), 0o700); err != nil {
			return err
		}
		_ = os.Chmod(stage, 0o700)
		_ = os.Chmod(filepath.Join(stage, "state"), 0o700)
		if err := os.WriteFile(filepath.Join(stage, "state", "peer.id"), []byte("gogo-peer-id-v1\n"+p.id+"\n"), 0o600); err != nil {
			return err
		}
		conf := fmt.Sprintf("cluster=%s\nstate-dir=%s/state\nlisten=%s:%d\nadvertise=%s:%d\ndrain-ms=1000\n",
			cluster, final, p.ip, p.port, p.ip, p.port)
		for _, q := range procs {
			// fanin: client processes know only the server.
			if q != p && (p.name == "server" || !strings.HasPrefix(q.name, "client")) {
				conf += fmt.Sprintf("peer=%s@%s:%d\n", q.id, q.ip, q.port)
			}
		}
		for n := 0; n < optExtraPeers; n++ {
			// Never reachable (a port just released, nothing listens):
			// only grows the route tables.
			conf += fmt.Sprintf("peer=%032x@127.0.0.1:%d\n", 0xee0000+n, extraPort(n))
		}
		if authority != nil {
			s, err := authority.leaf(stage, final, p.id, cluster)
			if err != nil {
				return err
			}
			conf += s
		} else {
			if err := os.WriteFile(filepath.Join(stage, "psk"), []byte(strings.Repeat("71", 32)+"\n"), 0o600); err != nil {
				return err
			}
			conf += "security=experimental-hmac\npsk-file=" + final + "/psk\n"
		}
		if err := os.WriteFile(filepath.Join(stage, "peer.conf"), []byte(conf), 0o600); err != nil {
			return err
		}
		if p.host.Remote {
			tar := exec.Command("sh", "-c", fmt.Sprintf("tar -C %s -cf - . | ssh %s 'rm -rf %s && mkdir -p %s && chmod 700 %s && tar -xf - -C %s'",
				shellQuote(stage), p.host.Name, final, final, final, final))
			if b, err := tar.CombinedOutput(); err != nil {
				return fmt.Errorf("copy config to %s: %v: %s", p.host.Name, err, b)
			}
			_ = os.RemoveAll(stage)
		}
	}
	return nil
}

// ---- running one case ----

func benchSettings(c Case, role string, extra ...string) []string {
	s := []string{"bench.role=" + role, "bench.ms=" + strconv.Itoa(c.MS), "bench.warm_ms=" + strconv.Itoa(c.WarmMS),
		"bench.conc=" + strconv.Itoa(c.Conc), "bench.mode=" + c.Mode, "bench.rate=" + strconv.Itoa(c.Rate),
		"bench.size=" + strconv.Itoa(c.Size), "bench.work=" + strconv.Itoa(c.Work), "bench.tag=" + c.Name,
		"bench.batch=" + strconv.Itoa(c.Batch)}
	return append(s, extra...)
}

// nodeCPUs lists the CPUs of each NUMA node in cpulist order (Linux sysfs).
func nodeCPUs() (map[int][]int, error) {
	out := map[int][]int{}
	for n := 0; ; n++ {
		b, err := os.ReadFile(fmt.Sprintf("/sys/devices/system/node/node%d/cpulist", n))
		if err != nil {
			if n == 0 {
				return nil, fmt.Errorf("no NUMA topology: %v", err)
			}
			return out, nil
		}
		for _, part := range strings.Split(strings.TrimSpace(string(b)), ",") {
			lo, hi, ok := strings.Cut(part, "-")
			a, err := strconv.Atoi(lo)
			if err != nil {
				return nil, err
			}
			z := a
			if ok {
				if z, err = strconv.Atoi(hi); err != nil {
					return nil, err
				}
			}
			for cpu := a; cpu <= z; cpu++ {
				out[n] = append(out[n], cpu)
			}
		}
	}
}

// placer returns the pinning arguments of the next domain of a case:
// seq counts every domain of the case, k counts domains of the same role,
// clients is the number of client domains.
func placer(place string, clients int) (func(id, seq, k int, server bool) ([]string, error), error) {
	if place == "" {
		return func(int, int, int, bool) ([]string, error) { return nil, nil }, nil
	}
	nodes, err := nodeCPUs()
	if err != nil && place != "cpu" {
		return nil, err
	}
	pick := func(node, k int) (int, error) {
		if k >= len(nodes[node]) {
			return 0, fmt.Errorf("placement %s: node %d has %d CPUs", place, node, len(nodes[node]))
		}
		return nodes[node][k], nil
	}
	return func(id, seq, k int, server bool) ([]string, error) {
		cpu := func(c int) []string { return []string{"--cpu", fmt.Sprintf("%d:%d", id, c)} }
		node := func(n int) []string { return []string{"--numa", fmt.Sprintf("%d:%d", id, n)} }
		switch place {
		case "cpu":
			return cpu(seq), nil
		case "numa-same":
			return node(0), nil
		case "numa-split":
			if server {
				return node(1), nil
			}
			return node(0), nil
		case "cpu-same", "cpu-split":
			n, at := 0, k
			if server {
				if place == "cpu-split" {
					n = 1
				} else {
					at = clients + k // servers after the clients on node 0
				}
			}
			c, err := pick(n, at)
			return cpu(c), err
		}
		return nil, fmt.Errorf("unknown placement %q", place)
	}, nil
}

func layout(c Case, local, remote *Host, runRoot func(*Host, string) string) ([]*proc, error) {
	ids := []string{fmt.Sprintf("%032x", 0x11), fmt.Sprintf("%032x", 0x22), fmt.Sprintf("%032x", 0x33), fmt.Sprintf("%032x", 0x44)}
	for n := 4; n < 40; n++ {
		ids = append(ids, fmt.Sprintf("%032x", 0x100+n))
	}
	mk := func(name, id string, h *Host) *proc {
		ip := h.IP
		if c.Topo != "lan" {
			ip = "127.0.0.1"
		}
		return &proc{name: name, id: id, host: h, ip: ip, port: freePort(), dir: runRoot(h, name)}
	}
	nclients := c.Workers
	if c.Topo == "local" {
		nclients = c.Workers / 2
	}
	place, err := placer(c.Place, nclients)
	if err != nil {
		return nil, err
	}
	seq, clients, servers := 0, 0, 0
	spec := func(id int, server bool, settings []string) (domainSpec, error) {
		k := clients
		if server {
			k = servers
			servers++
		} else {
			clients++
		}
		args, err := place(id, seq, k, server)
		seq++
		return domainSpec{id, settings, args}, err
	}
	w := c.Workers
	switch c.Topo {
	case "cpu", "self":
		procs := max(c.Procs, 1)
		if procs > len(ids) || w%procs != 0 {
			return nil, fmt.Errorf("%d workers do not split over %d processes", w, procs)
		}
		role := "cpu"
		if c.Topo == "self" {
			role = "client"
		}
		var out []*proc
		for n := 0; n < procs; n++ {
			p := mk(string(rune('a'+n)), ids[n], local)
			for i := 1; i <= w/procs; i++ {
				d, err := spec(i, false, benchSettings(c, role))
				if err != nil {
					return nil, err
				}
				p.domains = append(p.domains, d)
			}
			out = append(out, p)
		}
		return out, nil
	case "local":
		p := mk("a", ids[0], local)
		if w < 2 {
			return nil, fmt.Errorf("local topology needs >= 2 workers")
		}
		half := w / 2
		for i := 1; i <= w; i++ {
			settings := benchSettings(c, "server")
			if i <= half {
				settings = benchSettings(c, "client", "bench.domains="+strconv.Itoa(i+half))
			}
			d, err := spec(i, i > half, settings)
			if err != nil {
				return nil, err
			}
			p.domains = append(p.domains, d)
		}
		return []*proc{p}, nil
	case "loopback", "lan":
		serverHost := local
		if c.Topo == "lan" {
			if remote == nil {
				return nil, fmt.Errorf("lan topology needs -remote")
			}
			serverHost = remote
		}
		cl, sv := mk("client", ids[0], local), mk("server", ids[1], serverHost)
		for i := 1; i <= w; i++ {
			d, err := spec(i, false, benchSettings(c, "client", "bench.target="+ids[1], "bench.domains="+strconv.Itoa(i)))
			if err != nil {
				return nil, err
			}
			cl.domains = append(cl.domains, d)
			if d, err = spec(i, true, benchSettings(c, "server")); err != nil {
				return nil, err
			}
			sv.domains = append(sv.domains, d)
		}
		return []*proc{sv, cl}, nil
	case "fanin":
		// One server process with W server domains; Procs client processes
		// (each with its own I/O thread) hold the W client domains, client
		// domain i calling server domain i. Isolates the server's I/O path
		// from the load generator's.
		procs := max(c.Procs, 1)
		if w%procs != 0 || procs+1 > len(ids) {
			return nil, fmt.Errorf("%d workers do not split over %d client processes", w, procs)
		}
		sv := mk("server", ids[1], local)
		out := []*proc{sv}
		var cls []*proc
		for n := 0; n < procs; n++ {
			name := "client"
			if n > 0 {
				name = fmt.Sprintf("client%d", n+1)
			}
			id := ids[0]
			if n > 0 {
				id = ids[n+1]
			}
			cls = append(cls, mk(name, id, local))
		}
		for i := 1; i <= w; i++ {
			cl := cls[(i-1)%procs]
			d, err := spec(len(cl.domains)+1, false, benchSettings(c, "client", "bench.target="+ids[1], "bench.domains="+strconv.Itoa(i)))
			if err != nil {
				return nil, err
			}
			cl.domains = append(cl.domains, d)
			if d, err = spec(i, true, benchSettings(c, "server")); err != nil {
				return nil, err
			}
			sv.domains = append(sv.domains, d)
		}
		return append(out, cls...), nil
	}
	return nil, fmt.Errorf("unknown topology %q", c.Topo)
}

func diff(a, b map[string]float64) map[string]float64 {
	if a == nil || b == nil {
		return nil
	}
	out := map[string]float64{}
	for k, v := range b {
		out[k] = round3(v - a[k])
	}
	return out
}

func round3(v float64) float64 { return float64(int64(v*1000+0.5)) / 1000 }

func summarizeThreads(t map[string]float64) map[string]float64 {
	if t == nil {
		return nil
	}
	s := map[string]float64{}
	for k, v := range t {
		switch {
		case strings.HasPrefix(k, "gogo-d"):
			s["workers"] += v
		case strings.HasPrefix(k, "gogo-io"): // gogo-io, or gogo-io0.. with I/O shards
			s["io"] += v
			if v > s["io_max"] {
				s["io_max"] = v
			}
		case k == "main":
			s["main"] += v
		default:
			s["other"] += v
		}
		s["total"] += v
	}
	for k, v := range s {
		s[k] = round3(v)
	}
	return s
}

func statsRecord(p *proc) map[string]any {
	out := map[string]any{}
	budget := map[string]any{}
	for k, line := range p.stats {
		f := fields(line)
		switch {
		case strings.HasPrefix(k, "budget node="):
			budget[strings.TrimPrefix(k, "budget node=")] = map[string]string{"peak": f["peak"], "peak_items": f["peak_items"],
				"refused_data": f["refused_data"], "refused_control": f["refused_control"]}
		case strings.HasPrefix(k, "domain="):
			out[k] = map[string]string{"state": f["state"], "steps": f["steps"], "cpu_ns": f["cpu_ns"], "mem_peak": f["mem_peak"]}
		case k == "io_probe_ack" || k == "local_channels" || k == "queue_frames" || k == "budget_refusal":
			delete(f, "io_probe_ack")
			out[k] = f
		}
	}
	out["budget"] = budget
	return out
}

func runCase(c Case, local, remote *Host, runRoot func(*Host, string) string, statsMS int) (map[string]any, error) {
	procs, err := layout(c, local, remote, runRoot)
	if err != nil {
		return nil, err
	}
	runID := fmt.Sprintf("%d", time.Now().UnixNano())
	if err := prepare(procs, c.Security, runID); err != nil {
		return nil, err
	}
	binary := "gogo-server"
	if c.Security == "tls" {
		binary = "gogo-server"
	}
	hosts := map[string]*Host{local.Name: local}
	for _, p := range procs {
		hosts[p.host.Name] = p.host
	}
	loadBefore := map[string]string{}
	for n, h := range hosts {
		loadBefore[n] = h.uptime()
	}
	defer func() {
		for _, p := range procs {
			if p.cmd != nil && p.exited != nil {
				select {
				case <-p.exited:
				default:
					p.stop()
				}
			}
			if !p.host.Remote {
				_ = os.RemoveAll(p.dir)
			} else {
				_, _ = p.host.run("rm -rf " + p.dir)
			}
		}
	}()
	for _, p := range procs {
		if err := p.start(binary, statsMS); err != nil {
			return nil, err
		}
	}
	clients := 0
	for _, p := range procs {
		clients += p.clients()
	}
	limit := time.Now().Add(time.Duration(c.MS+c.WarmMS)*time.Millisecond + 60*time.Second)
	wait := func(cond func() bool) error {
		for !cond() {
			for _, p := range procs {
				p.mu.Lock()
				e := append([]string(nil), p.errors...)
				p.mu.Unlock()
				if len(e) > 0 {
					return fmt.Errorf("%s: %s", p.name, strings.Join(e, "; "))
				}
				select {
				case <-p.exited:
					p.mu.Lock()
					defer p.mu.Unlock()
					return fmt.Errorf("%s exited early: %s", p.name, p.stderr.String())
				default:
				}
			}
			if time.Now().After(limit) {
				return fmt.Errorf("case timed out")
			}
			time.Sleep(2 * time.Millisecond)
		}
		return nil
	}
	count := func(f func(p *proc) int) int {
		n := 0
		for _, p := range procs {
			p.mu.Lock()
			n += f(p)
			p.mu.Unlock()
		}
		return n
	}
	if err := wait(func() bool { return count(func(p *proc) int { return p.ready }) >= clients }); err != nil {
		return nil, err
	}
	var readyAt time.Time
	for _, p := range procs {
		if p.readyAt.After(readyAt) {
			readyAt = p.readyAt
		}
	}
	window := func(at time.Time) []map[string]float64 {
		time.Sleep(time.Until(at))
		out := make([]map[string]float64, len(procs))
		var wg sync.WaitGroup
		for i, p := range procs {
			wg.Add(1)
			go func() { defer wg.Done(); out[i] = p.threads() }()
		}
		wg.Wait()
		return out
	}
	switches := func() []map[string]float64 {
		out := make([]map[string]float64, len(procs))
		for i, p := range procs {
			if !p.host.Remote {
				p.mu.Lock()
				pid := p.pid
				p.mu.Unlock()
				out[i] = localSwitches(pid)
			}
		}
		return out
	}
	begin := window(readyAt.Add(time.Duration(20+c.WarmMS) * time.Millisecond))
	beginSw := switches()
	probes := startProbes(c, procs)
	end := window(readyAt.Add(time.Duration(20+c.WarmMS+c.MS) * time.Millisecond))
	endSw := switches()
	probeFiles := waitProbes(probes)
	if err := wait(func() bool { return count(func(p *proc) int { return len(p.benches) }) >= clients }); err != nil {
		return nil, err
	}
	// One more stats period so the last snapshot covers the whole run.
	time.Sleep(time.Duration(statsMS+50) * time.Millisecond)
	rss := make([]int64, len(procs))
	for i, p := range procs {
		if p.host.Remote {
			rss[i] = p.remoteHWM()
		}
	}
	for _, p := range procs {
		p.stop()
	}
	h := hist{}
	var attempted, ok, failed, timeouts, capped, ops float64
	var clockNs, late, lateSum, issued float64
	for _, p := range procs {
		for _, b := range p.benches {
			f := fields(b)
			h.add(f["hist"])
			attempted += num(f["attempted"])
			ok += num(f["ok"])
			failed += num(f["failed"])
			timeouts += num(f["timeouts"])
			capped += num(f["capped"])
			ops += num(f["ops"])
			clockNs = max(clockNs, num(f["clock_ns"]))
			late = max(late, num(f["pacer_late_us"]))
			lateSum += num(f["pacer_late_sum_us"])
			issued += num(f["pacer_issued"])
		}
	}
	secs := float64(c.MS) / 1000
	rec := map[string]any{"type": "result", "case": c, "utc": time.Now().UTC().Format(time.RFC3339),
		"attempted": attempted, "completed": ok, "failed": failed, "timeouts": timeouts, "capped": capped,
		"offered_per_second": round3(attempted / secs), "completed_per_second": round3(ok / secs),
		"cpu_ops_per_second": round3(ops / secs), "clock_read_ns": clockNs, "pacer_max_late_us": late, "pacer_mean_late_us": round3(lateSum / max(issued, 1)),
		"latency_us":  map[string]float64{"p50": h.quantile(0.5), "p99": h.quantile(0.99), "p999": h.quantile(0.999), "max": h.quantile(1)},
		"load_before": loadBefore, "transport_drops": nil}
	var procRecs []map[string]any
	var cpuTotal float64
	for i, p := range procs {
		threads := diff(begin[i], end[i])
		sum := summarizeThreads(threads)
		if sum != nil {
			cpuTotal += sum["total"]
		}
		peak := p.peakRSS
		if p.host.Remote {
			peak = rss[i]
		}
		procRecs = append(procRecs, map[string]any{"name": p.name, "host": p.host.Name, "domains": len(p.domains),
			"thread_cpu_s": threads, "cpu_s": sum, "peak_rss_bytes": peak, "stats": statsRecord(p),
			"thread_ctxsw": diff(beginSw[i], endSw[i]), "cpus": cpuList(p.name), "probe": probeFiles[p.name],
			"stderr": strings.TrimSpace(p.stderr.String())})
	}
	rec["processes"] = procRecs
	if ok > 0 {
		rec["cpu_us_per_completed"] = round3(cpuTotal * 1e6 / ok)
	}
	loadAfter := map[string]string{}
	for n, hh := range hosts {
		loadAfter[n] = hh.uptime()
	}
	rec["load_after"] = loadAfter
	return rec, nil
}

// ---- probes ----

type probeRun struct {
	name, path string
	cmd        *exec.Cmd
	done       chan struct{}
}

// startProbes runs -probe once per probed local process at the start of the
// measurement window. Placeholders: {pid} {name} {case} {rep} {ms} {sec}
// (window seconds, for "perf ... -- sleep {sec}"). Output goes to
// probe-dir/CASE-rREP-NAME.txt.
func startProbes(c Case, procs []*proc) []*probeRun {
	if optProbe == "" {
		return nil
	}
	_ = os.MkdirAll(optProbeDir, 0o755)
	var out []*probeRun
	for _, p := range procs {
		if p.host.Remote || (len(optProbeProcs) > 0 && !optProbeProcs[p.name]) {
			continue
		}
		p.mu.Lock()
		pid := p.pid
		p.mu.Unlock()
		path := filepath.Join(optProbeDir, fmt.Sprintf("%s-r%d-%s.txt", c.Name, optRep, p.name))
		script := strings.NewReplacer("{pid}", strconv.Itoa(pid), "{name}", p.name, "{case}", c.Name,
			"{rep}", strconv.Itoa(optRep), "{ms}", strconv.Itoa(c.MS), "{sec}", fmt.Sprintf("%.3f", float64(c.MS)/1000)).Replace(optProbe)
		f, err := os.Create(path)
		if err != nil {
			continue
		}
		cmd := exec.Command("sh", "-c", script)
		cmd.Stdout, cmd.Stderr = f, f
		r := &probeRun{name: p.name, path: path, cmd: cmd, done: make(chan struct{})}
		if err := cmd.Start(); err != nil {
			fmt.Fprintf(f, "probe start: %v\n", err)
			f.Close()
			continue
		}
		go func() { _ = cmd.Wait(); f.Close(); close(r.done) }()
		out = append(out, r)
	}
	return out
}

func waitProbes(runs []*probeRun) map[string]string {
	files := map[string]string{}
	for _, r := range runs {
		select {
		case <-r.done:
		case <-time.After(60 * time.Second):
			_ = r.cmd.Process.Kill()
			<-r.done
		}
		files[r.name] = r.path
	}
	return files
}

// ---- matrix ----

func matrix(name string, ms, warm int, lan bool) []Case {
	base := func(n, topo, sec string, w int, mode string, conc, rate int) Case {
		return Case{Name: n, Topo: topo, Security: sec, Workers: w, Mode: mode, Conc: conc, Rate: rate, Size: 64, MS: ms, WarmMS: warm}
	}
	var cs []Case
	ws := []int{1, 2, 4, 8, 16}
	add := func(c Case) { cs = append(cs, c) }
	switch name {
	case "smoke":
		add(base("cpu-w2", "cpu", "hmac", 2, "closed", 1, 0))
		add(base("local-w2-c1", "local", "hmac", 2, "closed", 1, 0))
		add(base("loop-hmac-w1-c1", "loopback", "hmac", 1, "closed", 1, 0))
		add(base("loop-tls-w1-c1", "loopback", "tls", 1, "closed", 1, 0))
		add(base("loop-hmac-w2-open", "loopback", "hmac", 2, "open", 32, 2000))
		if lan {
			add(base("lan-hmac-w1-c1", "lan", "hmac", 1, "closed", 1, 0))
		}
	case "full":
		for _, w := range ws {
			add(base(fmt.Sprintf("cpu-w%d", w), "cpu", "hmac", w, "closed", 1, 0))
		}
		for _, w := range ws {
			add(base(fmt.Sprintf("self-w%d-c4", w), "self", "hmac", w, "closed", 4, 0))
		}
		for _, w := range []int{2, 4, 8, 16} {
			add(base(fmt.Sprintf("local-w%d-c1", w), "local", "hmac", w, "closed", 1, 0))
			add(base(fmt.Sprintf("local-w%d-c16", w), "local", "hmac", w, "closed", 16, 0))
		}
		for _, sec := range []string{"hmac", "tls"} {
			for _, w := range ws {
				add(base(fmt.Sprintf("loop-%s-w%d-c1", sec, w), "loopback", sec, w, "closed", 1, 0))
				add(base(fmt.Sprintf("loop-%s-w%d-c16", sec, w), "loopback", sec, w, "closed", 16, 0))
			}
		}
		// Fixed arrival rate, mixed: 64 B echo plus server work, cap 64 in flight.
		for _, topo := range []string{"local", "loopback"} {
			for _, sec := range []string{"hmac", "tls"} {
				if topo == "local" && sec == "tls" {
					continue // no socket in the local path
				}
				for _, rate := range []int{1000, 5000, 20000} {
					c := base(fmt.Sprintf("open-%s-%s-w4-r%d", topo, sec, rate), topo, sec, 4, "open", 64, rate)
					c.Work = 200
					add(c)
				}
			}
		}
	case "numa":
		// A multi-socket Linux host: wide independent scaling (24 and 48
		// domains; 48 as two processes of 24) and pinned vs OS placement.
		suffix := func(place string) string {
			if place == "" {
				return ""
			}
			return "-" + place
		}
		for _, place := range []string{"", "cpu"} {
			for _, w := range []int{24, 48} {
				procs := w / 24
				c := base(fmt.Sprintf("cpu-w%d%s", w, suffix(place)), "cpu", "hmac", w, "closed", 1, 0)
				c.Procs, c.Place = procs, place
				add(c)
				c = base(fmt.Sprintf("self-w%d-c4%s", w, suffix(place)), "self", "hmac", w, "closed", 4, 0)
				c.Procs, c.Place = procs, place
				add(c)
			}
		}
		for _, place := range []string{"", "numa-same", "numa-split", "cpu-same", "cpu-split"} {
			for _, k := range []struct{ w, conc int }{{2, 1}, {2, 16}, {8, 16}} {
				c := base(fmt.Sprintf("local-w%d-c%d%s", k.w, k.conc, suffix(place)), "local", "hmac", k.w, "closed", k.conc, 0)
				c.Place = place
				add(c)
			}
		}
		for _, place := range []string{"", "numa-same", "numa-split"} {
			for _, k := range []struct {
				sec     string
				w, conc int
			}{{"hmac", 1, 1}, {"tls", 4, 16}} {
				c := base(fmt.Sprintf("loop-%s-w%d-c%d%s", k.sec, k.w, k.conc, suffix(place)), "loopback", k.sec, k.w, "closed", k.conc, 0)
				c.Place = place
				add(c)
			}
		}
	case "scale":
		// Scaling sweep (docs/plans/2026-12-02-server-scaling-measurements.md):
		// 1..16 of each thing, Call and Send, small and large payloads.
		for _, w := range ws {
			add(base(fmt.Sprintf("self-w%d-c4", w), "self", "hmac", w, "closed", 4, 0))
		}
		for _, w := range ws {
			// W client + W server domains in one process.
			add(base(fmt.Sprintf("local-p%d-c16", w), "local", "hmac", 2*w, "closed", 16, 0))
			add(base(fmt.Sprintf("local-p%d-c1", w), "local", "hmac", 2*w, "closed", 1, 0))
			c := base(fmt.Sprintf("local-p%d-send8", w), "local", "hmac", 2*w, "send", 4, 0)
			c.Batch = 8
			add(c)
		}
		for _, sec := range []string{"tls", "hmac"} {
			for _, w := range ws {
				add(base(fmt.Sprintf("loop-%s-w%d-c16", sec, w), "loopback", sec, w, "closed", 16, 0))
			}
		}
		for _, w := range ws {
			add(base(fmt.Sprintf("loop-tls-w%d-c1", w), "loopback", "tls", w, "closed", 1, 0))
			c := base(fmt.Sprintf("loop-tls-w%d-send8", w), "loopback", "tls", w, "send", 4, 0)
			c.Batch = 8
			add(c)
		}
		for _, w := range ws {
			// One client process per client domain: the server's I/O
			// thread is the only shared network path.
			c := base(fmt.Sprintf("fanin-tls-w%d-c16", w), "fanin", "tls", w, "closed", 16, 0)
			c.Procs = w
			add(c)
		}
		for _, size := range []int{64, 1024, 3800} {
			c := base(fmt.Sprintf("local-p4-c16-s%d", size), "local", "hmac", 8, "closed", 16, 0)
			c.Size = size
			add(c)
			c = base(fmt.Sprintf("loop-tls-w4-c16-s%d", size), "loopback", "tls", 4, "closed", 16, 0)
			c.Size = size
			add(c)
		}
	}
	if name == "full" {
		if lan {
			for _, sec := range []string{"hmac", "tls"} {
				for _, w := range []int{1, 4, 16} {
					add(base(fmt.Sprintf("lan-%s-w%d-c1", sec, w), "lan", sec, w, "closed", 1, 0))
					add(base(fmt.Sprintf("lan-%s-w%d-c16", sec, w), "lan", sec, w, "closed", 16, 0))
				}
				for _, rate := range []int{1000, 5000} {
					c := base(fmt.Sprintf("open-lan-%s-w4-r%d", sec, rate), "lan", sec, 4, "open", 64, rate)
					c.Work = 200
					add(c)
				}
			}
		}
	}
	return cs
}

func command(name string, args ...string) string {
	b, err := exec.Command(name, args...).Output()
	if err != nil {
		return "unavailable"
	}
	return strings.TrimSpace(string(b))
}

func fileHash(path string) string {
	b, err := os.ReadFile(path)
	if err != nil {
		return "unavailable"
	}
	s := sha256.Sum256(b)
	return hex.EncodeToString(s[:])
}

func hostEnv(h *Host) map[string]any {
	script := `uname -srm; (grep -m1 "model name" /proc/cpuinfo 2>/dev/null | cut -d: -f2 || true); sysctl -n machdep.cpu.brand_string 2>/dev/null || true; (nproc 2>/dev/null || sysctl -n hw.ncpu); cat ` + h.Dir + `/` + h.Build + `/.cflags 2>/dev/null; echo; sha256sum ` + h.Dir + `/` + h.Build + `/gogo-server 2>/dev/null || shasum -a 256 ` + h.Dir + `/` + h.Build + `/gogo-server; uptime`
	s, _ := h.run(script)
	return map[string]any{"type": "environment", "host": h.Name, "ip": h.IP, "dir": h.Dir, "probe": s}
}

func main() {
	matrixName := flag.String("matrix", "smoke", "smoke, full, numa (multi-socket Linux) or scale (scaling sweep)")
	only := flag.String("only", "", "comma-separated case-name prefixes to run (NAME$: exact)")
	out := flag.String("out", "build/peerbench.jsonl", "JSONL output (appended)")
	ms := flag.Int("ms", 3000, "measurement window per case (ms)")
	warm := flag.Int("warm", 1000, "warmup per case (ms)")
	reps := flag.Int("reps", 1, "repetitions per case")
	remoteName := flag.String("remote", "", "ssh host for lan cases (server side)")
	remoteDir := flag.String("remote-dir", "", "tree with build/ on the remote host")
	localIP := flag.String("local-ip", "127.0.0.1", "address of this host for peers")
	remoteIP := flag.String("remote-ip", "", "address of the remote host")
	statsMS := flag.Int("stats-ms", 500, "gogo-server --stats-ms")
	build := flag.String("build", "build", "build directory (make BUILD=...) on every host")
	summary := flag.Bool("summary", false, "print a markdown table of the JSONL files given as arguments and exit")
	cpus := flag.String("cpus", "", "taskset CPU lists per process, e.g. server=2-9,18-25;client=10-15 (names: server, client, client2.., a, all)")
	extraArgs := flag.String("args", "", "extra gogo-server arguments for every process (space separated), e.g. --limit bridge-tx-items=4096")
	ioThreads := flag.Int("io-threads", 0, "gogo-server --io-threads for the measured process (server, or a in local cases); 0: its default")
	serverArgs := flag.String("server-args", "", "extra gogo-server arguments for the measured process only, split at spaces without shell quoting, e.g. --io-cpu 0=2-3;1=4-5")
	flag.IntVar(&optExtraPeers, "extra-peers", 0, "add N unreachable static peers to every config (grows the bridge route table)")
	flag.StringVar(&optProbe, "probe", "", "shell command run against each probed process during the window; {pid} {name} {case} {rep} {ms} {sec}")
	probeProcs := flag.String("probe-procs", "", "comma-separated process names to probe (default: all local)")
	flag.StringVar(&optProbeDir, "probe-dir", optProbeDir, "directory for probe output")
	size := flag.Int("size", 0, "override the payload bytes of every case")
	envFlag := flag.String("env", "", "extra environment for local gogo-server processes, ;-separated K=V ({name} {case} {rep}), e.g. LD_PRELOAD=build/mutexprof.so;MUTEXPROF_DIR=build/mp/{name}")
	flag.Parse()
	if *cpus != "" {
		for _, kv := range strings.Split(*cpus, ";") {
			k, v, ok := strings.Cut(kv, "=")
			if !ok {
				fmt.Fprintln(os.Stderr, "bad -cpus entry", kv)
				os.Exit(2)
			}
			optCPUs[strings.TrimSpace(k)] = strings.TrimSpace(v)
		}
	}
	optArgs = strings.Fields(*extraArgs)
	optServerArgs = strings.Fields(*serverArgs)
	if *ioThreads > 0 {
		optServerArgs = append([]string{"--io-threads", strconv.Itoa(*ioThreads)}, optServerArgs...)
	}
	for _, kv := range strings.Split(*envFlag, ";") {
		if kv != "" {
			optEnv = append(optEnv, kv)
		}
	}
	for _, n := range strings.Split(*probeProcs, ",") {
		if n != "" {
			optProbeProcs[n] = true
		}
	}
	if *summary {
		if err := summarize(flag.Args(), os.Stdout); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		return
	}
	wd, _ := os.Getwd()
	local := &Host{Name: "local", IP: *localIP, Dir: wd, Build: *build}
	var remote *Host
	if *remoteName != "" {
		remote = &Host{Name: *remoteName, Remote: true, IP: *remoteIP, Dir: *remoteDir, Build: *build}
	}
	tmp, err := os.MkdirTemp("", "peerbench-")
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	defer os.RemoveAll(tmp)
	runRoot := func(h *Host, name string) string {
		if h.Remote {
			return h.Dir + "/run-" + name
		}
		return filepath.Join(tmp, name)
	}
	if err := os.MkdirAll(filepath.Dir(*out), 0o755); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	f, err := os.OpenFile(*out, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	defer f.Close()
	enc := json.NewEncoder(f)
	env := map[string]any{"type": "run", "schema": 1, "utc": time.Now().UTC().Format(time.RFC3339),
		"git_head": command("git", "rev-parse", "HEAD"), "git_status": command("git", "status", "--short"), "build": *build,
		"go": runtime.Version(), "image_sha256": fileHash(filepath.Join(*build, "peer-bench.ggb")), "matrix": *matrixName,
		"ms": *ms, "warm_ms": *warm, "reps": *reps, "stats_ms": *statsMS,
		"cpus": optCPUs, "args": optArgs, "server_args": optServerArgs, "io_threads": *ioThreads, "env": optEnv, "extra_peers": optExtraPeers, "probe": optProbe,
		"latency_note": "fixture histogram upper bounds: exact <32us, then 16 buckets per power of two (<=6.25%); includes about one server.clock_us read (clock_read_ns); open loop measures from ticket issue, pacer lateness separate",
		"load_note":    "closed: one Call in flight per client Actor; open: fixed arrival per client domain, conc = in-flight cap, latency from scheduled time, capped requests counted as failed"}
	_ = enc.Encode(env)
	_ = enc.Encode(hostEnv(local))
	if remote != nil {
		_ = enc.Encode(hostEnv(remote))
	}
	var prefixes []string
	if *only != "" {
		prefixes = strings.Split(*only, ",")
	}
	failures := 0
	for _, c := range matrix(*matrixName, *ms, *warm, remote != nil) {
		if *size > 0 {
			c.Size = *size
		}
		if prefixes != nil {
			match := false
			for _, p := range prefixes {
				if strings.HasPrefix(c.Name, p) || (strings.HasSuffix(p, "$") && c.Name == strings.TrimSuffix(p, "$")) {
					match = true
				}
			}
			if !match {
				continue
			}
		}
		for r := 0; r < *reps; r++ {
			optRep, optCase = r, c.Name
			rec, err := runCase(c, local, remote, runRoot, *statsMS)
			if err != nil {
				failures++
				_ = enc.Encode(map[string]any{"type": "error", "case": c, "rep": r, "error": err.Error()})
				fmt.Fprintf(os.Stderr, "%-28s rep %d ERROR %v\n", c.Name, r, err)
				continue
			}
			rec["rep"] = r
			_ = enc.Encode(rec)
			lat := rec["latency_us"].(map[string]float64)
			fmt.Fprintf(os.Stderr, "%-28s rep %d ok/s=%10.0f cpu_ops/s=%12.0f p50=%6.0f p99=%6.0f p999=%6.0f fail=%v cpu_us/op=%v\n",
				c.Name, r, rec["completed_per_second"], rec["cpu_ops_per_second"], lat["p50"], lat["p99"], lat["p999"], rec["failed"], rec["cpu_us_per_completed"])
		}
	}
	if failures > 0 {
		os.Exit(1)
	}
}
