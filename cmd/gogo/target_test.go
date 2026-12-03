package main

import (
	"bytes"
	"errors"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// The target: --target, else the gogo.toml of the program's directory
// or the nearest above it (up to the repository root), else host.
func TestResolveTarget(t *testing.T) {
	root := t.TempDir()
	writeFiles(t, root, map[string]string{
		".git/HEAD":           "ref: x\n",
		"proj/gogo.toml":      "# the board\ntarget = \"sticks3\"  # here\nport = \"/dev/cu.x\"\n",
		"proj/app/main.gg":    "package main\nfunc main() {}\n",
		"proj/tool.gg":        "package main\nfunc main() {}\n",
		"plain/main.gg":       "package main\nfunc main() {}\n",
		"vm/gogo.toml":        "[vm]\nactor_memory = \"64K\"\nmax_actors = 10\n",
		"vm/main.gg":          "package main\nfunc main() {}\n",
		"bad/gogo.toml":       "target = \"stick3\"\n",
		"runner/gogo.toml":    "target = \"sticks3\"\nrunner = \"device\"\n",
		"unquoted/gogo.toml":  "target = sticks3\n",
		"section/gogo.toml":   "[build]\n",
		"badvm/gogo.toml":     "[vm]\nstack = \"1K\"\n",
		"boardkey/gogo.toml":  "target = \"sticks3\"\nboard = \"x.toml\"\n",
		"serverkey/gogo.toml": "server = \"/opt/gogo-server\"\n",
		"hatboard/gogo.toml":  "target = \"rpi-whisplay\"\nboard = \"x.toml\"\n",
		"pi/gogo.toml":        "target = \"rpi\"\nboard = \"hats/my.toml\"\nserver = \"/opt/gogo-server\"\nport = \"ssh://pi\"\n",
	})
	toml := filepath.Join(root, "proj", "gogo.toml")
	cases := []struct {
		flag, program, name, from, port string
	}{
		{"", filepath.Join(root, "proj", "app"), "sticks3", "gogo.toml at " + toml, "/dev/cu.x"},
		{"", filepath.Join(root, "proj", "app", "main.gg"), "sticks3", "gogo.toml at " + toml, "/dev/cu.x"},
		{"", filepath.Join(root, "proj", "tool.gg"), "sticks3", "gogo.toml at " + toml, "/dev/cu.x"},
		{"host", filepath.Join(root, "proj", "tool.gg"), "host", "--target", "/dev/cu.x"},
		{"", filepath.Join(root, "plain", "main.gg"), "host", "default", ""},
		{"cardputer", filepath.Join(root, "plain"), "cardputer", "--target", ""},
		{"", filepath.Join(root, "vm"), "host", "default", ""},
	}
	for _, c := range cases {
		got, err := resolveTarget(c.flag, c.flag != "", c.program)
		if err != nil || got.name != c.name || got.from != c.from || got.port != c.port {
			t.Errorf("resolveTarget(%q, %s) = %+v, %v; want %s from %s, port %q", c.flag, c.program, got, err, c.name, c.from, c.port)
		}
	}
	if got, _ := resolveTarget("", false, filepath.Join(root, "vm")); got.vm["actor_memory"] != "64K" || got.vm["max_actors"] != "10" {
		t.Errorf("[vm]: %v", got.vm)
	}
	// A Raspberry Pi target: board (relative to the gogo.toml) and server.
	if got, err := resolveTarget("", false, filepath.Join(root, "pi")); err != nil || got.name != "rpi" ||
		got.profile != filepath.Join(root, "pi", "hats", "my.toml") || got.server != "/opt/gogo-server" ||
		got.port != "ssh://pi" || !got.linuxBoard() || !got.wide() || got.board() {
		t.Errorf("rpi gogo.toml: %+v, %v", got, err)
	}
	// The search stops at the repository root: a gogo.toml above it does
	// not count.
	outer := t.TempDir()
	writeFiles(t, outer, map[string]string{"gogo.toml": "target = \"sticks3\"\n", "repo/.git/HEAD": "x\n", "repo/a/main.gg": "package main\n"})
	if got, _ := resolveTarget("", false, filepath.Join(outer, "repo", "a", "main.gg")); got.name != "host" || got.from != "default" {
		t.Errorf("past the repository root: %+v", got)
	}
	errs := []struct{ flag, dir, want string }{
		{"stick3", "plain", `unknown target "stick3" (--target); did you mean "sticks3"?; the targets are host, sticks3, cardputer, rpi, rpi-whisplay, rpi-whisplay-joy`},
		{"rpi-whisply", "plain", `did you mean "rpi-whisplay"?`},
		{"", "bad", `unknown target "stick3" (in ` + filepath.Join(root, "bad", "gogo.toml") + `); did you mean "sticks3"?`},
		{"", "runner", "gogo.toml:2: unknown key runner (gogo.toml has target, port, board, server and a [vm] section)"},
		{"", "boardkey", "gogo.toml:2: board is for target rpi (a custom Raspberry Pi HAT profile); the target is sticks3"},
		{"", "serverkey", "gogo.toml:1: server is for a Raspberry Pi target (rpi, rpi-<hat>); the target is host"},
		{"", "hatboard", `gogo.toml:2: a custom board profile goes with target = "rpi" (it extends rpi), not rpi-whisplay`},
		{"", "unquoted", `the value of target must be quoted: target = "sticks3"`},
		{"", "section", "unknown section [build]"},
		{"", "badvm", "unknown [vm] key stack"},
	}
	for _, e := range errs {
		if _, err := resolveTarget(e.flag, e.flag != "", filepath.Join(root, e.dir)); err == nil || !strings.Contains(err.Error(), e.want) {
			t.Errorf("%s %q: %v\nwant %s", e.dir, e.flag, err, e.want)
		}
	}
}

// gogo env says the target and where it came from.
func TestEnvTarget(t *testing.T) {
	dir := t.TempDir()
	writeFiles(t, dir, map[string]string{".git/HEAD": "x\n", "b/gogo.toml": "target = \"cardputer\"\nport = \"/dev/ttyACM0\"\n"})
	t.Chdir(filepath.Join(dir, "b"))
	var out bytes.Buffer
	if err := envCmd(nil, &out); err != nil {
		t.Fatal(err)
	}
	toml := filepath.Join(dir, "b", "gogo.toml")
	if real, err := filepath.EvalSymlinks(toml); err == nil && !strings.Contains(out.String(), toml) {
		toml = real
	}
	for _, want := range []string{"target    cardputer (gogo.toml at " + toml + ")\n", "port      /dev/ttyACM0 (gogo.toml at ", "run       build, flash and show the output of the cardputer connected\n"} {
		if !strings.Contains(out.String(), want) {
			t.Errorf("gogo env lacks %q:\n%s", want, out.String())
		}
	}
	out.Reset()
	if err := envCmd([]string{"--target", "host"}, &out); err != nil || !strings.Contains(out.String(), "target    host (--target)\n") || !strings.Contains(out.String(), "run       on this computer") {
		t.Errorf("gogo env --target host: %v\n%s", err, out.String())
	}
	t.Chdir(dir)
	out.Reset()
	if err := envCmd(nil, &out); err != nil || !strings.Contains(out.String(), "target    host (default)\n") {
		t.Errorf("gogo env: %v\n%s", err, out.String())
	}
}

// Using what the target does not have is a compile error naming the
// package or the call.
func TestTargetChecks(t *testing.T) {
	dir := t.TempDir()
	writeFiles(t, dir, map[string]string{
		".git/HEAD":      "x\n",
		"peer/main.gg":   "package main\n\nimport \"gogo/peer\"\n\nfunc main() { _, _ = peer.Door(\"p\", 1, 0) }\n",
		"kbd/main.gg":    "package main\n\nimport \"gogo/port\"\n\nfunc main() {\n\t_, _ = port.Open(\"kbd\", 1)\n}\n",
		"sd/main.gg":     "package main\n\nimport \"gogo/fs\"\n\nfunc main() { _, _ = fs.ReadFile(\"/sd/a\", 1) }\n",
		"own/main.gg":    "package main\n\nimport \"gogo/port\"\n\nfunc main() { _, _ = port.Open(\"acme.dice\", 1) }\n",
		"udp/main.gg":    "package main\n\nimport \"gogo/port\"\n\nfunc main() { _, _ = port.Open(\"udp\", 1) }\n",
		"screen/main.gg": "package main\n\nimport \"gogo/port\"\n\nfunc main() { _, _ = port.Open(\"screen\", 1) }\n",
	})
	out := filepath.Join(t.TempDir(), "a.ggb")
	cases := []struct {
		prog, target, want string
	}{
		{"peer", "sticks3", "gogo/peer is not available on target sticks3 (available on server targets (host, rpi, rpi-whisplay, rpi-whisplay-joy))\n(target sticks3, from --target; see 'gogo help target')"},
		{"peer", "cardputer", "gogo/peer is not available on target cardputer (available on server targets (host, rpi, rpi-whisplay, rpi-whisplay-joy))"},
		{"peer", "host", ""},
		{"peer", "rpi-whisplay", ""}, // //gogo:targets server: a Pi runs gogo-server
		{"peer", "rpi", ""},
		{"kbd", "rpi-whisplay", "main.gg:6:9: the \"kbd\" driver is not available on target rpi-whisplay (available on host, cardputer)"},
		{"sd", "rpi-whisplay", "main.gg:5:22: /sd is not available on target rpi-whisplay (available on host, cardputer)"},
		{"screen", "rpi-whisplay", ""},
		{"screen", "rpi", "the \"screen\" driver is not available on target rpi (available on host, sticks3, cardputer, rpi-whisplay, rpi-whisplay-joy)"},
		{"udp", "rpi-whisplay", "the \"udp\" driver is not available on target rpi-whisplay (available on sticks3, cardputer)"},
		{"kbd", "sticks3", "main.gg:6:9: the \"kbd\" driver is not available on target sticks3 (available on host, cardputer)"},
		{"kbd", "cardputer", ""},
		{"kbd", "host", ""},
		{"sd", "sticks3", "main.gg:5:22: /sd is not available on target sticks3 (available on host, cardputer)"},
		{"own", "sticks3", ""}, // a driver component's port: checked by the firmware at load
		// A board's network stack is not the host's: gogo-sim runs it here.
		{"udp", "host", "the \"udp\" driver is not available on target host (available on sticks3, cardputer; on this computer, build it for a board and run it in gogo-sim)"},
		{"udp", "sticks3", ""},
	}
	for _, c := range cases {
		err := build([]string{"-o", out, "--target", c.target, filepath.Join(dir, c.prog)})
		if c.want == "" {
			if err != nil {
				t.Errorf("%s on %s: %v", c.prog, c.target, err)
			}
			continue
		}
		if err == nil || !strings.Contains(err.Error(), c.want) {
			t.Errorf("%s on %s: %v\nwant %s", c.prog, c.target, err, c.want)
		}
	}
	// gogo run on host runs gogo-server: a program using gogo/peer builds
	// and is started (here a runtime that does not exist).
	t.Setenv("GOGO_SERVER", "/nonexistent/gogo-server")
	if code, err := runCmd([]string{filepath.Join(dir, "peer")}); code != exitUsage || err == nil || !strings.Contains(err.Error(), "gogo: running /nonexistent/gogo-server") {
		t.Errorf("gogo run peer: %d %v", code, err)
	}
	// A board image (compact) is not for the host runtime.
	board := filepath.Join(dir, "board.ggb")
	if err := build([]string{"--target", "cardputer", "-o", board, filepath.Join(dir, "kbd")}); err != nil {
		t.Fatal(err)
	}
	if code, err := runCmd([]string{board}); code != exitUsage || err == nil || !strings.Contains(err.Error(), "is built for a board (the compact identity)") || !strings.Contains(err.Error(), "gogo-sim --board BOARD") {
		t.Errorf("gogo run board.ggb: %d %v", code, err)
	}
	// A host image (wide) is not for a board.
	if err := build([]string{"-o", out, filepath.Join(dir, "kbd")}); err != nil {
		t.Fatal(err)
	}
	f := flasher{glob: globOf("/dev/cu.usbmodem9"), run: func(string, []string) error { t.Error("esptool ran"); return nil }}
	if err := f.flash([]string{"-esptool", "x", out}); err == nil || !strings.Contains(err.Error(), "is built for target host (a server), not for a board") {
		t.Errorf("gogo flash host.ggb: %v", err)
	}
	// gogo flash of source needs a board target.
	if err := f.flash([]string{"-esptool", "x", filepath.Join(dir, "kbd")}); err == nil || !strings.Contains(err.Error(), "the target is host (from default): say which board") {
		t.Errorf("gogo flash on host: %v", err)
	}
}

// fakeSerial is a board's console: what it prints, then EOF.
type fakeSerial struct{ io.Reader }

func (fakeSerial) Write(p []byte) (int, error) { return len(p), nil }
func (fakeSerial) Close() error                { return nil }

// gogo run on a board target builds for the board, flashes it and shows
// the board's output from boot until the program ends.
func TestRunOnBoard(t *testing.T) {
	dir := t.TempDir()
	writeFiles(t, dir, map[string]string{
		".git/HEAD":     "x\n",
		"app/gogo.toml": "target = \"sticks3\"\nport = \"/dev/cu.fromtoml\"\n",
		"app/main.gg":   "package main\n\nfunc main() { println(\"hi\") }\n",
	})
	app := filepath.Join(dir, "app")
	var esptoolArgs []string
	f := flasher{glob: globOf("/dev/cu.usbmodem9"), run: func(name string, args []string) error { esptoolArgs = args; return nil }}
	var out, errOut bytes.Buffer
	var opened string
	resets := 0
	mon := monitorEnv{
		open: func(p string) (io.ReadWriteCloser, error) {
			opened = p
			return fakeSerial{strings.NewReader("boot\nhi\ngogo: vm exited (0), arena used 10\nafter\n")}, nil
		},
		reset:  func(io.ReadWriteCloser) error { resets++; return nil },
		out:    &out,
		errOut: &errOut,
	}
	tc, err := resolveTarget("", false, app)
	if err != nil {
		t.Fatal(err)
	}
	if err := boardRun(f, tc, app, true, pathFlag{}, tc.port, "/x/esptool", 0, false, mon); err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(strings.Join(esptoolArgs, " "), "--port /dev/cu.fromtoml") || opened != "/dev/cu.fromtoml" || resets != 1 {
		t.Errorf("esptool %v, monitor on %q, %d resets", esptoolArgs, opened, resets)
	}
	if got := out.String(); !strings.Contains(got, "hi\n") || !strings.Contains(got, "gogo: vm exited") || strings.Contains(got, "after") {
		t.Errorf("output %q", got)
	}
	if !strings.Contains(errOut.String(), "installed on the sticks3 at /dev/cu.fromtoml") {
		t.Errorf("stderr %q", errOut.String())
	}
	// Host-only flags and program arguments are usage errors on a board.
	for _, args := range [][]string{{"-fs-root", dir, app}, {"-memory", "1M", app}, {app, "arg"}} {
		if code, err := runCmd(args); code != exitUsage || err == nil || !strings.Contains(err.Error(), "Run 'gogo help run'") {
			t.Errorf("gogo run %v: %d %v", args, code, err)
		}
	}
	// And board flags on host.
	if code, err := runCmd([]string{"--target", "host", "-port", "/dev/x", app}); code != exitUsage || err == nil || !strings.Contains(err.Error(), "-port is for a board target") {
		t.Errorf("gogo run --target host -port: %d %v", code, err)
	}
	// A board's image: compact, flashed as it is; a host image refused.
	img := filepath.Join(dir, "app.ggb")
	if err := build([]string{"-o", img, app}); err != nil {
		t.Fatal(err)
	}
	if err := boardRun(f, tc, img, false, pathFlag{}, "/dev/cu.x", "/x/esptool", 0, false, mon); err != nil {
		t.Errorf("gogo run app.ggb on sticks3: %v", err)
	}
	if err := build([]string{"--target", "host", "-o", img, app}); err != nil {
		t.Fatal(err)
	}
	if err := boardRun(f, tc, img, false, pathFlag{}, "/dev/cu.x", "/x/esptool", 0, false, mon); err == nil || !strings.Contains(err.Error(), "built for target host") {
		t.Errorf("gogo run host.ggb on sticks3: %v", err)
	}
	// A failed flash stops before the monitor.
	opened = ""
	f.run = func(string, []string) error { return errors.New("no chip") }
	if err := boardRun(f, tc, app, true, pathFlag{}, "/dev/cu.x", "/x/esptool", 0, true, mon); err == nil || opened != "" {
		t.Errorf("failed flash: %v, monitor opened %q", err, opened)
	}
}

// gogo.toml's [vm] gives 'gogo run' on host the VM limits; a flag beats it.
func TestRunTomlVM(t *testing.T) {
	dir := t.TempDir()
	argsFile := filepath.Join(dir, "args")
	vm := filepath.Join(dir, "fakevm")
	writeFiles(t, dir, map[string]string{
		".git/HEAD":     "x\n",
		"app/gogo.toml": "[vm]\nmax_actors = \"3\"\nactor_memory = \"64K\"\n",
		"app/main.gg":   "package main\n\nfunc main() {}\n",
		"fakevm":        "#!/bin/sh\necho \"$@\" > " + argsFile + "\n",
	})
	os.Chmod(vm, 0o755)
	t.Setenv("GOGO_SERVER", vm)
	run := func(args ...string) string {
		t.Helper()
		if code, err := runCmd(append(args, filepath.Join(dir, "app"))); code != 0 || err != nil {
			t.Fatalf("gogo run %v: %d %v", args, code, err)
		}
		b, _ := os.ReadFile(argsFile)
		return string(b)
	}
	if got := run(); !strings.HasPrefix(got, "--actor-memory 64K --max-actors 3 ") {
		t.Errorf("gogo-server args from gogo.toml: %q", got)
	}
	if got := run("-max-actors", "100"); !strings.HasPrefix(got, "--actor-memory 64K --max-actors 100 ") {
		t.Errorf("gogo-server args with -max-actors 100: %q", got)
	}
}
