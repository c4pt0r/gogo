package disttest

// Fault injection between peer processes in Linux network namespaces. It
// needs root and is skipped unless GOGO_PEER_NETNS=1; run it through
// tools/peer-netns-faults.sh, which also removes leftover namespaces.
// Every veth, bridge, netem qdisc and iptables rule is created inside
// namespaces named <GOGO_NETNS_PREFIX>t<n>-hub and -n<i>; the host's own interfaces,
// routes, firewall and qdiscs are never touched.
//
//	GOGO_PEER_NETNS=1               enable
//	GOGO_NETNS_PREFIX=gf12ab        namespace/interface prefix (4-6 chars)
//	GOGO_NETNS_REPEAT=3             runs of each scenario
//	GOGO_NETNS_ONLY=a,b             only these scenarios
//	GOGO_PEER_SERVER, GOGO_PEER_TLS_SERVER, GOGO_PEER_WORKER_IMAGE as usual

import (
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"os"
	"os/exec"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
)

type netLab struct {
	t      *testing.T
	prefix string
	hub    string
	nodes  []string // namespace of node i
	addrs  []string
}

var netnsSerial int

func netnsEnabled(t *testing.T) {
	t.Helper()
	if os.Getenv("GOGO_PEER_NETNS") != "1" {
		t.Skip("set GOGO_PEER_NETNS=1 (root, Linux); see tools/peer-netns-faults.sh")
	}
	if runtime.GOOS != "linux" || os.Geteuid() != 0 {
		t.Fatal("GOGO_PEER_NETNS needs root on Linux")
	}
	if os.Getenv("GOGO_PEER_SERVER") == "" || os.Getenv("GOGO_PEER_WORKER_IMAGE") == "" {
		t.Fatal("GOGO_PEER_SERVER and GOGO_PEER_WORKER_IMAGE required")
	}
}

func (l *netLab) sh(args ...string) string {
	l.t.Helper()
	out, err := exec.Command(args[0], args[1:]...).CombinedOutput()
	if err != nil {
		l.t.Fatalf("%s: %v\n%s", strings.Join(args, " "), err, out)
	}
	return string(out)
}

// in runs a command inside node i's namespace.
func (l *netLab) in(i int, args ...string) string {
	l.t.Helper()
	return l.sh(append([]string{"ip", "netns", "exec", l.nodes[i]}, args...)...)
}

// newNetLab creates n namespaces on one bridge (in its own hub namespace).
func newNetLab(t *testing.T, n int) *netLab {
	t.Helper()
	base := os.Getenv("GOGO_NETNS_PREFIX")
	if base == "" {
		var tag [2]byte
		rand.Read(tag[:])
		base = "g" + hex.EncodeToString(tag[:])
	}
	if !regexp.MustCompile(`^[a-z][a-z0-9]{3,5}$`).MatchString(base) {
		t.Fatal("GOGO_NETNS_PREFIX: 4-6 characters, a lowercase letter then [a-z0-9]")
	}
	netnsSerial++
	// tools/peer-netns-faults.sh removes exactly <base>t<n>-(hub|n<i>).
	prefix := fmt.Sprintf("%st%d", base, netnsSerial%100)
	l := &netLab{t: t, prefix: prefix, hub: prefix + "-hub"}
	t.Cleanup(func() { // after the processes (registered later, cleaned first)
		for _, ns := range append(append([]string{}, l.nodes...), l.hub) {
			exec.Command("ip", "netns", "del", ns).Run()
		}
	})
	l.sh("ip", "netns", "add", l.hub)
	l.sh("ip", "-n", l.hub, "link", "set", "lo", "up")
	l.sh("ip", "-n", l.hub, "link", "add", "br0", "type", "bridge")
	l.sh("ip", "-n", l.hub, "link", "set", "br0", "up")
	for i := 0; i < n; i++ {
		ns := fmt.Sprintf("%s-n%d", prefix, i)
		port := fmt.Sprintf("%sb%d", prefix, i)
		l.sh("ip", "netns", "add", ns)
		l.nodes = append(l.nodes, ns)
		l.addrs = append(l.addrs, fmt.Sprintf("10.231.%d.%d", netnsSerial%100, i+1))
		l.sh("ip", "-n", ns, "link", "set", "lo", "up")
		l.sh("ip", "-n", ns, "link", "add", "eth0", "type", "veth", "peer", "name", port, "netns", l.hub)
		l.sh("ip", "-n", l.hub, "link", "set", port, "master", "br0", "up")
		l.sh("ip", "-n", ns, "addr", "add", l.addrs[i]+"/24", "dev", "eth0")
		l.sh("ip", "-n", ns, "link", "set", "eth0", "up")
	}
	return l
}

func (l *netLab) hosts() []*mhHost {
	var hosts []*mhHost
	for i := range l.nodes {
		h := localHost(l.t, l.addrs[i])
		h.label, h.netns = l.nodes[i], l.nodes[i]
		hosts = append(hosts, h)
	}
	return hosts
}

// drop discards traffic from node i to node j (and j to i when both).
func (l *netLab) drop(i, j int, both bool) {
	l.in(i, "iptables", "-w", "-A", "OUTPUT", "-d", l.addrs[j], "-j", "DROP")
	if both {
		l.in(i, "iptables", "-w", "-A", "INPUT", "-s", l.addrs[j], "-j", "DROP")
	}
}

func (l *netLab) heal(i int) { l.in(i, "iptables", "-w", "-F") }

func (l *netLab) netem(i int, args ...string) {
	l.in(i, append([]string{"tc", "qdisc", "replace", "dev", "eth0", "root", "netem"}, args...)...)
}

func (l *netLab) clearNetem(i int) {
	exec.Command("ip", "netns", "exec", l.nodes[i], "tc", "qdisc", "del", "dev", "eth0", "root").Run()
}

// Fast failure detection so scenarios stay short; the documented bound for
// a silent peer is heartbeat-timeout-ms.
const netnsTiming = "heartbeat-ms=250\nheartbeat-timeout-ms=1500\nhandshake-ms=1000\nconnect-ms=1000\n"

func netnsRepeat() int {
	if n, err := strconv.Atoi(os.Getenv("GOGO_NETNS_REPEAT")); err == nil && n > 0 {
		return n
	}
	return 3
}

func faultArgs(target string, duration int, extra ...string) []string {
	args := []string{"--set", "1:test.mode=fault-client", "--set", "1:test.target=" + target,
		"--set", fmt.Sprintf("1:test.duration=%d", duration)}
	for _, e := range extra {
		args = append(args, "--set", "1:test."+e)
	}
	return args
}

// faultDone waits for a fault client's summary and checks the invariants
// every scenario shares (the program itself fails on stray/late messages,
// duplicate Downs, mismatched replies and replayed Sends).
func faultDone(t *testing.T, p *mhProc, limit time.Duration) map[string]int {
	t.Helper()
	waitPrefix(t, p, "[domain 1/1] fault done ", limit)
	sum := faultSummary(p, "done")
	if sum["other"] != 0 {
		t.Fatalf("%s: unexpected Call errors %v", p.name, sum)
	}
	if sum["downs"] > sum["sessions"] {
		t.Fatalf("%s: more Downs than monitored workers %v", p.name, sum)
	}
	return sum
}

func waitProgress(t *testing.T, p *mhProc, okAtLeast int) map[string]int {
	t.Helper()
	return waitStat(t, p, "ok", okAtLeast)
}

// waitStat waits until the fault client's progress reports key >= atLeast.
func waitStat(t *testing.T, p *mhProc, key string, atLeast int) map[string]int {
	t.Helper()
	deadline := time.Now().Add(20 * time.Second)
	for {
		if s := faultSummary(p, "progress"); s != nil && s[key] >= atLeast {
			return s
		}
		if time.Now().After(deadline) {
			t.Fatalf("%s: progress never reached %s>=%d\n%s", p.name, key, atLeast, strings.Join(p.output(), "\n"))
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func lastDiag(p *mhProc, key string) int {
	lines := strings.Split(p.diagnostics(), "\n")
	for i := len(lines) - 2; i >= 0; i-- {
		if strings.HasPrefix(lines[i], "server diag_summary ") || strings.HasPrefix(lines[i], "server queue_frames=") {
			for _, f := range strings.Fields(lines[i]) {
				if k, v, ok := strings.Cut(f, "="); ok && k == key {
					n, _ := strconv.Atoi(v)
					return n
				}
			}
		}
	}
	return -1
}

// waitActive waits up to limit for p's current peer connection count.
func waitActive(t *testing.T, p *mhProc, want int, limit time.Duration) {
	t.Helper()
	deadline := time.Now().Add(limit)
	for {
		lines := strings.Split(p.diagnostics(), "\n")
		for i := len(lines) - 2; i >= 0; i-- {
			var probe uint64
			var active int
			if n, _ := fmt.Sscanf(lines[i], "server io_probe_ack=%d active=%d", &probe, &active); n == 2 {
				if active == want {
					return
				}
				break
			}
		}
		if time.Now().After(deadline) {
			t.Fatalf("%s did not reach %d peer connections within %v\n%s", p.name, want, limit, p.diagnostics())
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func idleAll(t *testing.T, procs ...*mhProc) {
	t.Helper()
	for _, p := range procs {
		waitBudget(t, p.node, budgetIdle)
	}
}

func netnsServer(t *testing.T, tls bool) string {
	if tls {
		return os.Getenv("GOGO_PEER_TLS_SERVER")
	}
	return os.Getenv("GOGO_PEER_SERVER")
}

type netnsScenario struct {
	name string
	tls  bool
	run  func(t *testing.T, l *netLab, tls bool)
}

func TestPeerNetns(t *testing.T) {
	netnsEnabled(t)
	scenarios := []netnsScenario{
		{"partition-both", false, netnsPartition(true)},
		{"partition-oneway", false, netnsPartition(false)},
		{"partition-both-tls", true, netnsPartition(true)},
		{"latency-jitter-loss", false, netnsLatency},
		{"late-completions", false, netnsLate},
		{"reconnect-storm", false, netnsStorm},
		{"reconnect-storm-tls", true, netnsStorm},
		{"wrong-psk", false, netnsWrongCredentials("psk")},
		{"wrong-cluster", false, netnsWrongCredentials("cluster")},
		{"wrong-ca-tls", true, netnsWrongCredentials("ca")},
		{"wrong-cluster-tls", true, netnsWrongCredentials("cluster")},
		{"half-open-handshake", false, netnsHalfOpen},
		{"half-open-handshake-tls", true, netnsHalfOpen},
		{"slow-consumer", false, netnsSlowConsumer},
		{"kill9-restart", false, netnsKill},
		{"remote-oom", false, netnsOOM},
		{"shutdown-race", false, netnsShutdown},
		{"shutdown-race-tls", true, netnsShutdown},
	}
	only := os.Getenv("GOGO_NETNS_ONLY")
	for _, s := range scenarios {
		if only != "" && !strings.Contains(","+only+",", ","+s.name+",") {
			continue
		}
		for r := 0; r < netnsRepeat(); r++ {
			t.Run(fmt.Sprintf("%s/%d", s.name, r), func(t *testing.T) {
				if netnsServer(t, s.tls) == "" {
					t.Skip("GOGO_PEER_TLS_SERVER not set")
				}
				s.run(t, newNetLab(t, 4), s.tls)
			})
		}
	}
}

// netnsPartition: A(0)->B(1) and C(2)->A traffic; A and B are partitioned
// (both ways, or only A->B) for longer than the heartbeat timeout. A must
// detect it within the timeout, fail the pending Call/Monitor exactly once,
// keep serving C, reconnect after the heal and continue without replay.
func netnsPartition(both bool) func(t *testing.T, l *netLab, tls bool) {
	return func(t *testing.T, l *netLab, tls bool) {
		c := newCluster(t, l.hosts()[:3], tls, strings.Repeat("d1", 16), netnsTiming)
		b := c.start(t, 1)
		a := c.start(t, 0, faultArgs(c.ids[1], 9000)...)
		cc := c.start(t, 2, faultArgs(c.ids[0], 9000)...)
		waitProgress(t, a, 20)
		waitProgress(t, cc, 20)
		waitPeerConnections(t, a.node, 2)
		start := time.Now()
		l.drop(0, 1, both)
		waitPeerConnections(t, a.node, 1) // B is gone, C stays
		detect := time.Since(start)
		if detect > 1500*time.Millisecond+1500*time.Millisecond {
			t.Fatalf("partition detected after %v (heartbeat timeout 1.5 s)", detect)
		}
		time.Sleep(time.Second)
		before := faultSummary(a, "progress")
		l.heal(0)
		healed := time.Now()
		waitPeerConnections(t, a.node, 2)
		t.Logf("detected in %v, reconnected %v after heal", detect, time.Since(healed))
		sa, sc := faultDone(t, a, 30*time.Second), faultDone(t, cc, 30*time.Second)
		if sa["ok"] <= before["ok"] || sa["sessions"] < 2 || sa["noconn"]+sa["downs"] == 0 {
			t.Fatalf("A did not fail and recover: before heal %v, final %v", before, sa)
		}
		if sc["noconn"] != 0 || sc["sessions"] != 1 {
			t.Fatalf("C->A traffic was disturbed by the A-B partition: %v", sc)
		}
		t.Logf("A %v C %v", sa, sc)
		idleAll(t, a, b, cc)
		stopClean(t, a, b, cc)
	}
}

// netnsLatency: 40±20 ms delay with 1% loss on A and B. Traffic progresses;
// any fenced session recovers; buffers are released.
func netnsLatency(t *testing.T, l *netLab, tls bool) {
	c := newCluster(t, l.hosts()[:2], tls, strings.Repeat("d2", 16), netnsTiming)
	l.netem(0, "delay", "40ms", "20ms", "distribution", "normal", "loss", "1%")
	l.netem(1, "delay", "40ms", "20ms", "distribution", "normal", "loss", "1%")
	b := c.start(t, 1)
	a := c.start(t, 0, faultArgs(c.ids[1], 8000, "pad=512", "burst=2")...)
	sa := faultDone(t, a, 40*time.Second)
	if sa["ok"] < 10 {
		t.Fatalf("no progress under latency: %v", sa)
	}
	t.Logf("A %v", sa)
	l.clearNetem(0)
	l.clearNetem(1)
	idleAll(t, a, b)
	stopClean(t, a, b)
}

// netnsLate: Call timeouts (60 ms) shorter than the RTT (2x100 ms) make
// every reply late; the program fails on any reply reaching the mailbox.
// After the delay is removed Calls succeed again on the same session.
func netnsLate(t *testing.T, l *netLab, tls bool) {
	c := newCluster(t, l.hosts()[:2], tls, strings.Repeat("d3", 16), netnsTiming)
	b := c.start(t, 1, "--peer-diag", "all")
	a := c.start(t, 0, append(faultArgs(c.ids[1], 7000, "call-ms=60"), "--peer-diag", "all")...)
	waitProgress(t, a, 10)
	l.netem(1, "delay", "100ms")
	time.Sleep(3 * time.Second)
	mid := faultSummary(a, "progress")
	l.clearNetem(1)
	sa := faultDone(t, a, 30*time.Second)
	if sa["timeout"] < 5 || sa["ok"] <= mid["ok"] || sa["noconn"] != 0 {
		t.Fatalf("late completions: mid %v final %v", mid, sa)
	}
	waitLateReplies(t, a, 1)
	t.Logf("A mid %v final %v late_replies=%d", mid, sa, lastDiag(a, "late_replies"))
	idleAll(t, a, b)
	stopClean(t, a, b)
}

// netnsStorm: eight partitions longer than the heartbeat timeout with short
// heals, while C is killed and restarted three times. The mesh converges,
// traffic continues and nothing leaks.
func netnsStorm(t *testing.T, l *netLab, tls bool) {
	c := newCluster(t, l.hosts()[:3], tls, strings.Repeat("d4", 16), netnsTiming)
	b := c.start(t, 1)
	a := c.start(t, 0, faultArgs(c.ids[1], 60000)...)
	cc := c.start(t, 2)
	waitProgress(t, a, 10)
	for i := 0; i < 8; i++ {
		l.drop(0, 1, true)
		if i%3 == 0 {
			cc.signal(t, syscall.SIGKILL)
			cc.wait()
		}
		time.Sleep(1800 * time.Millisecond)
		l.heal(0)
		if i%3 == 0 {
			cc = c.start(t, 2)
		}
		time.Sleep(time.Duration(200+100*i) * time.Millisecond)
	}
	// Dial failures during the storm raise A's per-peer backoff up to its
	// 30 s cap (half to full cap with jitter), which bounds convergence.
	healed := time.Now()
	for _, p := range []*mhProc{a, b, cc} {
		waitActive(t, p, 2, 35*time.Second)
	}
	t.Logf("mesh converged %v after the storm", time.Since(healed))
	before := faultSummary(a, "progress")
	sa := faultDone(t, a, 70*time.Second)
	if sa["ok"] <= before["ok"] || sa["sessions"] < 2 {
		t.Fatalf("no recovery after storm: before %v final %v", before, sa)
	}
	t.Logf("A %v disconnected=%d", sa, lastDiag(a, "disconnected"))
	idleAll(t, a, b, cc)
	for _, p := range []*mhProc{a, b, cc} {
		if n := lastDiag(p, "pending"); n != 0 {
			t.Fatalf("%s: %d pending handshakes left", p.name, n)
		}
	}
	stopClean(t, a, b, cc)
}

// netnsWrongCredentials: C uses a wrong PSK, a certificate from another CA,
// or another cluster. It never forms a session; A-B traffic is unaffected.
func netnsWrongCredentials(kind string) func(t *testing.T, l *netLab, tls bool) {
	return func(t *testing.T, l *netLab, tls bool) {
		c := newCluster(t, l.hosts()[:3], tls, strings.Repeat("d5", 16), netnsTiming)
		config, err := os.ReadFile(c.configs[2])
		if err != nil {
			t.Fatal(err)
		}
		text := string(config)
		switch kind {
		case "psk":
			text = strings.Replace(text, "psk-file=", "psk-file="+c.hosts[2].write(t, "wrong-key", []byte(strings.Repeat("72", 32)+"\n"))+"\n#", 1)
		case "cluster":
			other := strings.Repeat("e5", 16)
			text = strings.Replace(text, "cluster="+strings.Repeat("d5", 16), "cluster="+other, 1)
			if tls {
				ca := newPeerTestCA(t, t.TempDir())
				text = replaceSecurity(text, c.hosts[2].credentials(t, ca, nil, c.ids[2], other))
			}
		case "ca":
			ca := newPeerTestCA(t, t.TempDir())
			text = replaceSecurity(text, c.hosts[2].credentials(t, ca, nil, c.ids[2], strings.Repeat("d5", 16)))
		}
		if err := os.WriteFile(c.configs[2], []byte(text), 0600); err != nil {
			t.Fatal(err)
		}
		b := c.start(t, 1)
		a := c.start(t, 0, faultArgs(c.ids[1], 5000)...)
		cc := c.start(t, 2, faultArgs(c.ids[0], 4000)...)
		sa, sc := faultDone(t, a, 30*time.Second), faultDone(t, cc, 30*time.Second)
		if sa["noconn"] != 0 || sa["ok"] < 20 || sc["ok"] != 0 || sc["resolve_errors"] == 0 {
			t.Fatalf("A %v C %v", sa, sc)
		}
		for _, p := range []*mhProc{a, b} {
			waitPeerConnections(t, p.node, 1)
		}
		waitPeerConnections(t, cc.node, 0)
		if lastDiag(cc, "authenticated") != 0 {
			t.Fatalf("C authenticated with wrong credentials\n%s", cc.diagnostics())
		}
		t.Logf("A %v C %v A diag dial_attempts=%d", sa, sc, lastDiag(a, "dial_attempts"))
		idleAll(t, a, b, cc)
		stopClean(t, a, b, cc)
	}
}

func replaceSecurity(config, security string) string {
	var kept []string
	for _, line := range strings.Split(config, "\n") {
		if !strings.HasPrefix(line, "security=") && !strings.HasPrefix(line, "tls-") {
			kept = append(kept, line)
		}
	}
	return strings.Join(kept, "\n") + "\n" + security
}

// netnsHalfOpen: from a fourth namespace, 40 connections to B send a few
// bytes (or nothing) and then stall past handshake-ms, exceeding
// max-pending=8. They time out or are refused; A-B traffic is unaffected and
// no pending handshake remains.
func netnsHalfOpen(t *testing.T, l *netLab, tls bool) {
	c := newCluster(t, l.hosts()[:2], tls, strings.Repeat("d6", 16), netnsTiming+"max-pending=8\n")
	b := c.start(t, 1)
	a := c.start(t, 0, faultArgs(c.ids[1], 7000)...)
	waitProgress(t, a, 10)
	script := fmt.Sprintf(`
import socket, time
socks = []
for i in range(40):
    try:
        s = socket.create_connection(("%s", %d), 2)
        if i %% 2:
            s.send(b"\x16\x03\x01")
        socks.append(s)
    except OSError:
        pass
time.sleep(3)
for s in socks:
    s.close()
print("opened", len(socks))
`, l.addrs[1], c.ports[1])
	out := l.in(3, "python3", "-c", script)
	sa := faultDone(t, a, 30*time.Second)
	if sa["noconn"] != 0 || sa["ok"] < 20 {
		t.Fatalf("existing session disturbed by half-open handshakes: %v", sa)
	}
	deadline := time.Now().Add(5 * time.Second)
	for lastDiag(b, "pending") != 0 {
		if time.Now().After(deadline) {
			t.Fatalf("pending handshakes remain\n%s", b.diagnostics())
		}
		time.Sleep(20 * time.Millisecond)
	}
	timeouts, refused := lastDiag(b, "pending_timeouts"), lastDiag(b, "accept_refused")
	if timeouts+refused == 0 {
		t.Fatalf("stalled handshakes neither timed out nor were refused\n%s", b.diagnostics())
	}
	t.Logf("%s; B pending_timeouts=%d accept_refused=%d; A %v", strings.TrimSpace(out), timeouts, refused, sa)
	idleAll(t, a, b)
	stopClean(t, a, b)
}

// netnsSlowConsumer: bursts of 200 x 2 KiB messages (more than one
// channel's 64-frame queue) to a worker that sleeps 20 ms per message, over
// a 4 Mbit/s link. Sends never block: the full channel fences the A-B
// session explicitly, its Call/Monitor fail once, nothing is replayed, every
// queue stays within its limit and C->A traffic continues.
func netnsSlowConsumer(t *testing.T, l *netLab, tls bool) {
	c := newCluster(t, l.hosts()[:3], tls, strings.Repeat("d7", 16), netnsTiming)
	l.netem(1, "rate", "4mbit")
	b := c.start(t, 1)
	a := c.start(t, 0, faultArgs(c.ids[1], 8000, "slow=1", "burst=200", "pad=2048", "call-ms=3000")...)
	cc := c.start(t, 2, faultArgs(c.ids[0], 8000)...)
	sa, sc := faultDone(t, a, 60*time.Second), faultDone(t, cc, 60*time.Second)
	if sc["noconn"] != 0 || sc["ok"] < 20 {
		t.Fatalf("C->A disturbed by A's saturated path to B: %v", sc)
	}
	if sa["noconn"] == 0 || sa["sessions"] < 2 || lastDiag(a, "fenced_full") == 0 {
		t.Fatalf("saturated channel was not fenced: %v fenced_full=%d", sa, lastDiag(a, "fenced_full"))
	}
	for _, p := range []*mhProc{a, b} {
		for name, fields := range budgetNodes(p.diagnostics()) {
			if fields["limit"] != "unlimited" {
				peak, _ := strconv.Atoi(fields["peak"])
				limit, _ := strconv.Atoi(fields["limit"])
				if peak > limit {
					t.Fatalf("%s: %s peak %d above limit %d", p.name, name, peak, limit)
				}
			}
		}
	}
	t.Logf("A %v fenced_full=%d credit_waiting=%d; C %v", sa, lastDiag(a, "fenced_full"), lastDiag(a, "credit_waiting"), sc)
	l.clearNetem(1)
	idleAll(t, a, b, cc)
	stopClean(t, a, b, cc)
}

// netnsKill: B is killed with SIGKILL three times during A's traffic and
// restarted with its persistent ID. Every kill fails the outstanding Call or
// Monitor once; A resolves the new instance and continues.
func netnsKill(t *testing.T, l *netLab, tls bool) {
	c := newCluster(t, l.hosts()[:3], tls, strings.Repeat("d8", 16), netnsTiming)
	b := c.start(t, 1)
	a := c.start(t, 0, faultArgs(c.ids[1], 12000, "burst=5", "pad=256")...)
	cc := c.start(t, 2, faultArgs(c.ids[0], 12000)...)
	for i := 0; i < 3; i++ {
		waitStat(t, a, "sessions", i+1) // reconnected to the previous instance
		waitStat(t, a, "ok", faultSummary(a, "progress")["ok"]+10)
		b.signal(t, syscall.SIGKILL)
		b.wait()
		time.Sleep(500 * time.Millisecond)
		b = c.start(t, 1)
	}
	sa, sc := faultDone(t, a, 40*time.Second), faultDone(t, cc, 40*time.Second)
	if sa["sessions"] < 4 || sa["downs"] < 3 || sc["noconn"] != 0 {
		t.Fatalf("A %v C %v", sa, sc)
	}
	t.Logf("A %v C %v", sa, sc)
	idleAll(t, a, b, cc)
	stopClean(t, a, b, cc)
}

// netnsOOM: a remote worker exhausts its VM memory (16 MiB). The client sees
// exactly one Down with the remote reason; the peer session stays up and
// traffic continues on a new worker.
func netnsOOM(t *testing.T, l *netLab, tls bool) {
	c := newCluster(t, l.hosts()[:2], tls, strings.Repeat("d9", 16), netnsTiming)
	b := c.start(t, 1, "--memory-mb", "16")
	a := c.start(t, 0, faultArgs(c.ids[1], 6000, "oom-after=20")...)
	line := waitPrefix(t, a, "[domain 1/1] fault oom down ", 30*time.Second)
	sa := faultDone(t, a, 30*time.Second)
	if sa["noconn"] != 0 || sa["sessions"] < 2 || sa["ok"] <= 20 {
		t.Fatalf("remote OOM: %s %v", line, sa)
	}
	waitPeerConnections(t, a.node, 1)
	t.Logf("%s; A %v", line, sa)
	idleAll(t, a, b)
	stopExpect(t, []string{"crashed: oom in "}, a, b)
}

// netnsShutdown: SIGTERM to B during bursts of traffic must finish within
// drain-ms plus scheduling slack, exit 0, and fail A's Calls/Monitors once;
// then A and C are stopped at the same instant while C->A traffic flows.
func netnsShutdown(t *testing.T, l *netLab, tls bool) {
	c := newCluster(t, l.hosts()[:3], tls, strings.Repeat("da", 16), netnsTiming+"drain-ms=1000\n")
	b := c.start(t, 1)
	a := c.start(t, 0, faultArgs(c.ids[1], 60000, "burst=20", "pad=1024")...)
	cc := c.start(t, 2, faultArgs(c.ids[0], 60000, "burst=20", "pad=1024")...)
	waitProgress(t, a, 20)
	waitProgress(t, cc, 20)
	start := time.Now()
	stopClean(t, b)
	if d := time.Since(start); d > 4*time.Second {
		t.Fatalf("B took %v to stop (drain-ms=1000)", d)
	}
	deadline := time.Now().Add(10 * time.Second)
	for s := faultSummary(a, "progress"); s == nil || s["noconn"]+s["downs"] == 0; s = faultSummary(a, "progress") {
		if time.Now().After(deadline) {
			t.Fatalf("A never observed B's shutdown: %v", s)
		}
		time.Sleep(20 * time.Millisecond)
	}
	before := faultSummary(cc, "progress")
	waitProgress(t, cc, before["ok"]+10)
	start = time.Now()
	a.signal(t, syscall.SIGTERM)
	cc.signal(t, syscall.SIGTERM)
	for _, p := range []*mhProc{a, cc} {
		p.wait()
		if p.err != nil || strings.Contains(p.errs, "crashed") || strings.Contains(strings.Join(p.output(), "\n"), "FAIL") {
			t.Fatalf("%s concurrent shutdown: %v\n%s", p.name, p.err, p.errs)
		}
	}
	if d := time.Since(start); d > 5*time.Second {
		t.Fatalf("A/C took %v to stop", d)
	}
}
