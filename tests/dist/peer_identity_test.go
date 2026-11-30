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

// Identity diagnostics in real processes. Two processes can only share a
// PeerID through separate state directories holding the same peer.id (and,
// with mTLS, the same certificate); the state lock rejects reuse of one
// directory. None of these observations may evict the healthy session.

type identityPeer struct {
	id, config string
	port       int
}

// writeIdentityPeer writes one process configuration. credentials is either
// the HMAC security lines or a reused mTLS leaf for duplicate identities.
func writeIdentityPeer(t *testing.T, root, name, id, credentials, extra string) identityPeer {
	t.Helper()
	state := filepath.Join(root, "state-"+name)
	if err := os.Mkdir(state, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(state, "peer.id"), []byte("gogo-peer-id-v1\n"+id+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	p := identityPeer{id: id, port: freePort(t), config: filepath.Join(root, name+".conf")}
	config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\n", strings.Repeat("c3", 16), state, p.port, p.port)
	if err := os.WriteFile(p.config, []byte(config+credentials+extra), 0600); err != nil {
		t.Fatal(err)
	}
	return p
}

// waitDiag waits for a complete stderr line containing every fragment.
func waitDiag(t *testing.T, n *node, fragments ...string) string {
	t.Helper()
	return waitDiagLine(t, n, fmt.Sprintf("%q", fragments), func(line string) bool {
		for _, f := range fragments {
			if !strings.Contains(line, f) {
				return false
			}
		}
		return true
	})
}

// waitSummary waits for a diag_summary line whose counter key is not zero.
// Conflict lines are printed before the summary of their stats block, and
// that summary's counters may be sampled just before the conflict changed
// state, so the summary reflecting a conflict can come one block later.
func waitSummary(t *testing.T, n *node, key string) string {
	t.Helper()
	return waitDiagLine(t, n, "diag_summary "+key+">0", func(line string) bool {
		if !strings.HasPrefix(line, "server diag_summary ") {
			return false
		}
		for _, f := range strings.Fields(line) {
			if k, v, ok := strings.Cut(f, "="); ok && k == key {
				return v != "0"
			}
		}
		return false
	})
}

// waitDiagLine waits for a complete stderr line accepted by match.
func waitDiagLine(t *testing.T, n *node, what string, match func(string) bool) string {
	t.Helper()
	deadline := time.Now().Add(15 * time.Second)
	for {
		lines := strings.Split(n.diagnostics(), "\n")
		for i := len(lines) - 2; i >= 0; i-- {
			if match(lines[i]) {
				return lines[i]
			}
		}
		select {
		case <-n.done:
			t.Fatalf("%s exited before %s: %v\n%s", n.name, what, n.err, n.errs)
		default:
		}
		if time.Now().After(deadline) {
			t.Fatalf("%s: no diagnostic %s\n%s", n.name, what, n.diagnostics())
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func diagField(t *testing.T, line, key string) string {
	t.Helper()
	for _, f := range strings.Fields(line) {
		if k, v, ok := strings.Cut(f, "="); ok && k == key {
			return v
		}
	}
	t.Fatalf("missing %s in %q", key, line)
	return ""
}

func lastSummary(t *testing.T, n *node) string {
	t.Helper()
	return waitDiag(t, n, "server diag_summary ")
}

func stopIdentityNodes(t *testing.T, nodes ...*node) {
	t.Helper()
	for _, n := range nodes {
		if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
			t.Fatal(err)
		}
		n.wait()
		if n.err != nil || strings.Contains(n.errs, "crashed") || strings.Contains(strings.Join(n.output(), "\n"), "FAIL") {
			t.Fatalf("%s shutdown: %v\n%s", n.name, n.err, n.errs)
		}
	}
}

func TestPeerWorkersIdentity(t *testing.T) {
	image := os.Getenv("GOGO_PEER_WORKER_IMAGE")
	for _, mode := range []struct{ name, server string }{
		{"hmac", os.Getenv("GOGO_PEER_SERVER")}, {"tls", os.Getenv("GOGO_PEER_TLS_SERVER")},
	} {
		t.Run(mode.name, func(t *testing.T) {
			if mode.server == "" || image == "" {
				t.Skip("make test-peer-server[-tls]")
			}
			t.Run("duplicate", func(t *testing.T) { runDuplicatePeerID(t, mode.server, image, mode.name == "tls") })
			t.Run("restart", func(t *testing.T) { runHalfOpenRestart(t, mode.server, image, mode.name == "tls") })
		})
	}
	t.Run("third_party", func(t *testing.T) {
		server := os.Getenv("GOGO_PEER_TLS_SERVER")
		if server == "" || image == "" {
			t.Skip("make test-peer-server-tls")
		}
		runThirdPartyReport(t, server, image)
	})
}

// identityPair prepares acceptor A (PeerID 2) and two configurations of
// dialer B (PeerID 1) that share one identity but not one state directory.
func identityPair(t *testing.T, tls bool, extra string) (a, b1, b2 identityPeer) {
	root := t.TempDir()
	ids := []string{fmt.Sprintf("%032x", 1), fmt.Sprintf("%032x", 2)}
	credentials := make([]string, 2)
	if tls {
		ca := newPeerTestCA(t, root)
		for i := range ids {
			credentials[i] = ca.leaf(t, root, ids[i], strings.Repeat("c3", 16))
		}
	} else {
		key := filepath.Join(root, "key")
		if err := os.WriteFile(key, []byte(strings.Repeat("72", 32)+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
		credentials[0] = "security=experimental-hmac\npsk-file=" + key + "\n"
		credentials[1] = credentials[0]
	}
	a = writeIdentityPeer(t, root, "a", ids[1], credentials[1], extra)
	link := fmt.Sprintf("peer=%s@127.0.0.1:%d\n", ids[1], a.port)
	b1 = writeIdentityPeer(t, root, "b1", ids[0], credentials[0], extra+link)
	b2 = writeIdentityPeer(t, root, "b2", ids[0], credentials[0], extra+link)
	// A names the original instance's address; it never dials (higher PeerID).
	f, err := os.OpenFile(a.config, os.O_APPEND|os.O_WRONLY, 0)
	if err != nil {
		t.Fatal(err)
	}
	fmt.Fprintf(f, "peer=%s@127.0.0.1:%d\n", ids[0], b1.port)
	f.Close()
	return a, b1, b2
}

func startIdentity(t *testing.T, server, image, name string, p identityPeer, args ...string) *node {
	base := []string{"--peer-config", p.config, "--domain", "1:" + image, "--domain", "2:" + image, "--stats-ms", "25"}
	return launch(t, name, exec.Command(server, append(base, args...)...))
}

// Both processes stay up. The rival keeps being rejected while the original
// session keeps answering heartbeats. With mTLS the rival's PeerID is
// certificate-authenticated: a concurrent duplicate. An HMAC HELLO proves
// nothing, so the same evidence reads as unverified, never concurrent.
func runDuplicatePeerID(t *testing.T, server, image string, tls bool) {
	a, b1, b2 := identityPair(t, tls, "heartbeat-ms=50\nheartbeat-timeout-ms=2000\n")
	na := startIdentity(t, server, image, "A", a, "--set", "1:test.mode=probe", "--set", "1:test.target="+b1.id)
	nb1 := startIdentity(t, server, image, "B1", b1)
	na.waitLine("[domain 1/1] probe ok")
	waitPeerConnections(t, na, 1)
	nb2 := startIdentity(t, server, image, "B2", b2)
	state, counter, other := "concurrent", "concurrent", "unverified"
	if !tls {
		state, counter, other = "unverified", "unverified", "concurrent"
	}
	line := waitDiag(t, na, "server diag kind=conflict state="+state+" role=peer-id ", "peer="+b1.id)
	active, rival := diagField(t, line, "boot"), diagField(t, line, "other_boot")
	if active == strings.Repeat("0", 32) {
		t.Fatalf("active instance unknown: %s", line)
	}
	if tls {
		// The certificate authenticates the PeerID; mTLS rejects before HELLO.
		if rival != strings.Repeat("0", 32) || diagField(t, line, "verified") != "1" {
			t.Fatalf("TLS rival: %s", line)
		}
	} else if rival == active || rival == strings.Repeat("0", 32) || diagField(t, line, "verified") != "0" {
		t.Fatalf("HMAC rival boot is an unauthenticated HELLO claim: %s", line)
	}
	summary := waitSummary(t, na, counter)
	if diagField(t, summary, "authenticated") != "1" || diagField(t, summary, "disconnected") != "0" ||
		diagField(t, summary, other) != "0" {
		t.Fatalf("duplicate evicted or misclassified the healthy session: %s", summary)
	}
	waitPeerConnections(t, na, 1)
	stopIdentityNodes(t, nb2, na, nb1) // A probes B every 100 ms: stop it before its target
}

// B1 is frozen (half-open: no FIN, no heartbeat replies) before B2 starts
// with the same PeerID. Its rival is never proven concurrent; once A's
// heartbeat fences B1, B2's new boot becomes active and reads as a restart.
func runHalfOpenRestart(t *testing.T, server, image string, tls bool) {
	a, b1, b2 := identityPair(t, tls, "heartbeat-ms=100\nheartbeat-timeout-ms=600\n")
	na := startIdentity(t, server, image, "A", a)
	nb1 := startIdentity(t, server, image, "B1", b1)
	// One connection is not yet a session: B1 frozen inside its handshake
	// leaves A no active lease to see a rival against, and B2 then simply
	// connects. Wait until A has authenticated B1.
	waitSummary(t, na, "authenticated")
	waitPeerConnections(t, na, 1)
	if err := nb1.cmd.Process.Signal(syscall.SIGSTOP); err != nil {
		t.Fatal(err)
	}
	defer nb1.kill()
	nb2 := startIdentity(t, server, image, "B2", b2)
	waitDiag(t, na, "server diag kind=conflict ", "role=peer-id ", "peer="+b1.id)
	line := waitDiag(t, na, "server diag kind=conflict state=replaced role=peer-id ", "peer="+b1.id)
	summary := waitDiag(t, na, "server diag_summary ", " replaced=1 ")
	if diagField(t, summary, "concurrent") != "0" || diagField(t, summary, "authenticated") != "2" {
		t.Fatalf("restart misclassified: %s\n%s", line, summary)
	}
	waitPeerConnections(t, na, 1)
	stopIdentityNodes(t, nb2, na)
}

// S seeds A and B1; then B2 joins with B1's PeerID. S verifies both owner
// boots (a live boot conflict) and relays B2's record to A. Neither that
// metadata nor B2's rejected sessions may evict A's healthy session to B1.
func runThirdPartyReport(t *testing.T, server, image string) {
	root := t.TempDir()
	ca := newPeerTestCA(t, root)
	cluster := strings.Repeat("c3", 16)
	ids := []string{fmt.Sprintf("%032x", 1), fmt.Sprintf("%032x", 2), fmt.Sprintf("%032x", 3)}
	leaves := make([]string, 3)
	for i := range ids {
		leaves[i] = ca.leaf(t, root, ids[i], cluster)
	}
	common := "allow-peer-cidr=127.0.0.0/8\nmax-peers=8\nmax-pending=8\nmax-discovery=3\ndiscovery-ms=600\nheartbeat-ms=50\nheartbeat-timeout-ms=2000\n"
	s := writeIdentityPeer(t, root, "s", ids[2], leaves[2], common+"discovery=bootstrap\npeer-name=seed\n")
	join := fmt.Sprintf("discovery=join\nseed=127.0.0.1:%d\n", s.port)
	a := writeIdentityPeer(t, root, "a", ids[1], leaves[1], common+join+"peer-name=observer\n")
	b1 := writeIdentityPeer(t, root, "b1", ids[0], leaves[0], common+join+"peer-name=worker\n")
	b2 := writeIdentityPeer(t, root, "b2", ids[0], leaves[0], common+join+"peer-name=worker\n")
	ns := startIdentity(t, server, image, "S", s)
	waitPeerDiscovery(t, ns, "bootstrap", 0, 0)
	na := startIdentity(t, server, image, "A", a, "--peer-diag", "all")
	waitPeerDiscovery(t, na, "joined", 1, 0)
	nb1 := startIdentity(t, server, image, "B1", b1)
	waitPeerDiscovery(t, na, "joined", 2, 0)
	original := waitDiag(t, na, "server diag kind=member ", "peer="+b1.id, "verified=1 connected=1 ")
	boot1 := diagField(t, original, "boot")
	nb2 := startIdentity(t, server, image, "B2", b2)
	conflict := waitDiag(t, ns, "server diag kind=conflict state=live role=boot ", "peer="+b1.id)
	if diagField(t, conflict, "boot") == diagField(t, conflict, "other_boot") ||
		diagField(t, conflict, "name") != "worker" || diagField(t, conflict, "other_name") != "worker" {
		t.Fatalf("seed boot conflict must name both instances: %s", conflict)
	}
	boot2 := diagField(t, conflict, "boot")
	if boot2 == boot1 {
		boot2 = diagField(t, conflict, "other_boot")
	}
	// A learns B2's record from the seed (or, later, from B2 itself); either
	// way the healthy B1 session and its pinned owner record remain.
	waitDiag(t, na, "server diag kind=member ", "peer="+b1.id, "boot="+boot2)
	waitDiag(t, na, "server diag kind=conflict ", "role=peer-id ", "peer="+b1.id, "boot="+boot1)
	still := waitDiag(t, na, "server diag kind=candidate state=active ", "peer="+b1.id)
	if diagField(t, still, "boot") != boot1 {
		t.Fatalf("A replaced its healthy session: %s", still)
	}
	waitDiag(t, na, "server diag kind=member ", "peer="+b1.id, "boot="+boot1, "verified=1 connected=1 ")
	summary := lastSummary(t, na)
	if diagField(t, summary, "disconnected") != "0" {
		t.Fatalf("third-party metadata evicted a healthy session: %s", summary)
	}
	waitPeerConnections(t, na, 2)
	stopIdentityNodes(t, nb2, nb1, na, ns)
}
