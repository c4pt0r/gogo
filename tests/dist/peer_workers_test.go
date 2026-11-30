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
	// Runtime rejects a second process holding the same identity lock.
	out, err := exec.Command(server, "--peer-config", configs[0], "--domain", "1:"+image).CombinedOutput()
	if err == nil {
		t.Fatalf("duplicate identity lock accepted: %s", out)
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
}
