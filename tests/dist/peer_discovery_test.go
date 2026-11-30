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

func waitPeerDiscovery(t *testing.T, n *node, state string, peers int, served uint64) {
	t.Helper()
	deadline := time.NewTimer(10 * time.Second)
	defer deadline.Stop()
	tick := time.NewTicker(10 * time.Millisecond)
	defer tick.Stop()
	for {
		lines := strings.Split(n.diagnostics(), "\n")
		for i := len(lines) - 2; i >= 0; i-- {
			var got string
			var active, members int
			var syncs, acknowledged uint64
			if count, _ := fmt.Sscanf(lines[i], "server discovery=%s peers=%d members=%d syncs=%d served=%d", &got, &active, &members, &syncs, &acknowledged); count == 5 {
				if got == state && active == peers && members >= peers+1 && (state != "joined" || syncs > 0) && acknowledged >= served {
					return
				}
				break
			}
		}
		select {
		case <-tick.C:
		case <-n.done:
			t.Fatalf("%s exited before discovery: %v\n%s", n.name, n.err, n.errs)
		case <-deadline.C:
			t.Fatalf("%s did not reach %s with %d direct peers\n%s", n.name, state, peers, n.diagnostics())
		}
	}
}

// No static peer list: both leaves initially know the seed address. The seed's
// middle PeerID exercises discovery in both directions of Actor dial ordering.
// A joins before C exists; its next snapshot must discover the later leaf.
func TestPeerWorkersDiscovery(t *testing.T) {
	server, image := os.Getenv("GOGO_PEER_TLS_SERVER"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-peer-server-discovery")
	}
	t.Run("periodic", func(t *testing.T) { runPeerWorkersDiscovery(t, server, image, false) })
	t.Run("multiple_seeds", func(t *testing.T) { runPeerWorkersDiscovery(t, server, image, true) })
}

func runPeerWorkersDiscovery(t *testing.T, server, image string, multiple bool) {
	root := t.TempDir()
	ca := newPeerTestCA(t, root)
	cluster := strings.Repeat("a7", 16)
	ids := []string{fmt.Sprintf("%032x", 1), fmt.Sprintf("%032x", 2), fmt.Sprintf("%032x", 3)}
	ports := []int{freePort(t), freePort(t), freePort(t)}
	configs := make([]string, 3)
	for i := range configs {
		state := filepath.Join(root, fmt.Sprintf("state%d", i))
		if err := os.Mkdir(state, 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(state, "peer.id"), []byte("gogo-peer-id-v1\n"+ids[i]+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
		config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\n", cluster, state, ports[i], ports[i])
		config += ca.leaf(t, root, ids[i], cluster)
		config += fmt.Sprintf("peer-name=node%d\nallow-peer-cidr=127.0.0.0/8\nmax-peers=8\nmax-pending=8\nmax-discovery=2\ndiscovery-ms=200\n", i)
		if i == 1 {
			config += "discovery=bootstrap\n"
		} else {
			// A learns the seed ID from its certificate; C explicitly pins it.
			pin := ""
			if i == 2 {
				pin = ids[1] + "@"
			}
			config += fmt.Sprintf("discovery=join\nseed=%s127.0.0.1:%d\n", pin, ports[1])
			if i == 2 && multiple {
				// Any joined node can serve a snapshot; no special seed role.
				config += fmt.Sprintf("seed=127.0.0.1:%d\n", ports[0])
			}
		}
		configs[i] = filepath.Join(root, fmt.Sprintf("config%d", i))
		if err := os.WriteFile(configs[i], []byte(config), 0600); err != nil {
			t.Fatal(err)
		}
	}
	start := func(i int) *node {
		args := []string{"--peer-config", configs[i], "--domain", "1:" + image, "--domain", "2:" + image, "--stats-ms", "25"}
		if i != 1 {
			args = append(args, "--set", "1:test.mode=probe", "--set", "1:test.target="+ids[2-i])
		}
		return launch(t, fmt.Sprintf("discovery peer%d", i), exec.Command(server, args...))
	}
	b := start(1)
	waitPeerDiscovery(t, b, "bootstrap", 0, 0)
	a := start(0)
	waitPeerDiscovery(t, a, "joined", 1, 0)
	c := start(2)
	for _, n := range []*node{a, c} {
		n.waitLine("[domain 1/1] probe ok") // PID + integer Call/Reply to the other leaf's second domain
		waitPeerDiscovery(t, n, "joined", 2, 0)
	}
	if multiple {
		waitPeerDiscovery(t, a, "joined", 2, 1) // C committed a snapshot from its second seed A
	}
	waitPeerDiscovery(t, b, "bootstrap", 2, 1)
	for _, n := range []*node{a, b, c} {
		if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
			t.Fatal(err)
		}
		n.wait()
		if n.err != nil || strings.Contains(n.errs, "crashed") || strings.Contains(strings.Join(n.output(), "\n"), "FAIL") {
			t.Fatalf("%s shutdown: %v\n%s", n.name, n.err, n.errs)
		}
	}
}
