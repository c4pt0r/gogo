package disttest

// gogo-server's command line (platform/unix/server_main.c, book chapter
// 24): the help and its tiers, usage errors, -x as --x, the explicit modes,
// the subcommands and their old spellings, and the old program names
// (aliases for one release). GOGO_SERVER (make test-server-workers).

import (
	"bytes"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func serverBin(t *testing.T) string {
	t.Helper()
	server := os.Getenv("GOGO_SERVER")
	if server == "" {
		t.Skip("make test-server-workers")
	}
	return server
}

// run returns the exit status, stdout and stderr of bin args.
func runServer(t *testing.T, bin string, args ...string) (int, string, string) {
	t.Helper()
	cmd := exec.Command(bin, args...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	err := cmd.Run()
	code := 0
	if err != nil {
		exit, ok := err.(*exec.ExitError)
		if !ok {
			t.Fatalf("%s %q: %v", bin, args, err)
		}
		code = exit.ExitCode()
	}
	for _, bad := range []string{"Sanitizer", "runtime error:"} {
		if strings.Contains(stderr.String(), bad) {
			t.Fatalf("%q: %s", args, stderr.String())
		}
	}
	return code, stdout.String(), stderr.String()
}

func TestServerModeHelp(t *testing.T) {
	server := serverBin(t)
	var first string
	for _, h := range [][]string{{"-h"}, {"-help"}, {"--help"}, {"help"}} {
		code, out, errs := runServer(t, server, h...)
		if code != 0 || errs != "" {
			t.Fatalf("%v: exit %d, stderr %q", h, code, errs)
		}
		if first == "" {
			first = out
		} else if out != first {
			t.Errorf("%v prints another help", h)
		}
	}
	for _, want := range []string{"Usage:", "\nStart:", "\nCluster:", "\nResources:", "\nPlacement (Linux):", "\nOperations:", "\nExamples:",
		"--peer-config FILE", "--star", "init-id DIR", "limits", "--limit KEY=VALUE", "'gogo-server limits'"} {
		if !strings.Contains(first, want) {
			t.Errorf("help lacks %q", want)
		}
	}
	// Maintainer flags and the buffer keys stay out of the usual help.
	for _, hidden := range []string{"--budget", "--workers", "--rebuild-on-usr1", "domain-rx-items", "max-calls", "gogoserver"} {
		if strings.Contains(first, hidden) {
			t.Errorf("help shows %q", hidden)
		}
	}
	code, all, _ := runServer(t, server, "--help-all")
	for _, want := range []string{"--budget", "--workers", "--rebuild-on-usr1", "--init-peer-id", "--print-limits", "gogoserver"} {
		if code != 0 || !strings.Contains(all, want) {
			t.Errorf("--help-all lacks %q (exit %d)", want, code)
		}
	}
	for _, line := range strings.Split(first+all, "\n") {
		if len(line) > 100 {
			t.Errorf("help line over 100 columns: %q", line)
		}
	}
}

// A usage error is one line saying what is wrong, then the hint; exit 1.
func TestServerModeUsageErrors(t *testing.T) {
	server := serverBin(t)
	image := workerImage(t)
	for _, c := range []struct {
		args []string
		want string
	}{
		{nil, "missing a mode"},
		{[]string{"--domain", "1:" + image}, "missing a mode"},
		{[]string{"--bogus", "x"}, "unknown flag --bogus"},
		{[]string{"frobnicate"}, "unknown command frobnicate"},
		{[]string{"--star", "--domain"}, "--domain needs a value"},
		{[]string{"--star", "--peer-config", "/nonexistent", "--domain", "1:" + image}, "exclude each other"},
		{[]string{"--star", "--peer-diag", "all", "--domain", "1:" + image}, "--peer-diag is for peer mode"},
		{[]string{"--star", "--limit", "max-calls=10", "--domain", "1:" + image}, "--limit is for peer mode"},
		{[]string{"--star", "--workers", "2", "--domain", "1:" + image}, "--workers 2 does not match"},
		{[]string{"--star", "--max-actors", "61441", "--domain", "1:" + image}, "--max-actors must be 1..61440"},
		{[]string{"limits", "--domain", "1:" + image}, "limits takes only --limit"},
		{[]string{"init-id"}, "init-id takes one argument"},
		{[]string{"--io-threads", "2", "--io-threads", "3", "--domain", "1:" + image}, "--io-threads given twice"},
	} {
		code, out, errs := runServer(t, server, c.args...)
		lines := strings.Split(strings.TrimSuffix(errs, "\n"), "\n")
		if code != 1 || out != "" || len(lines) != 2 || !strings.HasPrefix(lines[0], "gogo-server: ") ||
			!strings.Contains(lines[0], c.want) || lines[1] != "Run 'gogo-server -h' for usage." {
			t.Errorf("%q: exit %d, want 1 and %q\nstdout %q\nstderr %q", c.args, code, c.want, out, errs)
		}
	}
}

// The star runs compact images and refuses wide ones by name; -x is --x.
func TestServerModeStar(t *testing.T) {
	server := serverBin(t)
	image := workerImage(t)
	n := launch(t, "star", exec.Command(server, "-star", "-set", "9:test.tag=single-dash", "-workers", "1", "-domain", "9:"+image))
	n.finish("[domain 9/1] ready 9 1 single-dash\n")
	if n.err != nil {
		t.Fatalf("clean exit: %v\n%s", n.err, n.errs)
	}
	wide := compileGolden(t, filepath.Join("..", "golden", "fs_basic"), true)
	code, _, errs := runServer(t, server, "--star", "--domain", "1:"+wide)
	if code != 1 || !strings.Contains(errs, "domain 1 image is built for peer mode") ||
		!strings.Contains(errs, "gogo build -actor-identity compact") {
		t.Errorf("a wide image in the star: exit %d\n%s", code, errs)
	}
}

// init-id and limits, and their old spellings, print the same.
func TestServerModeSubcommands(t *testing.T) {
	server := serverBin(t)
	state := filepath.Join(t.TempDir(), "state")
	if err := os.Mkdir(state, 0o700); err != nil {
		t.Fatal(err)
	}
	code, id, errs := runServer(t, server, "init-id", state)
	if code != 0 || len(strings.TrimSpace(id)) != 32 {
		t.Fatalf("init-id: exit %d %q %s", code, id, errs)
	}
	if code, old, _ := runServer(t, server, "--init-peer-id", state); code != 0 || old != id {
		t.Errorf("--init-peer-id: exit %d %q, want %q", code, old, id)
	}
	code, limits, errs := runServer(t, server, "limits", "-limit", "max-calls=100", "--limit", "fs-open=8")
	if code != 0 || !strings.Contains(limits, "max-calls=100\n") || !strings.HasSuffix(limits, "fs-open=8\nfs-timeout-ms=0\n") {
		t.Fatalf("limits: exit %d\n%s%s", code, limits, errs)
	}
	if code, old, _ := runServer(t, server, "--limit", "max-calls=100", "--limit", "fs-open=8", "--print-limits"); code != 0 || old != limits {
		t.Errorf("--print-limits differs from limits:\n%s", old)
	}
	if code, _, errs := runServer(t, server, "limits", "--limit", "no-such-key=1"); code != 1 || !strings.Contains(errs, "'gogo-server limits' lists the keys") {
		t.Errorf("limits with a bad key: exit %d\n%s", code, errs)
	}
}

// The old names run gogo-server with their defaults for one release,
// say so once on stderr, and name themselves in errors.
func TestServerAliases(t *testing.T) {
	server := serverBin(t)
	abs, err := filepath.Abs(server)
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	for _, name := range []string{"gogoserver", "gogopeer", "gogopeer-tls"} {
		if err := os.Symlink(abs, filepath.Join(dir, name)); err != nil {
			t.Fatal(err)
		}
	}
	image := workerImage(t)
	// gogoserver is the star.
	n := launch(t, "gogoserver", exec.Command(filepath.Join(dir, "gogoserver"), "--set", "3:test.tag=alias", "--domain", "3:"+image))
	n.finish("[domain 3/1] ready 3 1 alias\n")
	if n.err != nil || !strings.Contains(n.errs, "gogoserver: this name is deprecated and goes in a later release: use gogo-server --star") {
		t.Fatalf("gogoserver: %v\n%s", n.err, n.errs)
	}
	code, _, errs := runServer(t, filepath.Join(dir, "gogoserver"), "--peer-config", "/x", "--domain", "1:"+image)
	if code != 1 || !strings.Contains(errs, "gogoserver: --peer-config is for peer mode") {
		t.Errorf("gogoserver --peer-config: exit %d\n%s", code, errs)
	}
	for _, name := range []string{"gogopeer", "gogopeer-tls"} {
		code, _, errs := runServer(t, filepath.Join(dir, name), "--domain", "1:"+image)
		lines := strings.Split(strings.TrimSuffix(errs, "\n"), "\n")
		if code != 1 || len(lines) != 3 || lines[0] != name+": this name is deprecated and goes in a later release: use gogo-server" ||
			!strings.HasPrefix(lines[1], name+": missing a mode") || lines[2] != "Run '"+name+" -h' for usage." {
			t.Errorf("%s without a mode: exit %d\n%s", name, code, errs)
		}
		if code, out, _ := runServer(t, filepath.Join(dir, name), "-h"); code != 0 || !strings.Contains(out, "gogo-server --peer-config") {
			t.Errorf("%s -h: exit %d", name, code)
		}
	}
}

// A build without TLS (make server PEER_TLS=0) refuses mutual-tls at
// startup, and its gogopeer-tls name refuses to start at all.
// GOGO_SERVER_NOTLS (make test-server-notls).
func TestServerNoTLS(t *testing.T) {
	server, image := os.Getenv("GOGO_SERVER_NOTLS"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-server-notls")
	}
	root := t.TempDir()
	state := filepath.Join(root, "state")
	if err := os.Mkdir(state, 0o700); err != nil {
		t.Fatal(err)
	}
	conf := filepath.Join(root, "peer.conf")
	text := "cluster=" + strings.Repeat("a1", 16) + "\nstate-dir=" + state + "\nlisten=127.0.0.1:47111\nadvertise=127.0.0.1:47111\n" +
		"security=mutual-tls\ntls-cert-file=" + root + "/a.pem\ntls-key-file=" + root + "/a.key\ntls-ca-file=" + root + "/ca.pem\n"
	if err := os.WriteFile(conf, []byte(text), 0o600); err != nil {
		t.Fatal(err)
	}
	code, _, errs := runServer(t, server, "--peer-config", conf, "--domain", "1:"+image)
	if code != 1 || !strings.Contains(errs, "gogo-server: security=mutual-tls, but this build has no TLS") {
		t.Errorf("mutual-tls without TLS: exit %d\n%s", code, errs)
	}
	abs, err := filepath.Abs(server)
	if err != nil {
		t.Fatal(err)
	}
	alias := filepath.Join(root, "gogopeer-tls")
	if err := os.Symlink(abs, alias); err != nil {
		t.Fatal(err)
	}
	code, _, errs = runServer(t, alias, "--peer-config", conf, "--domain", "1:"+image)
	if code != 1 || !strings.Contains(errs, "gogopeer-tls: this build has no TLS") {
		t.Errorf("gogopeer-tls without TLS: exit %d\n%s", code, errs)
	}
}
