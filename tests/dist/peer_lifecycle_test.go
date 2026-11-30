package disttest

import (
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
