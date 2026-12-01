package disttest

import (
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"

	"gogotools/compiler"
)

func workerImage(t *testing.T) string {
	t.Helper()
	p, err := compiler.Load("../../runtime/server/test/progs/domain")
	if err != nil {
		t.Fatal(err)
	}
	image, err := compiler.Compile(p)
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(t.TempDir(), "domain.ggb")
	if err := os.WriteFile(path, image, 0600); err != nil {
		t.Fatal(err)
	}
	return path
}

func TestServerWorkerTransport(t *testing.T) {
	server := os.Getenv("GOGO_SERVER")
	if server == "" {
		t.Skip("make test-server-workers")
	}
	image := build(t, "server")
	ports := []int{freePort(t), freePort(t)}
	args := []string{"--star", "--workers", "3", "--stats-ms", "20"}
	for i, port := range ports {
		id := i + 1
		config := filepath.Join(t.TempDir(), "config")
		if err := os.WriteFile(config, []byte(fmt.Sprintf("node.token=%s\ntest.port=%d\n", token, port)), 0600); err != nil {
			t.Fatal(err)
		}
		args = append(args, "--domain", fmt.Sprintf("%d:%s", id, image), "--config", fmt.Sprintf("%d:%s", id, config))
	}
	args = append(args, "--domain", "3:"+workerImage(t), "--set", "3:test.mode=busy")
	n := launch(t, "gogo-server", exec.Command(server, args...))
	n.waitLine("[domain 1/1] listening")
	n.waitLine("[domain 2/1] listening")
	peers := make([]*peer, 2)
	pids := make([]uint32, 2)
	for i, port := range ports {
		p, err := dial(t, port, fmt.Sprintf("client-%d", i), token)
		if err != nil {
			t.Fatal(err)
		}
		defer p.c.Close()
		peers[i] = p
		pids[i] = baselineWhereis(t, p, p.server)
	}
	for round := 0; round < 20; round++ {
		for i, p := range peers {
			payload := tStr(fmt.Sprintf("domain-%d-round-%d", i, round))
			got, err := baselineCall(p, p.server, pids[i], payload)
			if err != nil || !bytes.Equal(got, payload) {
				t.Fatalf("domain %d call: %v, %x", i, err, got)
			}
		}
	}
	// Wait for a stats line with both carriers active (a fixed sleep missed
	// it on a slow runner while domain 3 kept a core busy).
	waitPeerConnections(t, n, 2)
	peers[0].c.Close()
	p := peers[1]
	payload := tStr("neighbour survived")
	got, err := baselineCall(p, p.server, pids[1], payload)
	if err != nil || !bytes.Equal(got, payload) {
		t.Fatalf("after neighbour close: %v, %x", err, got)
	}
	if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
		t.Fatal(err)
	}
	n.wait()
	if n.err != nil {
		t.Fatalf("shutdown: %v\n%s", n.err, n.errs)
	}
	if !strings.Contains(n.errs, "active=2") {
		t.Fatalf("shared reactor did not report both connections:\n%s", n.errs)
	}
	for id := 1; id <= 3; id++ {
		if !strings.Contains(n.errs, fmt.Sprintf("domain=%d boot=1 state=stopped", id)) {
			t.Errorf("missing clean shutdown for domain %d", id)
		}
	}
}

func TestServerWorkerCLI(t *testing.T) {
	server := os.Getenv("GOGO_SERVER")
	if server == "" {
		t.Skip("make test-server-workers")
	}
	image := workerImage(t)
	for _, args := range [][]string{
		{"--workers", "2", "--domain", "1:" + image},
		{"--domain", "1:" + image, "--domain", "1:" + image},
		{"--domain", "1:" + image, "--cpu-limit", "1:0"},
		{"--domain", "1:" + image, "--set", "2:wrong=domain"},
		{"--domain", "1:" + image, "--set", "1:domain.boot=9"},
		{"--domain", "1:" + image, "--blocking-threads", "0"},
		{"--domain", "1:" + image, "--blocking-threads", "65"},
		{"--domain", "1:" + image, "--blocking-queue", "0"},
		{"--domain", "1:" + image, "--blocking-bytes", "0"},
		{"--domain", "1:" + image, "--blocking-bytes", "100"},
		{"--domain", "1:" + image, "--max-actors", "0"},
		{"--domain", "1:" + image, "--max-actors", "61441"},
	} {
		out, err := exec.Command(server, append([]string{"--star"}, args...)...).CombinedOutput()
		if err == nil {
			t.Errorf("accepted invalid arguments %q: %s", args, out)
		}
		if bytes.Contains(out, []byte("Sanitizer")) || bytes.Contains(out, []byte("runtime error:")) {
			t.Errorf("invalid arguments triggered a sanitizer: %s", out)
		}
	}
	n := launch(t, "worker-cli", exec.Command(server, "--star", "--set", "9:test.tag=explicit-entry", "--domain", "9:"+image))
	n.finish("[domain 9/1] ready 9 1 explicit-entry\n")
	if n.err != nil {
		t.Fatalf("clean exit: %v\n%s", n.err, n.errs)
	}
	// --max-actors sizes every domain's actor table: main, the spawner and
	// 6 waiting actors fill 8; 20000 goes past the 16384 default.
	for _, limit := range []struct{ max, spawned string }{{"8", "6"}, {"20000", "19998"}} {
		n = launch(t, "worker-actors", exec.Command(server, "--star", "--max-actors", limit.max, "--domain", "5:"+image, "--set", "5:test.mode=actors"))
		n.wait()
		out := strings.Join(n.output(), "\n")
		if n.err != nil || !strings.Contains(out, "actors "+limit.spawned+" 2") {
			t.Fatalf("--max-actors %s: %v\n%s\n%s", limit.max, n.err, out, n.errs)
		}
	}
	// The resolve port on a one-thread, one-slot blocking pool.
	n = launch(t, "worker-resolve", exec.Command(server, "--star", "--blocking-threads", "1", "--blocking-queue", "1", "--stats-ms", "10",
		"--domain", "4:"+image, "--set", "4:test.mode=resolve", "--set", "4:test.name=localhost", "--set", "4:test.timeout=5000"))
	n.wait()
	if n.err != nil {
		t.Fatalf("resolve exit: %v\n%s", n.err, n.errs)
	}
	out := strings.Join(n.output(), "\n")
	if !strings.Contains(out, "resolve ok") || !strings.Contains(out, " 2130706433") || !strings.Contains(out, "resolve empty 0 true") {
		t.Fatalf("resolve output:\n%s\n%s", out, n.errs)
	}
	if !strings.Contains(n.errs, "server blocking threads=1 ") {
		t.Fatalf("no blocking pool stats:\n%s", n.errs)
	}
}
