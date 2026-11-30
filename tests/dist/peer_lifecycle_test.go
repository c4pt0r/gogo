package disttest

import (
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// SIGTERM drains applications before the transport: the client observes the
// server's Ready withdrawal, its in-flight Call completes, new work and
// factory Create are refused with Closed, and only then the owner LEAVE
// takes the domains down.
func TestPeerWorkersLifecycleSigterm(t *testing.T) {
	forPeerModes(t, func(t *testing.T, mode, server, image string) {
		nodes := startPeerWorkersPair(t, mode, server, image, "lifecycle-sigterm", "lifecycle-server", "app-drain-ms=5000\n")
		client, target := nodes[0], nodes[1]
		target.waitLine("[domain 1/1] lifecycle slow accepted")
		if err := target.cmd.Process.Signal(syscall.SIGTERM); err != nil {
			t.Fatal(err)
		}
		client.waitLine("[domain 1/1] lifecycle sigterm pass")
		target.wait()
		if target.err != nil || strings.Contains(target.errs, "crashed") || strings.Contains(strings.Join(target.output(), "\n"), "FAIL") {
			t.Fatalf("lifecycle stop: %v\n%s", target.err, target.errs)
		}
		checkPeerDrain(t, target)
		if !strings.Contains(target.errs, "app_drain=1 app_drain_timeout=0 app_drain_pending=0") {
			t.Fatalf("application drain not reported\n%s", target.errs)
		}
		for _, line := range []string{"domain=1 boot=1 state=stopped", "lifecycle=stopped drain_timeout=0 drain_pending=0"} {
			if !strings.Contains(target.errs, line) {
				t.Fatalf("missing %q\n%s", line, target.errs)
			}
		}
		if !strings.Contains(strings.Join(target.output(), "\n"), "[domain 1/1] lifecycle acknowledged") {
			t.Fatalf("stage 0 participant did not acknowledge\n%s", strings.Join(target.output(), "\n"))
		}
		waitPeerLeave(t, client, 1, 0)
		stopPeerNode(t, client)
	})
}

// SIGHUP rebuilds running domains one at a time: each is drained (in-flight
// work completes, new work is refused) and restarted with a new boot; the
// old PIDs fail and nothing is replayed into the new boot.
func TestPeerWorkersLifecycleRebuild(t *testing.T) {
	forPeerModes(t, func(t *testing.T, mode, server, image string) {
		nodes := startPeerWorkersPair(t, mode, server, image, "lifecycle-client", "lifecycle-server", "app-drain-ms=5000\n",
			"--set", "2:test.mode=ready")
		client, target := nodes[0], nodes[1]
		target.waitLine("[domain 1/1] lifecycle slow accepted")
		if err := target.cmd.Process.Signal(syscall.SIGHUP); err != nil {
			t.Fatal(err)
		}
		client.waitLine("[domain 1/1] lifecycle pass 2")
		target.waitLine("[domain 1/2] lifecycle serving")
		for _, line := range []string{"server rebuild domain=1 old_boot=1 boot=2", "server rebuild_ready domain=1 boot=2",
			"server rebuild domain=2 old_boot=1 boot=2", "server rebuild_ready domain=2 boot=2"} {
			waitDiagnostic(t, target, line)
		}
		// Domain 2 drained only after domain 1 was Ready again; each
		// stopped boot is reported once.
		errs := target.diagnostics()
		if strings.Index(errs, "server rebuild_ready domain=1 boot=2") > strings.Index(errs, "server domain=2 boot=1 state=stopped") ||
			strings.Count(errs, "server domain=1 boot=1 state=stopped") != 1 {
			t.Fatalf("rolling rebuild order or reporting\n%s", errs)
		}
		waitPeerConnections(t, client, 1)
		stopPeerNode(t, target)
		checkPeerDrain(t, target)
		stopPeerNode(t, client)
	})
}

// A rebuilt domain that never becomes Ready stops the rolling rebuild; the
// process keeps serving and exits with status 1.
func TestPeerWorkersLifecycleRebuildStall(t *testing.T) {
	forPeerModes(t, func(t *testing.T, mode, server, image string) {
		nodes := startPeerWorkersPair(t, mode, server, image, "", "ready", "app-drain-ms=300\n")
		client, target := nodes[0], nodes[1]
		target.waitLine("[domain 1/1] serving")
		target.waitLine("[domain 2/1] serving")
		if err := target.cmd.Process.Signal(syscall.SIGHUP); err != nil {
			t.Fatal(err)
		}
		for _, line := range []string{"server rebuild_ready domain=1 boot=2", "server rebuild domain=2 old_boot=1 boot=2",
			"server rebuild_failed domain=2 boot=2 reason=not-ready"} {
			waitDiagnostic(t, target, line)
		}
		if err := target.cmd.Process.Signal(syscall.SIGTERM); err != nil {
			t.Fatal(err)
		}
		target.wait()
		if target.err == nil || strings.Contains(target.errs, "crashed") {
			t.Fatalf("stalled rebuild must exit non-zero: %v\n%s", target.err, target.errs)
		}
		stopPeerNode(t, client)
	})
}

// A stop signal that arrives while the controller is blocked writing stats
// to a full stderr pipe (a slow log reader) must not lose the final report:
// the interrupted write used to leave stdio's error flag set, and macOS then
// failed every later fprintf, so the process exited 0 without its stopped
// domain lines and drain summary.
func TestPeerWorkersStopWhileStderrBlocked(t *testing.T) {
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
	config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\nsecurity=experimental-hmac\npsk-file=%s\n",
		strings.Repeat("b2", 16), state, port, port, key)
	path := filepath.Join(root, "peer.conf")
	if err := os.WriteFile(path, []byte(config), 0600); err != nil {
		t.Fatal(err)
	}
	for round := 0; round < 3; round++ {
		r, w, err := os.Pipe()
		if err != nil {
			t.Fatal(err)
		}
		cmd := exec.Command(server, "--peer-config", path, "--domain", "1:"+image, "--stats-ms", "1")
		cmd.Stderr = w // a real pipe that nobody reads yet
		if err := cmd.Start(); err != nil {
			t.Fatal(err)
		}
		w.Close()
		time.Sleep(400 * time.Millisecond) // stats fill the pipe; the controller blocks in write
		if err := cmd.Process.Signal(syscall.SIGTERM); err != nil {
			t.Fatal(err)
		}
		time.Sleep(200 * time.Millisecond) // the signal lands during the blocked write
		var errs strings.Builder
		copied := make(chan struct{})
		go func() { io.Copy(&errs, r); close(copied) }()
		werr := cmd.Wait()
		<-copied
		r.Close()
		text := errs.String()
		if werr != nil || !strings.Contains(text, "server domain=1 boot=1 state=stopped") ||
			!strings.Contains(text, "server drain_done=1") {
			tail := text
			if len(tail) > 2000 {
				tail = tail[len(tail)-2000:]
			}
			t.Fatalf("round %d: exit %v, final report missing; stderr tail:\n%s", round, werr, tail)
		}
	}
}

func waitDiagnostic(t *testing.T, n *node, text string) {
	t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for !strings.Contains(n.diagnostics(), text) {
		if time.Now().After(deadline) {
			t.Fatalf("%s: no %q\n%s", n.name, text, n.diagnostics())
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func stopPeerNode(t *testing.T, n *node) {
	t.Helper()
	if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
		t.Fatal(err)
	}
	n.wait()
	if n.err != nil || strings.Contains(n.errs, "crashed") || strings.Contains(strings.Join(n.output(), "\n"), "FAIL") {
		t.Fatalf("%s shutdown: %v\n%s", n.name, n.err, n.errs)
	}
}
