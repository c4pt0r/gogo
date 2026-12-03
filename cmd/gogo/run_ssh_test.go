//go:build darwin || linux

package main

import (
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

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
