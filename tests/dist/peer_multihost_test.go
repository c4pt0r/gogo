package disttest

// Peer scenarios over explicit hosts. Every scenario takes the hosts that run
// each process, so the same code runs on one machine in normal CI
// (TestPeerWorkersSemantics, TestPeerWorkersDomainRestart) and across two
// physical machines in TestPeerMultiHost when GOGO_PEER_REMOTE names an ssh
// host (see docs/plans/2026-11-30-peer-multihost-faults.md):
//
//	GOGO_PEER_REMOTE=workstation            ssh destination (BatchMode)
//	GOGO_PEER_REMOTE_ADDR=192.168.1.96      remote numeric IPv4 address
//	GOGO_PEER_LOCAL_ADDR=192.168.1.16       local numeric IPv4 address
//	GOGO_PEER_REMOTE_BUILD=/tmp/gogo-x/build  remote dir with gogopeer,
//	                                         gogopeer-tls and peer-worker.ggb
//	GOGO_PEER_REMOTE_EXEC="taskset -c 0-15"  optional command prefix for the
//	                                         remote processes (must exec)
//
// TestPeerThreeHost runs one process per physical host: this machine,
// GOGO_PEER_REMOTE and a second ssh host named by GOGO_PEER_REMOTE2 (with
// _ADDR, _BUILD and optional _EXEC like the first); see
// docs/plans/2026-11-30-peer-box1.md.

import (
	"bytes"
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

type mhHost struct {
	label  string
	remote string // ssh destination; empty for this machine
	addr   string
	build  string // remote build directory
	dir    string // working directory on that host
	local  string // local staging directory (certificates)
	netns  string // Linux network namespace for local processes (peer_netns_test.go)
	exec   string // command prefix for remote processes, e.g. "taskset -c 0-15"
}

type mhProc struct {
	*node
	host    *mhHost
	pidfile string
}

func localHost(t *testing.T, addr string) *mhHost {
	dir := t.TempDir()
	return &mhHost{label: "local", addr: addr, dir: dir, local: dir}
}

func remoteHost(t *testing.T) *mhHost { return remoteHostEnv(t, "GOGO_PEER_REMOTE") }

// remoteHostEnv is the ssh host named by the environment variables PREFIX,
// PREFIX_ADDR, PREFIX_BUILD and (optional) PREFIX_EXEC.
func remoteHostEnv(t *testing.T, prefix string) *mhHost {
	t.Helper()
	remote, addr, build := os.Getenv(prefix), os.Getenv(prefix+"_ADDR"), os.Getenv(prefix+"_BUILD")
	if remote == "" || addr == "" || build == "" {
		t.Skipf("set %s, %s_ADDR, %s_BUILD and GOGO_PEER_LOCAL_ADDR", prefix, prefix, prefix)
	}
	var tag [6]byte
	rand.Read(tag[:])
	h := &mhHost{label: remote, remote: remote, addr: addr, build: build, exec: os.Getenv(prefix + "_EXEC"),
		dir: "/tmp/gogo-mh-" + hex.EncodeToString(tag[:]), local: t.TempDir()}
	h.run(t, nil, "umask 077 && mkdir -p "+h.dir)
	t.Cleanup(func() {
		// Kill anything a failed scenario left behind, then remove state.
		exec.Command("ssh", "-o", "BatchMode=yes", h.remote,
			"for f in $(find "+h.dir+" -name '*.pid'); do kill -9 $(cat \"$f\") 2>/dev/null; done; rm -rf "+h.dir).Run()
	})
	return h
}

// sub returns a fresh working directory on each distinct host of hosts, so
// scenarios sharing a host never share state directories or credentials.
func sub(t *testing.T, hosts []*mhHost) []*mhHost {
	t.Helper()
	fresh := map[*mhHost]*mhHost{}
	out := make([]*mhHost, len(hosts))
	for i, h := range hosts {
		if fresh[h] == nil {
			var tag [4]byte
			rand.Read(tag[:])
			c := *h
			c.dir, c.local = h.dir+"/"+hex.EncodeToString(tag[:]), t.TempDir()
			if h.remote != "" {
				c.run(t, nil, "umask 077 && mkdir "+shellQuote(c.dir))
			} else {
				c.dir = c.local
			}
			fresh[h] = &c
		}
		out[i] = fresh[h]
	}
	return out
}

func shellQuote(s string) string { return "'" + strings.ReplaceAll(s, "'", `'\''`) + "'" }

func (h *mhHost) run(t *testing.T, stdin []byte, script string) []byte {
	t.Helper()
	cmd := exec.Command("ssh", "-o", "BatchMode=yes", h.remote, script)
	if stdin != nil {
		cmd.Stdin = bytes.NewReader(stdin)
	}
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("%s: %s: %v\n%s", h.remote, script, err, out)
	}
	return out
}

func (h *mhHost) binary(tls bool) string {
	name, env := "gogopeer", "GOGO_PEER_SERVER"
	if tls {
		name, env = "gogopeer-tls", "GOGO_PEER_TLS_SERVER"
	}
	if h.remote != "" {
		return h.build + "/" + name
	}
	return os.Getenv(env)
}

func (h *mhHost) image() string {
	if h.remote != "" {
		return h.build + "/peer-worker.ggb"
	}
	return os.Getenv("GOGO_PEER_WORKER_IMAGE")
}

func (h *mhHost) path(name string) string { return h.dir + "/" + name }

func (h *mhHost) mkdir(t *testing.T, name string) string {
	t.Helper()
	p := h.path(name)
	if h.remote != "" {
		h.run(t, nil, "umask 077 && mkdir "+shellQuote(p))
	} else if err := os.Mkdir(p, 0700); err != nil {
		t.Fatal(err)
	}
	return p
}

func (h *mhHost) write(t *testing.T, name string, data []byte) string {
	t.Helper()
	p := h.path(name)
	if h.remote != "" {
		h.run(t, data, "umask 077 && cat > "+shellQuote(p))
	} else if err := os.WriteFile(p, data, 0600); err != nil {
		t.Fatal(err)
	}
	return p
}

// credentials returns the security lines of one peer's configuration and
// installs its files on h.
func (h *mhHost) credentials(t *testing.T, ca *peerTestCA, key []byte, id, cluster string) string {
	t.Helper()
	if ca == nil {
		return "security=experimental-hmac\npsk-file=" + h.write(t, "key-"+id, key) + "\n"
	}
	text := ca.leaf(t, h.local, id, cluster)
	if h.remote == "" {
		return text
	}
	for _, name := range []string{id + ".pem", id + ".key", "ca.pem"} {
		data, err := os.ReadFile(filepath.Join(h.local, name))
		if err != nil {
			data, err = os.ReadFile(ca.path)
		}
		if err != nil {
			t.Fatal(err)
		}
		h.write(t, name, data)
	}
	text = strings.ReplaceAll(text, ca.path, h.path("ca.pem"))
	return strings.ReplaceAll(text, h.local+"/", h.dir+"/")
}

func (h *mhHost) start(t *testing.T, name string, tls bool, args ...string) *mhProc {
	t.Helper()
	argv := append([]string{h.binary(tls)}, args...)
	if h.remote == "" {
		if h.netns != "" {
			argv = append([]string{"ip", "netns", "exec", h.netns}, argv...) // execs: same PID
		}
		return &mhProc{node: launch(t, name, exec.Command(argv[0], argv[1:]...)), host: h}
	}
	var tag [4]byte
	rand.Read(tag[:])
	pidfile := h.path(hex.EncodeToString(tag[:]) + ".pid")
	quoted := make([]string, len(argv))
	for i, a := range argv {
		quoted[i] = shellQuote(a)
	}
	prefix := ""
	if h.exec != "" {
		prefix = h.exec + " " // test configuration from the environment, not quoted
	}
	script := "echo $$ > " + pidfile + " && exec " + prefix + strings.Join(quoted, " ")
	p := &mhProc{node: launch(t, name+"@"+h.remote, exec.Command("ssh", "-T", "-o", "BatchMode=yes", h.remote, script)), host: h, pidfile: pidfile}
	return p
}

// signalName names sig for kill(1) on the remote host: signal numbers
// differ between macOS and Linux (SIGUSR1 is 30 on macOS, SIGPWR on Linux).
func signalName(sig syscall.Signal) string {
	switch sig {
	case syscall.SIGKILL:
		return "KILL"
	case syscall.SIGTERM:
		return "TERM"
	case syscall.SIGINT:
		return "INT"
	case syscall.SIGUSR1:
		return "USR1"
	case syscall.SIGSTOP:
		return "STOP"
	case syscall.SIGCONT:
		return "CONT"
	}
	panic(fmt.Sprintf("unmapped signal %v", sig))
}

func (p *mhProc) signal(t *testing.T, sig syscall.Signal) {
	t.Helper()
	if p.host.remote == "" {
		if err := p.cmd.Process.Signal(sig); err != nil {
			t.Fatal(err)
		}
		return
	}
	deadline := time.Now().Add(10 * time.Second)
	for {
		out, err := exec.Command("ssh", "-o", "BatchMode=yes", p.host.remote,
			fmt.Sprintf("kill -%s $(cat %s)", signalName(sig), p.pidfile)).CombinedOutput()
		if err == nil {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("remote signal %v: %v %s", sig, err, out)
		}
		time.Sleep(50 * time.Millisecond) // the pid file appears once ssh started the shell
	}
}

// mhCluster writes static peer configurations: process i runs on hosts[i].
type mhCluster struct {
	hosts   []*mhHost
	ids     []string
	ports   []int
	configs []string
	tls     bool
}

func newCluster(t *testing.T, hosts []*mhHost, tls bool, cluster, extra string) *mhCluster {
	t.Helper()
	hosts = sub(t, hosts)
	c := &mhCluster{hosts: hosts, tls: tls}
	key := []byte(strings.Repeat("71", 32) + "\n")
	var ca *peerTestCA
	if tls {
		ca = newPeerTestCA(t, t.TempDir())
	}
	for i := range hosts {
		c.ids = append(c.ids, fmt.Sprintf("%032x", i+1))
		c.ports = append(c.ports, freePort(t))
	}
	for i, h := range hosts {
		state := h.mkdir(t, fmt.Sprintf("state-%s", c.ids[i]))
		h.write(t, fmt.Sprintf("state-%s/peer.id", c.ids[i]), []byte("gogo-peer-id-v1\n"+c.ids[i]+"\n"))
		config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=%s:%d\nadvertise=%s:%d\n", cluster, state, h.addr, c.ports[i], h.addr, c.ports[i])
		config += h.credentials(t, ca, key, c.ids[i], cluster) + extra
		for j := range hosts {
			if j != i {
				config += fmt.Sprintf("peer=%s@%s:%d\n", c.ids[j], hosts[j].addr, c.ports[j])
			}
		}
		c.configs = append(c.configs, h.write(t, fmt.Sprintf("peer-%s.conf", c.ids[i]), []byte(config)))
	}
	return c
}

func (c *mhCluster) start(t *testing.T, i int, args ...string) *mhProc {
	t.Helper()
	h := c.hosts[i]
	argv := append([]string{"--peer-config", c.configs[i], "--domain", "1:" + h.image(), "--domain", "2:" + h.image(), "--stats-ms", "25"}, args...)
	return h.start(t, fmt.Sprintf("peer%d", i), c.tls, argv...)
}

// semanticsCrashes are the Actor exits the semantics program causes on purpose.
var semanticsCrashes = []string{"crashed: exit(123)", "panic: requested panic", "crashed: panic in faultWorker", "crashed: exit(105)"}

func stopClean(t *testing.T, procs ...*mhProc) { stopExpect(t, nil, procs...) }

// stopExpect stops procs with SIGTERM and requires a clean exit; diagnostic
// lines containing one of expected are deliberate Actor failures.
func stopExpect(t *testing.T, expected []string, procs ...*mhProc) {
	t.Helper()
	for _, p := range procs {
		p.signal(t, syscall.SIGTERM)
		p.wait()
		var kept []string
	line:
		for _, l := range strings.Split(p.errs, "\n") {
			for _, e := range expected {
				if strings.Contains(l, e) {
					continue line
				}
			}
			kept = append(kept, l)
		}
		if p.err != nil || strings.Contains(strings.Join(kept, "\n"), "crashed") || strings.Contains(strings.Join(p.output(), "\n"), "FAIL") {
			t.Fatalf("%s shutdown: %v\n%s", p.name, p.err, p.errs)
		}
	}
}

func semanticsLines(p *mhProc) []string {
	var lines []string
	for _, l := range p.output() {
		if strings.HasPrefix(l, "[domain 1/1] sem ") {
			lines = append(lines, strings.TrimPrefix(l, "[domain 1/1] "))
		}
	}
	return lines
}

// runSemantics runs the same Actor program against domain 2 of its own
// process (in-memory transport) and of a peer on hosts[1], and requires the
// two transcripts (replies, Send order, timeouts, late replies, Down/Exit
// reasons, dead-Actor Calls/watches, cancelled watches) to be identical.
func runSemantics(t *testing.T, hosts []*mhHost, tls bool) {
	c := newCluster(t, hosts, tls, strings.Repeat("c1", 16), "")
	b := c.start(t, 1)
	a := c.start(t, 0, "--set", "1:test.mode=semantics", "--set", "1:test.target="+c.ids[0])
	a.waitLine("[domain 1/1] semantics pass")
	local := semanticsLines(a)
	stopExpect(t, semanticsCrashes, a)
	a = c.start(t, 0, "--set", "1:test.mode=semantics", "--set", "1:test.target="+c.ids[1])
	a.waitLine("[domain 1/1] semantics pass")
	remote := semanticsLines(a)
	waitLateReplies(t, a, 2) // both late Replies of the network run were dropped and counted
	if strings.Join(local, "\n") != strings.Join(remote, "\n") || len(local) < 20 {
		t.Fatalf("same-process and network transcripts differ\n--- same process ---\n%s\n--- network ---\n%s",
			strings.Join(local, "\n"), strings.Join(remote, "\n"))
	}
	t.Logf("transcript (%d lines) identical:\n%s", len(local), strings.Join(local, "\n"))
	stopExpect(t, semanticsCrashes, a, b)
}

// runDomainRestart rebuilds only domain 1 of the process on hosts[1] (twice,
// --rebuild-on-usr1: drain, restart, wait for Ready) while the client on
// hosts[0] holds a Call, a Monitor and a Link on it. The peer session and
// domain 2 stay up; old identities are rejected; nothing else is rebuilt.
func runDomainRestart(t *testing.T, hosts []*mhHost, tls bool) {
	c := newCluster(t, hosts, tls, strings.Repeat("c2", 16), "app-drain-ms=500\n")
	b := c.start(t, 1, "--rebuild-on-usr1", "1", "--set", "1:test.mode=ready")
	a := c.start(t, 0, "--set", "1:test.mode=domain-restart-client", "--set", "1:test.target="+c.ids[1])
	for phase := 0; phase < 2; phase++ {
		a.waitLine(fmt.Sprintf("[domain 1/1] restart waiting %d", phase))
		b.signal(t, syscall.SIGUSR1)
		a.waitLine(fmt.Sprintf("[domain 1/1] restart recovered %d", phase))
		waitDiagnostic(t, b.node, fmt.Sprintf("server rebuild_ready domain=1 boot=%d", phase+2))
	}
	a.waitLine("[domain 1/1] domain restart pass")
	b.waitLine("[domain 1/3] serving") // two rebuilds: domain boot 3
	for _, p := range []*mhProc{a, b} {
		waitPeerConnections(t, p.node, 1)
		if !strings.Contains(p.diagnostics(), " disconnected=0\n") || strings.Contains(p.diagnostics(), " disconnected=1") {
			t.Fatalf("%s: domain rebuild closed the peer session\n%s", p.name, p.diagnostics())
		}
	}
	errs := b.diagnostics()
	if strings.Count(errs, "server rebuild domain=1 ") != 2 || strings.Contains(errs, "server rebuild domain=2 ") ||
		strings.Contains(errs, "rebuild_failed") || strings.Contains(errs, "server domain=2 boot=2") {
		t.Fatalf("expected exactly two rebuilds of domain 1 only\n%s", errs)
	}
	stopClean(t, a, b)
}

// runMesh is the three-process A/B/C lifecycle of TestPeerWorkersProcesses on
// explicit hosts: B is killed (SIGKILL) and later stopped (SIGTERM) and
// restarted with its persistent ID while C keeps probing A directly.
func runMesh(t *testing.T, hosts []*mhHost, tls bool) {
	c := newCluster(t, hosts, tls, strings.Repeat("c3", 16), "")
	start := func(i int) *mhProc {
		switch i {
		case 0:
			return c.start(t, 0, "--set", "1:test.mode=client", "--set", "1:test.target="+c.ids[1])
		case 2:
			return c.start(t, 2, "--set", "1:test.mode=probe", "--set", "1:test.target="+c.ids[0])
		}
		return c.start(t, 1)
	}
	b, a, cc := start(1), start(0), start(2)
	a.waitLine("[domain 1/1] waiting 0")
	cc.waitLine("[domain 1/1] probe ok")
	for phase := 0; phase < 2; phase++ {
		if phase > 0 {
			a.waitLine(fmt.Sprintf("[domain 1/1] waiting %d", phase))
		}
		waitPeerConnections(t, b.node, 2)
		sig := syscall.SIGKILL
		if phase > 0 {
			sig = syscall.SIGTERM
		}
		before := len(cc.output())
		b.signal(t, sig)
		b.wait()
		if phase > 0 && b.err != nil {
			t.Fatalf("graceful stop: %v\n%s", b.err, b.errs)
		}
		// With B down, A and C keep their direct session.
		deadline := time.Now().Add(5 * time.Second)
		for len(cc.output()) < before+3 {
			if time.Now().After(deadline) {
				t.Fatalf("C stalled while B was down")
			}
			time.Sleep(10 * time.Millisecond)
		}
		b = start(1)
		a.waitLine(fmt.Sprintf("[domain 1/1] recovered %d", phase))
	}
	a.waitLine("[domain 1/1] client pass")
	if strings.Contains(strings.Join(cc.output(), "\n"), "probe target gone") {
		t.Fatalf("A became unreachable from C while B restarted:\n%s", strings.Join(cc.output(), "\n"))
	}
	for _, p := range []*mhProc{a, b, cc} {
		waitPeerConnections(t, p.node, 2)
	}
	stopClean(t, a, b, cc)
	for _, p := range []*mhProc{a, b, cc} {
		checkPeerDrain(t, p.node)
	}
}

// runDiscovery: B bootstraps; A and C join through B's address only, form a
// direct mesh across hosts and probe each other; then the seed leaves and
// A–C stays connected.
func runDiscovery(t *testing.T, hosts []*mhHost) {
	hosts = sub(t, hosts)
	root := t.TempDir()
	ca := newPeerTestCA(t, root)
	cluster := strings.Repeat("c4", 16)
	ids := []string{fmt.Sprintf("%032x", 1), fmt.Sprintf("%032x", 2), fmt.Sprintf("%032x", 3)}
	ports := []int{freePort(t), freePort(t), freePort(t)}
	cidrs := ""
	for _, h := range hosts {
		cidrs += "allow-peer-cidr=" + h.addr + "/32\n"
	}
	configs := make([]string, 3)
	for i, h := range hosts {
		state := h.mkdir(t, "dstate-"+ids[i])
		h.write(t, "dstate-"+ids[i]+"/peer.id", []byte("gogo-peer-id-v1\n"+ids[i]+"\n"))
		config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=%s:%d\nadvertise=%s:%d\n", cluster, state, h.addr, ports[i], h.addr, ports[i])
		config += h.credentials(t, ca, nil, ids[i], cluster) + cidrs
		config += fmt.Sprintf("peer-name=node%d\nmax-peers=8\nmax-pending=8\nmax-discovery=2\ndiscovery-ms=200\n", i)
		if i == 1 {
			config += "discovery=bootstrap\n"
		} else {
			config += fmt.Sprintf("discovery=join\nseed=%s:%d\n", hosts[1].addr, ports[1])
		}
		configs[i] = h.write(t, "dpeer-"+ids[i]+".conf", []byte(config))
	}
	start := func(i int) *mhProc {
		h := hosts[i]
		args := []string{"--peer-config", configs[i], "--domain", "1:" + h.image(), "--domain", "2:" + h.image(), "--stats-ms", "25"}
		if i != 1 {
			args = append(args, "--set", "1:test.mode=probe", "--set", "1:test.target="+ids[2-i])
		}
		return h.start(t, fmt.Sprintf("discovery%d", i), true, args...)
	}
	b := start(1)
	waitPeerDiscovery(t, b.node, "bootstrap", 0, 0)
	a := start(0)
	waitPeerDiscovery(t, a.node, "joined", 1, 0)
	c := start(2)
	for _, n := range []*mhProc{a, c} {
		n.waitLine("[domain 1/1] probe ok")
		waitPeerDiscovery(t, n.node, "joined", 2, 0)
	}
	stopClean(t, b)
	checkPeerDrain(t, b.node)
	for _, n := range []*mhProc{a, c} {
		waitPeerLeave(t, n.node, 1, 1)
		waitPeerConnections(t, n.node, 1)
	}
	before := len(a.output())
	deadline := time.Now().Add(5 * time.Second)
	for len(a.output()) < before+3 {
		if time.Now().After(deadline) {
			t.Fatal("A-C traffic stopped after the seed left")
		}
		time.Sleep(10 * time.Millisecond)
	}
	stopClean(t, a, c)
}

// waitLateReplies waits until p's --stats-ms reports at least n quietly
// dropped late Replies.
func waitLateReplies(t *testing.T, p *mhProc, n int) {
	t.Helper()
	deadline := time.Now().Add(5 * time.Second)
	for lastDiag(p, "late_replies") < n {
		if time.Now().After(deadline) {
			t.Fatalf("%s: late_replies below %d\n%s", p.name, n, p.diagnostics())
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// budgetIdle reports whether every traffic budget node is back to zero: only
// live TLS sessions (charged to "tls" and therefore "process") may remain.
func budgetIdle(b map[string]map[string]string) bool {
	if b["process"] == nil {
		return false
	}
	for name, fields := range b {
		if name == "tls" || name == "process" {
			continue
		}
		if fields["used"] != "0" || fields["items"] != "0" {
			return false
		}
	}
	tls := "0"
	if b["tls"] != nil {
		tls = b["tls"]["used"]
	}
	return b["process"]["used"] == tls
}

// waitPrefix waits until p printed a line starting with prefix.
func waitPrefix(t *testing.T, p *mhProc, prefix string, limit time.Duration) string {
	t.Helper()
	deadline := time.After(limit)
	for {
		for _, l := range p.output() {
			if strings.HasPrefix(l, prefix) {
				return l
			}
		}
		select {
		case <-p.more:
		case <-time.After(50 * time.Millisecond):
		case <-p.done:
			for _, l := range p.output() {
				if strings.HasPrefix(l, prefix) {
					return l
				}
			}
			t.Fatalf("%s exited (%v) without %q", p.name, p.err, prefix)
		case <-deadline:
			t.Fatalf("%s: no %q within %v", p.name, prefix, limit)
		}
	}
}

// faultSummary parses the last "fault <tag>" line of the fault client.
func faultSummary(p *mhProc, tag string) map[string]int {
	var out map[string]int
	for _, l := range p.output() {
		rest, ok := strings.CutPrefix(l, "[domain 1/1] fault "+tag+" ")
		if !ok {
			continue
		}
		out = map[string]int{}
		for _, f := range strings.Fields(rest) {
			if k, v, ok := strings.Cut(f, "="); ok {
				var n int
				fmt.Sscan(v, &n)
				out[k] = n
			}
		}
	}
	return out
}

// runTraffic: A sends ordered one-way messages and Calls with 1 KiB of
// padding to B for a few seconds. Every Call succeeds, no session is
// fenced, and all host buffers are released afterwards.
func runTraffic(t *testing.T, hosts []*mhHost, tls bool) {
	c := newCluster(t, hosts, tls, strings.Repeat("c5", 16), "")
	b := c.start(t, 1)
	a := c.start(t, 0, "--set", "1:test.mode=fault-client", "--set", "1:test.target="+c.ids[1],
		"--set", "1:test.duration=4000", "--set", "1:test.pad=1024", "--set", "1:test.burst=4")
	waitPrefix(t, a, "[domain 1/1] fault done ", 30*time.Second)
	sum := faultSummary(a, "done")
	if sum["ok"] < 10 || sum["noconn"] != 0 || sum["timeout"] != 0 || sum["other"] != 0 || sum["sessions"] != 1 {
		t.Fatalf("traffic summary %v", sum)
	}
	t.Logf("traffic summary %v", sum)
	for _, p := range []*mhProc{a, b} {
		waitBudget(t, p.node, budgetIdle)
	}
	stopClean(t, a, b)
}

func TestPeerWorkersSemantics(t *testing.T) {
	if os.Getenv("GOGO_PEER_SERVER") == "" || os.Getenv("GOGO_PEER_WORKER_IMAGE") == "" {
		t.Skip("make test-peer-server")
	}
	h := localHost(t, "127.0.0.1")
	runSemantics(t, []*mhHost{h, h}, false)
}

func TestPeerWorkersDomainRestart(t *testing.T) {
	for _, tls := range []bool{false, true} {
		t.Run(fmt.Sprintf("tls=%v", tls), func(t *testing.T) {
			h := localHost(t, "127.0.0.1")
			if h.binary(tls) == "" || h.image() == "" {
				t.Skip("make test-peer-server[-tls]")
			}
			runDomainRestart(t, []*mhHost{h, h}, tls)
		})
	}
}

// TestPeerMultiHost splits processes between this machine and
// GOGO_PEER_REMOTE in every placement that crosses hosts.
func TestPeerMultiHost(t *testing.T) {
	remote := remoteHost(t)
	addr := os.Getenv("GOGO_PEER_LOCAL_ADDR")
	if addr == "" || os.Getenv("GOGO_PEER_SERVER") == "" || os.Getenv("GOGO_PEER_TLS_SERVER") == "" || os.Getenv("GOGO_PEER_WORKER_IMAGE") == "" {
		t.Skip("GOGO_PEER_LOCAL_ADDR and local GOGO_PEER_SERVER/GOGO_PEER_TLS_SERVER/GOGO_PEER_WORKER_IMAGE required")
	}
	local := localHost(t, addr)
	L, R := local, remote
	placements := []struct {
		name  string
		hosts []*mhHost
	}{
		{"AB-local_C-remote", []*mhHost{L, L, R}},
		{"A-local_BC-remote", []*mhHost{L, R, R}},
		{"AB-remote_C-local", []*mhHost{R, R, L}},
		{"A-remote_BC-local", []*mhHost{R, L, L}},
	}
	for _, sec := range []bool{false, true} {
		mode := "hmac"
		if sec {
			mode = "tls"
		}
		for _, p := range placements {
			t.Run("mesh/"+mode+"/"+p.name, func(t *testing.T) { runMesh(t, p.hosts, sec) })
		}
		t.Run("semantics/"+mode+"/local-to-remote", func(t *testing.T) { runSemantics(t, []*mhHost{L, R}, sec) })
		t.Run("semantics/"+mode+"/remote-to-local", func(t *testing.T) { runSemantics(t, []*mhHost{R, L}, sec) })
		t.Run("traffic/"+mode+"/local-to-remote", func(t *testing.T) { runTraffic(t, []*mhHost{L, R}, sec) })
		t.Run("traffic/"+mode+"/remote-to-local", func(t *testing.T) { runTraffic(t, []*mhHost{R, L}, sec) })
		t.Run("domain-restart/"+mode+"/remote-restarts", func(t *testing.T) { runDomainRestart(t, []*mhHost{L, R}, sec) })
		t.Run("domain-restart/"+mode+"/local-restarts", func(t *testing.T) { runDomainRestart(t, []*mhHost{R, L}, sec) })
	}
	for _, p := range placements {
		t.Run("discovery/"+p.name, func(t *testing.T) { runDiscovery(t, p.hosts) })
	}
}

// pingSummary is the ICMP round-trip summary from host from (a remote
// Linux host) to addr: the link that host pair's peer session uses.
func pingSummary(t *testing.T, from *mhHost, addr string) string {
	t.Helper()
	out := from.run(t, nil, "ping -q -c 20 -i 0.2 "+shellQuote(addr)+" | tail -2")
	return strings.Join(strings.Fields(string(out)), " ")
}

// TestPeerThreeHost runs one process per physical host (this machine,
// GOGO_PEER_REMOTE and GOGO_PEER_REMOTE2) in every rotation: A–C keep their
// direct session while B is killed and stopped on each host in turn,
// discovery with the seed on each host, a domain rebuild isolated to one
// process, identical transcripts, traffic with budgets back to zero, HMAC
// and mTLS. It logs the ICMP RTT of every host pair first.
func TestPeerThreeHost(t *testing.T) {
	r1, r2 := remoteHostEnv(t, "GOGO_PEER_REMOTE"), remoteHostEnv(t, "GOGO_PEER_REMOTE2")
	addr := os.Getenv("GOGO_PEER_LOCAL_ADDR")
	if addr == "" || os.Getenv("GOGO_PEER_SERVER") == "" || os.Getenv("GOGO_PEER_TLS_SERVER") == "" || os.Getenv("GOGO_PEER_WORKER_IMAGE") == "" {
		t.Skip("GOGO_PEER_LOCAL_ADDR and local GOGO_PEER_SERVER/GOGO_PEER_TLS_SERVER/GOGO_PEER_WORKER_IMAGE required")
	}
	l := localHost(t, addr)
	l.label = "local"
	t.Run("rtt", func(t *testing.T) {
		for _, p := range []struct{ from, to *mhHost }{{r1, l}, {r2, l}, {r2, r1}} {
			t.Logf("rtt %s -> %s (%s): %s", p.from.label, p.to.label, p.to.addr, pingSummary(t, p.from, p.to.addr))
		}
	})
	// Rotations of (A, B, C): B, the process that is killed, and the
	// discovery seed sit on each host in turn.
	rotations := [][]*mhHost{{l, r1, r2}, {r1, r2, l}, {r2, l, r1}}
	name := func(hs []*mhHost) string {
		var parts []string
		for _, h := range hs {
			parts = append(parts, h.label)
		}
		return strings.Join(parts, "_")
	}
	for _, sec := range []bool{false, true} {
		mode := "hmac"
		if sec {
			mode = "tls"
		}
		for _, hs := range rotations {
			t.Run("mesh/"+mode+"/"+name(hs), func(t *testing.T) { runMesh(t, hs, sec) })
		}
		// Ordered pairs (client, server) over the three links.
		for _, hs := range rotations {
			pair := hs[:2]
			t.Run("traffic/"+mode+"/"+name(pair), func(t *testing.T) { runTraffic(t, pair, sec) })
			t.Run("domain-restart/"+mode+"/"+name(pair), func(t *testing.T) { runDomainRestart(t, pair, sec) })
			t.Run("semantics/"+mode+"/"+name(pair), func(t *testing.T) { runSemantics(t, pair, sec) })
		}
	}
	for _, hs := range rotations {
		t.Run("discovery/seed-"+hs[1].label+"/"+name(hs), func(t *testing.T) { runDiscovery(t, hs) })
	}
}

// --rebuild-on-usr1 shares the SIGHUP rolling-rebuild machine: a SIGUSR1
// that arrives during a SIGHUP rebuild waits for it to finish, and then
// rebuilds only its own domain once more.
func TestPeerWorkersRebuildOne(t *testing.T) {
	h := localHost(t, "127.0.0.1")
	if h.binary(false) == "" || h.image() == "" {
		t.Skip("make test-peer-server")
	}
	c := newCluster(t, []*mhHost{h}, false, strings.Repeat("c6", 16), "app-drain-ms=2000\n")
	p := c.start(t, 0, "--rebuild-on-usr1", "2", "--set", "1:test.mode=ready", "--set", "2:test.mode=ready")
	p.waitLine("[domain 2/1] serving")
	p.signal(t, syscall.SIGHUP)
	p.signal(t, syscall.SIGUSR1)
	waitDiagnostic(t, p.node, "server rebuild_ready domain=2 boot=3")
	errs := p.diagnostics()
	order := []string{"server rebuild domain=1 old_boot=1 boot=2", "server rebuild_ready domain=1 boot=2",
		"server rebuild domain=2 old_boot=1 boot=2", "server rebuild_ready domain=2 boot=2",
		"server rebuild domain=2 old_boot=2 boot=3", "server rebuild_ready domain=2 boot=3"}
	at := -1
	for _, line := range order {
		i := strings.Index(errs, line)
		if i <= at {
			t.Fatalf("rebuilds overlapped or out of order at %q\n%s", line, errs)
		}
		at = i
	}
	if strings.Contains(errs, "server rebuild domain=1 old_boot=2") {
		t.Fatalf("SIGUSR1 rebuilt another domain\n%s", errs)
	}
	stopClean(t, p)
}
