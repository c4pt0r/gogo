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

// budgetNodes parses the latest "server budget node=..." block of a
// --stats-ms report into node name -> key -> value.
func budgetNodes(diagnostics string) map[string]map[string]string {
	nodes := map[string]map[string]string{}
	for _, line := range strings.Split(diagnostics, "\n") {
		if !strings.HasPrefix(line, "server budget node=") {
			continue
		}
		fields := map[string]string{}
		for _, item := range strings.Fields(strings.TrimPrefix(line, "server budget ")) {
			if key, value, ok := strings.Cut(item, "="); ok {
				fields[key] = value
			}
		}
		nodes[fields["node"]] = fields
	}
	return nodes
}

func waitBudget(t *testing.T, n *node, check func(map[string]map[string]string) bool) map[string]map[string]string {
	t.Helper()
	deadline := time.Now().Add(5 * time.Second)
	for {
		nodes := budgetNodes(n.diagnostics())
		if check(nodes) {
			return nodes
		}
		if time.Now().After(deadline) {
			t.Fatalf("%s: budget report never matched\n%s", n.name, n.diagnostics())
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func localPeerConfig(t *testing.T) string {
	t.Helper()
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
	return path
}

// --limit values round-trip through --print-limits, invalid ones name their
// key, and the configured capacities are the ones the running queues report.
func TestPeerWorkersLimits(t *testing.T) {
	server, image := os.Getenv("GOGO_PEER_SERVER"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-peer-server")
	}
	set := []string{"process-bytes=96m", "domain-rx-items=100", "net-rx-bytes=4m", "channel-items=32", "max-calls=77"}
	args := []string{}
	for _, item := range set {
		args = append(args, "--limit", item)
	}
	first, err := exec.Command(server, append(args, "--print-limits")...).Output()
	if err != nil {
		t.Fatalf("print-limits: %v", err)
	}
	for _, want := range []string{"process-bytes=100663296\n", "process-control-bytes=auto\n", "domain-rx-items=100\n",
		"net-rx-bytes=4194304\n", "channel-items=32\n", "max-calls=77\n", "net-tx-bytes=33554432\n"} {
		if !strings.Contains(string(first), want) {
			t.Fatalf("print-limits lacks %q\n%s", want, first)
		}
	}
	again := []string{}
	for _, line := range strings.Split(strings.TrimSpace(string(first)), "\n") {
		again = append(again, "--limit", line)
	}
	second, err := exec.Command(server, append(again, "--print-limits")...).Output()
	if err != nil || string(second) != string(first) {
		t.Fatalf("limits did not round-trip: %v\n%s\n%s", err, first, second)
	}
	for _, bad := range []struct{ arg, field string }{
		{"channel-items=300", "channel-items"}, {"bogus=1", "bogus=1"}, {"domain-rx-bytes=1q", "domain-rx-bytes"},
		{"process-control-bytes=1k", "process-control-bytes"},
	} {
		out, err := exec.Command(server, "--limit", bad.arg, "--print-limits").CombinedOutput()
		if err == nil || !strings.Contains(string(out), "invalid --limit") || !strings.Contains(string(out), bad.field) {
			t.Fatalf("--limit %s was accepted or unnamed: %v\n%s", bad.arg, err, out)
		}
	}
	config := localPeerConfig(t)
	// total-bytes must cover the process cap plus every domain's VM limit.
	domains := []string{"--domain", "1:" + image, "--domain", "2:" + image, "--domain", "3:" + image}
	out, err := exec.Command(server, append(domains, "--peer-config", config,
		"--memory-mb", "64", "--limit", "process-bytes=64m", "--limit", "total-bytes=255m")...).CombinedOutput()
	if err == nil || !strings.Contains(string(out), "invalid --limit total-bytes") {
		t.Fatalf("undersized total-bytes accepted: %v\n%s", err, out)
	}
	args = append(append(args, domains...), "--peer-config", config, "--memory-mb", "64",
		"--limit", "total-bytes=288m", "--set", "1:test.mode=local-basic", "--stats-ms", "25")
	n := launch(t, "budget limits", exec.Command(server, args...))
	n.waitLine("[domain 1/1] local basic pass")
	nodes := waitBudget(t, n, func(nodes map[string]map[string]string) bool {
		return nodes["process"] != nil && nodes["domain.3.rx"] != nil && nodes["net.rx"] != nil && nodes["net.tx"] != nil
	})
	for _, want := range []struct{ node, key, value string }{
		{"process", "limit", "100663296"}, {"process", "control", "12582912"}, {"process", "parent", "-"},
		{"domain.1.rx", "item_limit", "100"}, {"domain.3.rx", "item_limit", "100"}, {"domain.1.rx", "parent", "process"},
		{"bridge.tx", "limit", "2097152"}, {"net.rx", "limit", "4194304"}, {"net.tx", "control", "4194304"},
	} {
		if got := nodes[want.node][want.key]; got != want.value {
			t.Fatalf("budget %s %s=%q, want %q\n%s", want.node, want.key, got, want.value, n.diagnostics())
		}
	}
	if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
		t.Fatal(err)
	}
	n.wait()
	// Teardown frees every node; a leaked charge aborts the process.
	if n.err != nil || strings.Contains(n.errs, "crashed") || strings.Contains(n.errs, "freed with") {
		t.Fatalf("budget shutdown: %v\n%s", n.err, n.errs)
	}
}

// A TLS session is charged at admission. When the process cap cannot hold
// it, the attempt is refused (no session forms) and the refusal names the
// process node and the control class; the process itself stays healthy.
func TestPeerWorkersTLSBudgetRefusal(t *testing.T) {
	server, image := os.Getenv("GOGO_PEER_TLS_SERVER"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-peer-server-tls")
	}
	root := t.TempDir()
	ca := newPeerTestCA(t, root)
	ids := []string{fmt.Sprintf("%032x", 1), fmt.Sprintf("%032x", 2)}
	ports := []int{freePort(t), freePort(t)}
	cluster := strings.Repeat("a1", 16)
	nodes := make([]*node, 2)
	for i := range nodes {
		state := filepath.Join(root, fmt.Sprintf("state%d", i))
		if err := os.Mkdir(state, 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(state, "peer.id"), []byte("gogo-peer-id-v1\n"+ids[i]+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
		config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\npeer=%s@127.0.0.1:%d\n",
			cluster, state, ports[i], ports[i], ids[1-i], ports[1-i]) + ca.leaf(t, root, ids[i], cluster)
		path := filepath.Join(root, fmt.Sprintf("peer%d.conf", i))
		if err := os.WriteFile(path, []byte(config), 0600); err != nil {
			t.Fatal(err)
		}
		nodes[i] = launch(t, fmt.Sprintf("tls budget peer%d", i), exec.Command(server, "--peer-config", path,
			"--domain", "1:"+image, "--stats-ms", "25",
			"--limit", "process-bytes=512k", "--limit", "tls-connection-bytes=1m"))
	}
	for _, n := range nodes {
		waitBudget(t, n, func(b map[string]map[string]string) bool {
			return b["process"] != nil && b["process"]["refused_control"] != "0" && b["tls"]["items"] == "0"
		})
		deadline := time.Now().Add(5 * time.Second)
		for !strings.Contains(n.diagnostics(), "server budget_refusal node=process class=control bytes=1048576") {
			if time.Now().After(deadline) {
				t.Fatalf("%s: no actionable refusal\n%s", n.name, n.diagnostics())
			}
			time.Sleep(10 * time.Millisecond)
		}
		waitPeerConnections(t, n, 0)
	}
	for _, n := range nodes {
		if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
			t.Fatal(err)
		}
		n.wait()
		if n.err != nil || strings.Contains(n.errs, "crashed") || strings.Contains(n.errs, "freed with") {
			t.Fatalf("%s shutdown: %v\n%s", n.name, n.err, n.errs)
		}
	}
}
