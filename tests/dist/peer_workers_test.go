package disttest

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

func TestPeerWorkersProcesses(t *testing.T) {
	server, image := os.Getenv("GOGO_PEER_SERVER"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-peer-server")
	}
	runPeerWorkersProcesses(t, server, image, false)
}

func TestPeerWorkersTLSProcesses(t *testing.T) {
	server, image := os.Getenv("GOGO_PEER_TLS_SERVER"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-peer-server-tls")
	}
	runPeerWorkersProcesses(t, server, image, true)
}

func TestPeerWorkersLocal(t *testing.T) {
	server, image := os.Getenv("GOGO_PEER_SERVER"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-peer-server")
	}
	root := t.TempDir()
	state, key := filepath.Join(root, "state"), filepath.Join(root, "key")
	if err := os.Mkdir(state, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(key, []byte(strings.Repeat("71", 32)+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	port := freePort(t)
	config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\nsecurity=experimental-hmac\npsk-file=%s\n", strings.Repeat("b1", 16), state, port, port, key)
	path := filepath.Join(root, "peer.conf")
	if err := os.WriteFile(path, []byte(config), 0600); err != nil {
		t.Fatal(err)
	}
	n := launch(t, "local VM domains", exec.Command(server, "--peer-config", path,
		"--domain", "1:"+image, "--domain", "2:"+image, "--domain", "3:"+image,
		"--set", "1:test.mode=local-basic", "--stats-ms", "25"))
	n.waitLine("[domain 1/1] local basic pass")
	waitPeerConnections(t, n, 0)
	deadline := time.Now().Add(5 * time.Second)
	for {
		matched := false
		for _, line := range strings.Split(n.diagnostics(), "\n") {
			var channels int
			var frames, bytes, rejected uint64
			if count, _ := fmt.Sscanf(line, "server local_channels=%d local_frames=%d local_bytes=%d local_rejected=%d", &channels, &frames, &bytes, &rejected); count == 4 && channels == 3 && frames > 20 && bytes > 0 && rejected == 0 {
				matched = true
			}
		}
		if matched {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("missing in-memory transport counters\n%s", n.diagnostics())
		}
		time.Sleep(10 * time.Millisecond)
	}
	if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
		t.Fatal(err)
	}
	n.wait()
	if n.err != nil || strings.Contains(n.errs, "crashed") || strings.Contains(strings.Join(n.output(), "\n"), "FAIL") {
		t.Fatalf("local transport shutdown: %v\n%s", n.err, n.errs)
	}
}

func TestPeerWorkersCredits(t *testing.T) {
	runPeerWorkersPair(t, "credit-basic", "credit-server", "credit pass")
}

func TestPeerWorkersEvents(t *testing.T) {
	runPeerWorkersPair(t, "events-client", "events-server", "events pass")
}

func TestPeerWorkersFactory(t *testing.T) {
	runPeerWorkersPair(t, "factory-client", "factory-server", "factory pass")
}

func TestPeerWorkersNode(t *testing.T) {
	runPeerWorkersPair(t, "node-client", "node-server", "node facade pass")
}

func TestPeerWorkersServices(t *testing.T) {
	runPeerWorkersPair(t, "services-client", "services-server", "services pass")
}

func TestPeerWorkersStatus(t *testing.T) {
	runPeerWorkersPair(t, "status-client", "status-server", "status pass")
}

func runPeerWorkersPair(t *testing.T, clientApp, serverApp, pass string) {
	forPeerModes(t, func(t *testing.T, mode, server, image string) {
		nodes := startPeerWorkersPair(t, mode, server, image, clientApp, serverApp, "")
		nodes[0].waitLine("[domain 1/1] " + pass)
		for _, n := range nodes {
			waitPeerConnections(t, n, 1)
		}
		for _, n := range nodes {
			// One live TLS session is charged to the "tls" budget node.
			waitBudget(t, n, func(b map[string]map[string]string) bool {
				if mode == "tls" {
					return b["tls"] != nil && b["tls"]["items"] == "1" && b["tls"]["parent"] == "process"
				}
				return b["process"] != nil && b["tls"] == nil
			})
		}
		for i, n := range nodes {
			if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
				t.Fatal(err)
			}
			n.wait()
			diagnostics := n.errs
			if clientApp == "factory-client" && i == 1 {
				// This scenario deliberately force-kills one factory and its
				// four linked children. The CLI reports those exact five exits.
				var kept []string
				killed := 0
				for _, line := range strings.Split(diagnostics, "\n") {
					if strings.HasPrefix(line, "[domain 2/1] gogo: actor <pid ") && strings.HasSuffix(line, " crashed: killed") {
						killed++
					} else {
						kept = append(kept, line)
					}
				}
				if killed != 5 {
					t.Fatalf("expected factory and four linked child exits, got %d\n%s", killed, diagnostics)
				}
				diagnostics = strings.Join(kept, "\n")
			}
			if n.err != nil || strings.Contains(diagnostics, "crashed") || strings.Contains(strings.Join(n.output(), "\n"), "FAIL") {
				t.Fatalf("peer pair shutdown: %v\n%s", n.err, n.errs)
			}
			checkPeerDrain(t, n)
			if i == 0 {
				waitPeerLeave(t, nodes[1], 1, 0)
			}
		}
	})
}

// forPeerModes runs body for the HMAC and the mutual-TLS server builds.
func forPeerModes(t *testing.T, body func(t *testing.T, mode, server, image string)) {
	image := os.Getenv("GOGO_PEER_WORKER_IMAGE")
	for _, mode := range []struct{ name, server string }{
		{"hmac", os.Getenv("GOGO_PEER_SERVER")}, {"tls", os.Getenv("GOGO_PEER_TLS_SERVER")},
	} {
		t.Run(mode.name, func(t *testing.T) {
			if mode.server == "" || image == "" {
				t.Skip("make test-peer-server[-tls]")
			}
			body(t, mode.name, mode.server, image)
		})
	}
}

// startPeerWorkersPair starts the server (index 1, peer-name worker) and then
// the client (index 0) with two domains each; domain 1 runs the given apps.
// extra is appended to both peer configurations, args to the server's command.
func startPeerWorkersPair(t *testing.T, mode, server, image, clientApp, serverApp, extra string, args ...string) []*node {
	root := t.TempDir()
	key := filepath.Join(root, "key")
	if err := os.WriteFile(key, []byte(strings.Repeat("71", 32)+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	ids := []string{fmt.Sprintf("%032x", 1), fmt.Sprintf("%032x", 2)}
	ports := []int{freePort(t), freePort(t)}
	var ca *peerTestCA
	if mode == "tls" {
		ca = newPeerTestCA(t, root)
	}
	nodes := make([]*node, 2)
	for i := 1; i >= 0; i-- {
		state := filepath.Join(root, fmt.Sprintf("state%d", i))
		if err := os.Mkdir(state, 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(state, "peer.id"), []byte("gogo-peer-id-v1\n"+ids[i]+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
		cluster := strings.Repeat("a1", 16)
		config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\npeer=%s@127.0.0.1:%d\n", cluster, state, ports[i], ports[i], ids[1-i], ports[1-i])
		name := "worker"
		if i == 0 {
			name = "client"
		}
		config += "peer-name=" + name + "\n" + extra
		if ca != nil {
			config += ca.leaf(t, root, ids[i], cluster)
		} else {
			config += "security=experimental-hmac\npsk-file=" + key + "\n"
		}
		path := filepath.Join(root, fmt.Sprintf("peer%d.conf", i))
		if err := os.WriteFile(path, []byte(config), 0600); err != nil {
			t.Fatal(err)
		}
		app := serverApp
		if i == 0 {
			app = clientApp
		}
		argv := []string{"--peer-config", path, "--domain", "1:" + image, "--domain", "2:" + image, "--stats-ms", "25",
			"--set", "1:test.mode=" + app, "--set", "1:test.target=" + ids[1]}
		argv = append(argv, peerIOThreads()...)
		if i == 1 {
			argv = append(argv, args...)
		}
		nodes[i] = launch(t, fmt.Sprintf("pair peer%d", i), exec.Command(server, argv...))
	}
	return nodes
}

func checkPeerDrain(t *testing.T, n *node) {
	t.Helper()
	if !strings.Contains(n.errs, "server drain_done=1 drain_timeout=0 unflushed_frames=0 unflushed_wire_bytes=0") {
		t.Fatalf("%s did not finish transport drain\n%s", n.name, n.errs)
	}
}

func waitPeerLeave(t *testing.T, n *node, received, tombstones uint64) {
	t.Helper()
	deadline := time.NewTimer(10 * time.Second)
	defer deadline.Stop()
	tick := time.NewTicker(10 * time.Millisecond)
	defer tick.Stop()
	for {
		lines := strings.Split(n.diagnostics(), "\n")
		for i := len(lines) - 2; i >= 0; i-- {
			var rx, left, unrecorded uint64
			if count, _ := fmt.Sscanf(lines[i], "server leave_received=%d leave_tombstones=%d leave_unrecorded=%d", &rx, &left, &unrecorded); count == 3 {
				if rx >= received && left >= tombstones && unrecorded == 0 {
					return
				}
				break
			}
		}
		select {
		case <-tick.C:
		case <-n.done:
			t.Fatalf("%s exited before owner LEAVE: %v\n%s", n.name, n.err, n.errs)
		case <-deadline.C:
			t.Fatalf("%s did not receive owner LEAVE\n%s", n.name, n.diagnostics())
		}
	}
}

// Applications can finish A-B recovery before B-C completes its independent
// reconnect. Observe the actual current I/O connection count before injecting
// the next failure or shutting down, instead of assuming a 25 ms stats sample
// happened while the final mesh was up.
func waitPeerConnections(t *testing.T, n *node, want int) {
	t.Helper()
	deadline := time.NewTimer(5 * time.Second)
	defer deadline.Stop()
	tick := time.NewTicker(10 * time.Millisecond)
	defer tick.Stop()
	for {
		lines := strings.Split(n.diagnostics(), "\n")
		for i := len(lines) - 2; i >= 0; i-- { // complete diagnostic lines only
			var probe uint64
			var active int
			if count, _ := fmt.Sscanf(lines[i], "server io_probe_ack=%d active=%d", &probe, &active); count == 2 {
				if active == want {
					return
				}
				break
			}
		}
		select {
		case <-tick.C:
		case <-n.done:
			t.Fatalf("%s exited before %d peer connections: %v\n%s", n.name, want, n.err, n.errs)
		case <-deadline.C:
			t.Fatalf("%s did not reach %d peer connections\n%s", n.name, want, n.diagnostics())
		}
	}
}

// peerIOThreads returns the --io-threads arguments GOGO_PEER_IO_THREADS asks
// for (the suites also run with several I/O shards, scaling design §9).
func peerIOThreads() []string {
	if v := os.Getenv("GOGO_PEER_IO_THREADS"); v != "" {
		return []string{"--io-threads", v}
	}
	return nil
}

func runPeerWorkersProcesses(t *testing.T, server, image string, secure bool) {
	root := t.TempDir()
	key := filepath.Join(root, "key")
	if err := os.WriteFile(key, []byte(strings.Repeat("71", 32)+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	ids := []string{fmt.Sprintf("%032x", 1), fmt.Sprintf("%032x", 2), fmt.Sprintf("%032x", 3)}
	ports := []int{freePort(t), freePort(t), freePort(t)}
	configs := make([]string, 3)
	var ca *peerTestCA
	if secure {
		ca = newPeerTestCA(t, root)
	}
	for i := range configs {
		state := filepath.Join(root, fmt.Sprintf("state%d", i))
		if err := os.Mkdir(state, 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(state, "peer.id"), []byte("gogo-peer-id-v1\n"+ids[i]+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
		config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\nsecurity=experimental-hmac\npsk-file=%s\n", strings.Repeat("a1", 16), state, ports[i], ports[i], key)
		if secure {
			config = fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\n", strings.Repeat("a1", 16), state, ports[i], ports[i]) + ca.leaf(t, root, ids[i], strings.Repeat("a1", 16))
		}
		for j := range ids {
			if j != i {
				config += fmt.Sprintf("peer=%s@127.0.0.1:%d\n", ids[j], ports[j])
			}
		}
		configs[i] = filepath.Join(root, fmt.Sprintf("config%d", i))
		if err := os.WriteFile(configs[i], []byte(config), 0600); err != nil {
			t.Fatal(err)
		}
	}
	start := func(i int) *node {
		args := []string{"--peer-config", configs[i], "--domain", "1:" + image, "--domain", "2:" + image, "--stats-ms", "25"}
		args = append(args, peerIOThreads()...)
		if i == 0 {
			args = append(args, "--set", "1:test.mode=client", "--set", "1:test.target="+ids[1])
		}
		if i == 2 {
			args = append(args, "--set", "1:test.mode=probe", "--set", "1:test.target="+ids[0])
		}
		return launch(t, fmt.Sprintf("peer%d", i), exec.Command(server, args...))
	}
	b, a, c := start(1), start(0), start(2)
	a.waitLine("[domain 1/1] waiting 0")
	c.waitLine("[domain 1/1] probe ok")
	// Abrupt process death, then a graceful shutdown, both reuse the same
	// persistent PeerID and addresses. The application checks the PeerBoot
	// fence, outstanding Calls, Down/Exit and old PID/door invalidation.
	for phase := 0; phase < 2; phase++ {
		if phase > 0 {
			a.waitLine(fmt.Sprintf("[domain 1/1] waiting %d", phase))
		}
		waitPeerConnections(t, b, 2)
		signal := syscall.SIGKILL
		if phase > 0 {
			signal = syscall.SIGTERM
		}
		if err := b.cmd.Process.Signal(signal); err != nil {
			t.Fatal(err)
		}
		b.wait()
		if phase > 0 && b.err != nil {
			t.Fatalf("graceful stop: %v\n%s", b.err, b.errs)
		}
		b = start(1)
		a.waitLine(fmt.Sprintf("[domain 1/1] recovered %d", phase))
	}
	a.waitLine("[domain 1/1] client pass")
	before := len(c.output())
	deadline := time.Now().Add(5 * time.Second)
	for len(c.output()) <= before {
		if time.Now().After(deadline) {
			t.Fatal("unrelated peer stalled")
		}
		time.Sleep(10 * time.Millisecond)
	}
	// C's direct path to A must have survived B's restarts; a gone target
	// is tolerated only during the final shutdown below.
	if strings.Contains(strings.Join(c.output(), "\n"), "probe target gone") {
		t.Fatalf("A became unreachable from C while B restarted:\n%s", strings.Join(c.output(), "\n"))
	}
	// Runtime rejects a second process holding the same identity lock.
	out, err := exec.Command(server, "--peer-config", configs[0], "--domain", "1:"+image).CombinedOutput()
	if err == nil {
		t.Fatalf("duplicate identity lock accepted: %s", out)
	}
	for _, n := range []*node{a, b, c} {
		waitPeerConnections(t, n, 2)
	}
	for _, n := range []*node{a, b, c} {
		if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
			t.Fatal(err)
		}
		n.wait()
		if n.err != nil {
			t.Fatalf("shutdown: %v\n%s", n.err, n.errs)
		}
		if strings.Contains(n.errs, "crashed") || strings.Contains(strings.Join(n.output(), "\n"), "FAIL") {
			t.Fatalf("Actor failure: %s", n.errs)
		}
		if !strings.Contains(n.errs, "active=2") {
			t.Fatalf("missing two shared connections: %s", n.errs)
		}
		// One statistics line per I/O shard; their connections add up.
		if v := os.Getenv("GOGO_PEER_IO_THREADS"); v != "" {
			last := fmt.Sprintf("server io%s connections=", fmt.Sprint(mustAtoi(t, v)-1))
			if !strings.Contains(n.errs, last) {
				t.Fatalf("missing the per-shard line %q: %s", last, n.errs)
			}
		}
		for id := 1; id <= 2; id++ {
			if !strings.Contains(n.errs, fmt.Sprintf("domain=%d boot=1 state=stopped", id)) {
				t.Fatalf("unclean domain %d: %s", id, n.errs)
			}
		}
	}
}

func TestPeerWorkersCLI(t *testing.T) {
	server, image := os.Getenv("GOGO_PEER_SERVER"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-peer-server")
	}
	for _, args := range [][]string{
		{"--domain", "1:" + image},
		{"--peer-config", "/nonexistent/gogo-peer-test", "--domain", "1:" + image},
		{"--peer-config", "a", "--peer-config", "b", "--domain", "1:" + image},
	} {
		out, err := exec.Command(server, args...).CombinedOutput()
		if err == nil {
			t.Fatalf("invalid arguments accepted: %v %s", args, out)
		}
		for _, bad := range []string{"Sanitizer", "runtime error:"} {
			if strings.Contains(string(out), bad) {
				t.Fatalf("invalid arguments: %s", out)
			}
		}
	}
	// A v1 (compact) image is not a peer domain, with one worker or many:
	// gogo-server refuses it by name at startup, before any domain runs. v1
	// programs run on gogovm or gogo-server --star (make test-dist-server1).
	root := t.TempDir()
	key := filepath.Join(root, "key")
	if err := os.WriteFile(key, []byte(strings.Repeat("72", 32)+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	p := writeIdentityPeer(t, root, "v1", fmt.Sprintf("%032x", 1), "security=experimental-hmac\npsk-file="+key+"\n", "")
	out, err := exec.Command(server, "--workers", "1", "--peer-config", p.config, "--domain", "1:"+build(t, "server")).CombinedOutput()
	if err == nil || !strings.Contains(string(out), "domain 1 image does not require wide_identity") {
		t.Fatalf("peer mode and a v1 image: %v %s", err, out)
	}
	// --max-actors: 1..64512 (65536 PID slots less the 1024 ports). A wide
	// domain fills its table and the failed Spawn ends the spawner with
	// SystemLimit (13): main, the spawner and N-2 waiting Actors.
	for _, bad := range []string{"0", "64513", "x"} {
		out, err := exec.Command(server, "--peer-config", p.config, "--max-actors", bad, "--domain", "1:"+image).CombinedOutput()
		if err == nil || strings.Contains(string(out), "Sanitizer") {
			t.Fatalf("--max-actors %s accepted: %v %s", bad, err, out)
		}
	}
	for _, limit := range []struct{ max, spawned string }{{"64", "62"}, {"20000", "19998"}} {
		n := launch(t, "max-actors", exec.Command(server, "--peer-config", p.config, "--max-actors", limit.max,
			"--domain", "1:"+image, "--set", "1:test.mode=actors"))
		n.waitLine("[domain 1/1] actors " + limit.spawned + " 13")
		if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
			t.Fatal(err)
		}
		n.wait()
		if n.err != nil {
			t.Fatalf("--max-actors %s shutdown: %v\n%s", limit.max, n.err, n.errs)
		}
	}
}

func mustAtoi(t *testing.T, v string) int {
	t.Helper()
	var n int
	if _, err := fmt.Sscanf(v, "%d", &n); err != nil {
		t.Fatalf("bad number %q", v)
	}
	return n
}
