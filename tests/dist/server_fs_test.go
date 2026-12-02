package disttest

// gogo/fs on the server runtime (runtime/server/fs.h): the golden fs
// programs of tests/golden (the ones with an fsroot file) run on gogo-server
// (--star and peer mode) with --fs mounts and must print what gogovm prints
// (expected.out; expected.err lines on stderr), and the --fs / --limit
// command line refuses what it must. make test-server-fs sets
// GOGO_SERVER and GOGO_PEER_SERVER.

import (
	"bytes"
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"syscall"
	"testing"
	"time"

	"gogotools/compiler"
)

type fsGolden struct {
	name, dir string
	mark      string
	quota     string // gogovm --fs-quota from vmargs: each mount's quota=
}

func fsGoldens(t *testing.T) []fsGolden {
	t.Helper()
	dirs, err := filepath.Glob(filepath.Join("..", "golden", "*"))
	if err != nil {
		t.Fatal(err)
	}
	var out []fsGolden
	for _, dir := range dirs {
		mark, err := os.ReadFile(filepath.Join(dir, "fsroot"))
		if err != nil {
			continue
		}
		// Programs that load modules (code loading) or read stdin are
		// not file-system goldens.
		if _, err := os.Stat(filepath.Join(dir, "mods")); err == nil {
			continue
		}
		if _, err := os.Stat(filepath.Join(dir, "input")); err == nil {
			continue
		}
		// vmargs: --fs-quota maps to each mount's quota= (gogovm: each
		// medium holds at most that much); --without names board drivers
		// a server has none of; any other flag cannot be reproduced on a
		// server, and the test says so.
		quota := ""
		slow := false
		if b, err := os.ReadFile(filepath.Join(dir, "vmargs")); err == nil {
			f := strings.Fields(string(b))
			for i := 0; i < len(f); i++ {
				if f[i] == "--fs-quota" && i+1 < len(f) {
					quota = f[i+1]
					i++
				} else if f[i] == "--without" && i+1 < len(f) {
					i++ // board drivers a server domain never has (mic, speaker)
				} else if f[i] == "--io-helper" && i+1 < len(f) {
					i++ // the board's I/O helper: a server domain's calls are asynchronous anyway
				} else if f[i] == "--io-delay-ms" && i+1 < len(f) {
					slow = true // a simulated slow card: timing a server cannot reproduce
					i++
				} else {
					t.Fatalf("%s: vmargs %q has no server equivalent", dir, f[i])
				}
			}
		}
		if slow {
			continue
		}
		out = append(out, fsGolden{filepath.Base(dir), dir, string(mark), quota})
	}
	if len(out) < 5 {
		t.Fatalf("only %d fs goldens found", len(out))
	}
	return out
}

func compileGolden(t *testing.T, dir string, wide bool) string {
	t.Helper()
	p, err := compiler.Config{}.Load(dir)
	if err != nil {
		t.Fatal(err)
	}
	image, err := compiler.CompileWithOptions(p, compiler.CompileOptions{WideIdentity: wide})
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(t.TempDir(), "prog.ggb")
	if err := os.WriteFile(path, image, 0o600); err != nil {
		t.Fatal(err)
	}
	return path
}

// fsRoots makes flash/ (and sd/) and the seed files of an fsroot file;
// returns the --fs arguments for domain 1.
func fsRoots(t *testing.T, mark, quota string) []string {
	t.Helper()
	root := t.TempDir()
	if err := os.Chmod(root, 0o755); err != nil {
		t.Fatal(err)
	}
	media := []string{"flash"}
	for _, line := range strings.Split(mark, "\n") {
		if rest, ok := strings.CutPrefix(line, "file "); ok {
			p := filepath.Join(root, rest)
			if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(p, []byte("seed"), 0o644); err != nil {
				t.Fatal(err)
			}
		} else if slices.Contains(strings.Fields(line), "sd") && !slices.Contains(media, "sd") {
			media = append(media, "sd")
		}
	}
	var args []string
	for _, m := range media {
		dir := filepath.Join(root, m)
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		opt := ""
		if quota != "" {
			opt = ",quota=" + quota
		}
		args = append(args, "--fs", "1:/"+m+"="+dir+opt)
	}
	return args
}

func checkGoldenOutput(t *testing.T, dir string, stdout, stderr []byte) {
	t.Helper()
	want, err := os.ReadFile(filepath.Join(dir, "expected.out"))
	if err != nil {
		t.Fatal(err)
	}
	var got bytes.Buffer
	for _, line := range strings.SplitAfter(string(stdout), "\n") {
		if line == "" {
			continue
		}
		got.WriteString(strings.TrimPrefix(line, "[domain 1/1] "))
	}
	if !bytes.Equal(got.Bytes(), want) {
		t.Errorf("stdout differs from gogovm's\n--- got ---\n%s--- want ---\n%s--- stderr ---\n%s", got.Bytes(), want, stderr)
	}
	if exp, err := os.ReadFile(filepath.Join(dir, "expected.err")); err == nil {
		for _, line := range strings.Split(string(exp), "\n") {
			if line != "" && !strings.Contains(string(stderr), line) {
				t.Errorf("stderr lacks %q\n%s", line, stderr)
			}
		}
	}
}

func TestServerFsGolden(t *testing.T) {
	server := os.Getenv("GOGO_SERVER")
	if server == "" {
		t.Skip("make test-server-fs")
	}
	for _, g := range fsGoldens(t) {
		t.Run(g.name, func(t *testing.T) {
			image := compileGolden(t, g.dir, false)
			// fs-open 4: the board's (and gogovm's) open-file limit, so that
			// TooMany comes where it comes there.
			args := append([]string{"--star", "--domain", "1:" + image, "--stats-ms", "50", "--limit", "fs-open=4"}, fsRoots(t, g.mark, g.quota)...)
			ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
			defer cancel()
			cmd := exec.CommandContext(ctx, server, args...)
			var stdout, stderr bytes.Buffer
			cmd.Stdout, cmd.Stderr = &stdout, &stderr
			err := cmd.Run()
			// gogovm's board always has /sd (NotMounted without a card); a
			// server domain has only the mounts it is given, and an image
			// that requires one it lacks is refused (fs.h, book 9).
			if !strings.Contains(g.mark, "sd") && strings.Contains(stderr.String(), "image requires /sd, which this VM lacks") {
				if err == nil {
					t.Errorf("refused image: exit status 0")
				}
				return
			}
			_, fail := os.Stat(filepath.Join(g.dir, "exitfail"))
			if fail != nil && err != nil {
				t.Errorf("gogo-server --star: %v\n%s", err, stderr.Bytes())
			}
			if !strings.Contains(stderr.String(), "server fs domain=1 ") && strings.Contains(stderr.String(), "server blocking") {
				t.Errorf("no fs stats line\n%s", stderr.Bytes())
			}
			checkGoldenOutput(t, g.dir, stdout.Bytes(), stderr.Bytes())
		})
	}
}

func TestServerFsGoldenPeer(t *testing.T) {
	server := os.Getenv("GOGO_PEER_SERVER")
	if server == "" {
		t.Skip("make test-server-fs")
	}
	for _, g := range fsGoldens(t) {
		t.Run(g.name, func(t *testing.T) {
			want, err := os.ReadFile(filepath.Join(g.dir, "expected.out"))
			if err != nil {
				t.Fatal(err)
			}
			image := compileGolden(t, g.dir, true)
			root := t.TempDir()
			state, key := filepath.Join(root, "state"), filepath.Join(root, "key")
			if err := os.Mkdir(state, 0o700); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(key, []byte(strings.Repeat("73", 32)+"\n"), 0o600); err != nil {
				t.Fatal(err)
			}
			port := freePort(t)
			config := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\nsecurity=experimental-hmac\npsk-file=%s\n",
				strings.Repeat("c3", 16), state, port, port, key)
			path := filepath.Join(root, "peer.conf")
			if err := os.WriteFile(path, []byte(config), 0o600); err != nil {
				t.Fatal(err)
			}
			args := append([]string{"--peer-config", path, "--domain", "1:" + image, "--limit", "fs-open=4"}, fsRoots(t, g.mark, g.quota)...)
			n := launch(t, "gogo-server "+g.name, exec.Command(server, args...))
			// A peer domain waits for peer calls after main: wait for the
			// whole expected output, then stop the process.
			lines := strings.Split(strings.TrimSuffix(string(want), "\n"), "\n")
			deadline := time.Now().Add(20 * time.Second)
			for len(n.output()) < len(lines) && time.Now().Before(deadline) {
				select {
				case <-n.more:
				case <-n.done:
				case <-time.After(50 * time.Millisecond):
				}
				if n.err != nil {
					break
				}
			}
			time.Sleep(100 * time.Millisecond) // anything printed after it would show
			n.cmd.Process.Signal(syscall.SIGTERM)
			n.wait()
			if !strings.Contains(g.mark, "sd") && strings.Contains(n.errs, "image requires /sd, which this VM lacks") {
				return // refused, as in the star
			}
			var out bytes.Buffer
			for _, l := range n.output() {
				out.WriteString(strings.TrimPrefix(l, "[domain 1/1] ") + "\n")
			}
			checkGoldenOutput(t, g.dir, out.Bytes(), []byte(n.errs))
		})
	}
}

// The command line: refusals with a reason, and --print-limits.
func TestServerFsCLI(t *testing.T) {
	server := os.Getenv("GOGO_SERVER")
	if server == "" {
		t.Skip("make test-server-fs")
	}
	image := compileGolden(t, filepath.Join("..", "golden", "fs_basic"), false)
	root := t.TempDir()
	if err := os.Chmod(root, 0o755); err != nil {
		t.Fatal(err)
	}
	inner := filepath.Join(root, "inner")
	open := filepath.Join(root, "open")
	for _, d := range []string{inner, open} {
		if err := os.Mkdir(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.Chmod(open, 0o777); err != nil {
		t.Fatal(err)
	}
	cases := []struct {
		args []string
		want string
	}{
		{[]string{"--fs", "1:/flash=" + root, "--fs", "1:/sd=" + inner}, "nested"},
		{[]string{"--fs", "1:/flash=" + root, "--fs", "1:/sd=" + root}, "same directory"},
		{[]string{"--fs", "1:/flash=" + open}, "writable by group or others"},
		{[]string{"--fs", "2:/flash=" + root}, "names no declared domain"},
		{[]string{"--fs", "1:/flash=" + root, "--fs", "1:/flash=" + inner}, "given twice"},
		{[]string{"--fs", "1:/data=" + root}, "/flash or /sd"},
		{[]string{"--fs", "1:/flash=" + root + ",quota=x"}, "bad quota"},
		{[]string{"--fs", "1:/flash=" + filepath.Join(root, "none")}, "cannot open"},
		{[]string{"--limit", "fs-open=0"}, "invalid --limit fs-open=0"},
		{[]string{"--fs", "1:/flash=" + root, "--blocking-bytes", "60000"}, "--blocking-bytes must be at least"},
		{[]string{"--limit", "fs-open=4097"}, "invalid --limit"},
	}
	for _, c := range cases {
		cmd := exec.Command(server, append([]string{"--star", "--domain", "1:" + image}, c.args...)...)
		out, err := cmd.CombinedOutput()
		if err == nil || !strings.Contains(string(out), c.want) {
			t.Errorf("%v: %v, want a refusal with %q\n%s", c.args, err, c.want, out)
		}
	}
	out, err := exec.Command(server, "--limit", "fs-open=128", "--limit", "fs-timeout-ms=2500", "--print-limits").CombinedOutput()
	if err != nil || !strings.Contains(string(out), "fs-open=128\nfs-timeout-ms=2500\n") {
		t.Errorf("--print-limits: %v\n%s", err, out)
	}
	// Read-only and a quota through the command line.
	dir := filepath.Join(root, "ro")
	if err := os.Mkdir(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	prog := writeFsProg(t, `package main

import "gogo/fs"

func main() {
	println("write", int(fs.WriteFile("/flash/x", "data")))
	println("mkdir", int(fs.Mkdir("/flash/d")))
	_, err := fs.ReadFile("/flash/seed", 10)
	println("read", int(err))
	sp, _ := fs.Usage("/flash")
	println("total", sp.Total)
}
`)
	if err := os.WriteFile(filepath.Join(dir, "seed"), []byte("s"), 0o644); err != nil {
		t.Fatal(err)
	}
	out, err = exec.Command(server, "--star", "--domain", "1:"+prog, "--fs", "1:/flash="+dir+",ro,quota=1m").CombinedOutput()
	want := "[domain 1/1] write 18\n[domain 1/1] mkdir 18\n[domain 1/1] read 0\n[domain 1/1] total 1048576\n"
	if err != nil || !strings.HasPrefix(string(out), want) {
		t.Errorf("ro mount: %v\n%s\nwant prefix\n%s", err, out, want)
	}
}

func writeFsProg(t *testing.T, src string) string {
	t.Helper()
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "main.gg"), []byte(src), 0o644); err != nil {
		t.Fatal(err)
	}
	return compileGolden(t, dir, false)
}
