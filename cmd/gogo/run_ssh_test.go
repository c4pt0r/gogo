//go:build darwin || linux

package main

import (
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
)

// TestMain: with $GOGO_TEST_FAKE_SSH set, this test binary is a fake ssh
// (fakeSSH) instead of the tests.
func TestMain(m *testing.M) {
	if os.Getenv("GOGO_TEST_FAKE_SSH") != "" {
		os.Exit(fakeSSH(os.Args[1:]))
	}
	os.Exit(m.Run())
}

// fakeSSH behaves as the OpenSSH client for 'gogo run': ssh [-T|-tt]
// [-o X] [-p N] -- DEST COMMAND... runs the command with sh -c in the
// environment of a non-interactive ssh command on the Pi ($HOME is
// $GOGO_TEST_FAKE_HOME, PATH without ~/.local/bin), and exits with its
// status; when the remote command died by a signal, it exits 255, as the
// real client does (it ignores the server's exit-signal).
func fakeSSH(args []string) int {
	for len(args) > 0 && args[0] != "--" {
		switch args[0] {
		case "-T", "-t", "-tt":
			args = args[1:]
		case "-o", "-p":
			args = args[2:]
		default:
			os.Stderr.WriteString("fake ssh: unexpected " + args[0] + " before --\n")
			return 254
		}
	}
	if len(args) < 3 {
		os.Stderr.WriteString("fake ssh: want -- DEST COMMAND\n")
		return 254
	}
	cmd := exec.Command("/bin/sh", "-c", strings.Join(args[2:], " "))
	cmd.Env = []string{"HOME=" + os.Getenv("GOGO_TEST_FAKE_HOME"), "PATH=/usr/bin:/bin"}
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	err := cmd.Run()
	var exit *exec.ExitError
	if errors.As(err, &exit) {
		if ws, ok := exit.Sys().(syscall.WaitStatus); ok && ws.Signaled() {
			return 255
		}
		return exit.ExitCode()
	}
	if err != nil {
		return 254
	}
	return 0
}

func TestParseSSHPort(t *testing.T) {
	cases := []struct {
		in, dest string
		port     int
		ssh, bad bool
	}{
		{"ssh://pi5-whisplay", "pi5-whisplay", 0, true, false},
		{"ssh://dongxu@pi.local:2222", "dongxu@pi.local", 2222, true, false},
		{"ssh://pi/", "pi", 0, true, false},
		{"/dev/cu.usbmodem1", "", 0, false, false},
		{"ssh://", "", 0, true, true},
		{"ssh://pi:0", "", 0, true, true},
		{"ssh://pi:x", "", 0, true, true},
		{"ssh://a b", "", 0, true, true},
		{"ssh://-oProxyCommand=touch x", "", 0, true, true},
		{"ssh://-oProxyCommand=id", "", 0, true, true},
		{"ssh://-x@pi", "", 0, true, true},
		{"ssh://pi@-oProxyCommand=id", "", 0, true, true},
		{"ssh://pi;id", "", 0, true, true},
		{"ssh://pi\nx", "", 0, true, true},
	}
	for _, c := range cases {
		p, ssh, err := parseSSHPort(c.in)
		if ssh != c.ssh || (err != nil) != c.bad || (!c.bad && (p.dest != c.dest || p.port != c.port)) {
			t.Errorf("parseSSHPort(%q) = %+v, %v, %v", c.in, p, ssh, err)
		}
	}
	if got := shellQuote("it's here"); got != `'it'\''s here'` {
		t.Errorf("shellQuote: %s", got)
	}
	if got := shellQuote("/home/pi/.local/bin/gogo-server"); got != "/home/pi/.local/bin/gogo-server" {
		t.Errorf("shellQuote of a plain path: %s", got)
	}
}

// gogo run for a Pi target over a fake ssh that runs the remote command
// here, with the environment a non-interactive ssh command gets on the Pi
// (no login profile: PATH without ~/.local/bin): gogo-server is found in
// $HOME/.local/bin, the image copied to ~/.cache/gogo/run.ggb, and the
// program's exit status is gogo run's; gogo.toml's server key wins; with
// no gogo-server anywhere the error names the places looked at.
func TestRunOverSSH(t *testing.T) {
	work := t.TempDir()
	home := filepath.Join(work, "pi-home")
	fakeSSH := filepath.Join(work, "ssh")
	dests := filepath.Join(work, "dests")
	// ssh [-T|-tt] [-o X]... [-p N] dest 'remote command'
	writeFiles(t, work, map[string]string{
		".git/HEAD": "x\n",
		"ssh": "#!/bin/sh\nwhile [ $# -gt 0 ]; do\n  case \"$1\" in\n    -T|-t|-tt) shift ;;\n    -o|-p) shift 2 ;;\n    --) shift; break ;;\n    -*) echo \"fake ssh: option $1 before the destination\" >&2; exit 254 ;;\n    *) echo \"fake ssh: no -- before the destination\" >&2; exit 254 ;;\n  esac\ndone\n" +
			"echo \"$1\" >> '" + dests + "'\nshift\nexec env -i HOME='" + home + "' PATH=/usr/bin:/bin sh -c \"$*\"\n",
		"pi-home/.local/bin/gogo-server": "#!/bin/sh\necho \"gogo-server $*\"\nexit 7\n",
		"pi-home/other/gogo-server":      "#!/bin/sh\necho \"other $*\"\nexit 0\n",
		"app/gogo.toml":                  "target = \"rpi-whisplay\"\nport = \"ssh://dongxu@pi:2222\"\n",
		"app/main.gg":                    "package main\n\nfunc main() { println(\"hi\") }\n",
		"keyed/gogo.toml":                "target = \"rpi\"\nport = \"ssh://pi\"\nserver = \"" + filepath.Join(home, "other", "gogo-server") + "\"\n",
		"keyed/main.gg":                  "package main\n\nfunc main() { println(\"hi\") }\n",
	})
	for _, f := range []string{fakeSSH, filepath.Join(home, ".local", "bin", "gogo-server"), filepath.Join(home, "other", "gogo-server")} {
		if err := os.Chmod(f, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	t.Setenv("GOGO_SSH", fakeSSH)
	run := func(args ...string) (int, string, error) {
		r, w, err := os.Pipe()
		if err != nil {
			t.Fatal(err)
		}
		old := os.Stdout
		os.Stdout = w
		code, err := runCmd(args)
		w.Close()
		os.Stdout = old
		b, _ := io.ReadAll(r)
		return code, string(b), err
	}
	code, out, err := run("-memory", "8M", filepath.Join(work, "app"), "arg1")
	if err != nil || code != 7 {
		t.Fatalf("gogo run over ssh: %d %v\n%s", code, err, out)
	}
	if !strings.Contains(out, "gogo-server --board rpi-whisplay --fs-root "+home+"/.local/share/gogo --memory 8M "+home+"/.cache/gogo/run.ggb arg1") {
		t.Errorf("remote command: %q", out)
	}
	if b, err := os.ReadFile(filepath.Join(home, ".cache", "gogo", "run.ggb")); err != nil || !imageIsWide(b) {
		t.Errorf("image on the Pi: %v", err)
	}
	if d, _ := os.ReadFile(dests); strings.TrimSpace(string(d)) != "dongxu@pi\ndongxu@pi\ndongxu@pi" {
		t.Errorf("ssh destinations %q", d)
	}
	code, out, err = run(filepath.Join(work, "keyed"))
	if err != nil || code != 0 || !strings.Contains(out, "other --board rpi ") {
		t.Errorf("the server key: %d %v %q", code, err, out)
	}
	os.Remove(filepath.Join(home, ".local", "bin", "gogo-server"))
	code, _, err = run(filepath.Join(work, "app"))
	if code != exitUsage || err == nil || !strings.Contains(err.Error(), "no gogo-server on ssh://dongxu@pi:2222 (looked at command -v gogo-server, $HOME/.local/bin/gogo-server, /usr/local/bin/gogo-server)") {
		t.Errorf("no gogo-server: %d %v", code, err)
	}
	// A serial port is not a Pi's.
	if code, err := runCmd([]string{"-port", "/dev/cu.x", filepath.Join(work, "app")}); code != exitUsage || err == nil || !strings.Contains(err.Error(), "give its ssh address") {
		t.Errorf("a serial port for a Pi: %d %v", code, err)
	}
}

// A program on the Pi stopped by a signal (Ctrl-C on the Pi's terminal, a
// hang-up) gives 'gogo run' the status 128+N: gogo-server in board mode
// exits with it (TestBoardSignalStatus) and ssh carries it. Were it to
// die by the signal, the client would exit 255, as the fake ssh does; the
// remote command must be gogo-server alone (no wrapping shell), so it
// gets the hang-up itself.
func TestRunOverSSHSignal(t *testing.T) {
	work := t.TempDir()
	home := filepath.Join(work, "pi-home")
	writeFiles(t, work, map[string]string{
		".git/HEAD":                      "x\n",
		"pi-home/.local/bin/gogo-server": "#!/bin/sh\nexit 1\n",
		"app/gogo.toml":                  "target = \"rpi-whisplay\"\nport = \"ssh://pi\"\n",
		"app/main.gg":                    "package main\n\nfunc main() { println(\"hi\") }\n",
	})
	if err := os.Chmod(filepath.Join(home, ".local", "bin", "gogo-server"), 0o755); err != nil {
		t.Fatal(err)
	}
	t.Setenv("GOGO_SSH", os.Args[0])
	t.Setenv("GOGO_TEST_FAKE_SSH", "1")
	t.Setenv("GOGO_TEST_FAKE_HOME", home)
	for _, c := range []struct {
		sig  string
		want int
	}{{"INT", 130}, {"HUP", 129}, {"TERM", 143}} {
		// gogo-server's board mode: 128+N after the stop.
		os.WriteFile(filepath.Join(home, ".local", "bin", "gogo-server"),
			[]byte(fmt.Sprintf("#!/bin/sh\necho stopped by SIG%s\nexit %d\n", c.sig, c.want)), 0o755)
		code, err := runCmd([]string{filepath.Join(work, "app")})
		if err != nil || code != c.want {
			t.Errorf("remote stop by SIG%s: gogo run %d %v, want %d", c.sig, code, err, c.want)
		}
	}
}
