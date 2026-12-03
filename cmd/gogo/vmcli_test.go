package main

import (
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// gogovmCmd runs the VM ($GOGO_VM) as name (gogovm or gogo-sim: a copy
// under that name) and returns its stdout, stderr and exit status.
func gogovmCmd(t *testing.T, name string, args ...string) (string, string, int) {
	t.Helper()
	vm := os.Getenv("GOGO_VM")
	if vm == "" {
		t.Skip("GOGO_VM is not set (make test-go sets it)")
	}
	if name != "gogovm" {
		b, err := os.ReadFile(vm)
		if err != nil {
			t.Fatal(err)
		}
		vm = filepath.Join(t.TempDir(), name)
		if err := os.WriteFile(vm, b, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	var out, errOut strings.Builder
	cmd := exec.Command(vm, args...)
	cmd.Stdout, cmd.Stderr = &out, &errOut
	err := cmd.Run()
	code := 0
	var exit *exec.ExitError
	if errors.As(err, &exit) {
		code = exit.ExitCode()
	} else if err != nil {
		t.Fatal(err)
	}
	return out.String(), errOut.String(), code
}

// gogovm and gogo-sim follow gogo's conventions (design 2026-12-01 §5):
// -h, -help, --help and help print the help and exit 0; the test flags
// show only with --help-all; a usage mistake exits 1 with a pointer to
// -h; -name works as --name.
func TestVMConventions(t *testing.T) {
	for _, name := range []string{"gogovm", "gogo-sim"} {
		for _, h := range []string{"-h", "-help", "--help", "help"} {
			out, _, code := gogovmCmd(t, name, h)
			if code != 0 || !strings.Contains(out, "usage: "+name) {
				t.Errorf("%s %s: exit %d\n%s", name, h, code, out)
			}
			for _, test := range []string{"--without", "--fs-quota", "--net-fd", "--sim-clock", "--sizeof-actor", "--has-tls", "--expect-ports", "--host-reactor", "GOGO_UNIX_TIME_MS"} {
				if strings.Contains(out, test) {
					t.Errorf("%s %s shows the test flag %s", name, h, test)
				}
			}
			if !strings.Contains(out, "\nAdvanced:\n") || !strings.Contains(out, "--board NAME") {
				t.Errorf("%s %s lacks the Advanced section or --board", name, h)
			}
		}
		out, _, code := gogovmCmd(t, name, "--help-all")
		if code != 0 || !strings.Contains(out, "--without") || !strings.Contains(out, "--sim-clock") {
			t.Errorf("%s --help-all: exit %d\n%s", name, code, out)
		}
		_, errOut, code := gogovmCmd(t, name, "-bogus", "x.ggb")
		if code != 1 || !strings.Contains(errOut, name+": unknown flag") || !strings.Contains(errOut, "Run '"+name+" -h' for usage.") {
			t.Errorf("%s -bogus: exit %d %q", name, code, errOut)
		}
	}
	// A board's rules: its parameter defaults, and the hardware it lacks.
	out, _, code := gogovmCmd(t, "gogo-sim", "-board", "sticks3", "-info")
	if code != 0 || !strings.Contains(out, "actor_memory=16K memory=160K max_actors=1024 max_ports=16 max_links=8") {
		t.Errorf("gogo-sim -board sticks3 -info: %d %q", code, out)
	}
	out, _, _ = gogovmCmd(t, "gogo-sim", "--board", "sticks3", "--provides")
	if strings.Contains(out, "kbd\n") || strings.Contains(out, "/sd\n") || !strings.Contains(out, "ir_rx\n") {
		t.Errorf("gogo-sim --board sticks3 --provides:\n%s", out)
	}
	out, _, _ = gogovmCmd(t, "gogovm", "--board", "cardputer", "--provides")
	if !strings.Contains(out, "kbd\n") || strings.Contains(out, "ir_rx\n") {
		t.Errorf("gogovm --board cardputer --provides:\n%s", out)
	}
	if _, errOut, code := gogovmCmd(t, "gogo-sim", "x.ggb"); code != 1 || !strings.Contains(errOut, "gogo-sim: --board is required") {
		t.Errorf("gogo-sim without --board: %d %q", code, errOut)
	}
	if _, errOut, code := gogovmCmd(t, "gogo-sim", "--board", "esp32", "x.ggb"); code != 1 || !strings.Contains(errOut, "--board must be sticks3 or cardputer") {
		t.Errorf("gogo-sim --board esp32: %d %q", code, errOut)
	}
	// A Raspberry Pi is simulated by gogo-server, not gogo-sim.
	if _, errOut, code := gogovmCmd(t, "gogo-sim", "--board", "rpi-whisplay", "x.ggb"); code != 1 || !strings.Contains(errOut, "gogo-server --board rpi-whisplay --simulate APP.ggb") {
		t.Errorf("gogo-sim --board rpi-whisplay: %d %q", code, errOut)
	}
	// A file that is not an image.
	notes := filepath.Join(t.TempDir(), "notes.txt")
	os.WriteFile(notes, []byte("hello\n"), 0o644)
	if _, errOut, code := gogovmCmd(t, "gogovm", notes); code != 2 || !strings.Contains(errOut, "not a gogo image (.ggb)") {
		t.Errorf("gogovm notes.txt: %d %q", code, errOut)
	}
}
