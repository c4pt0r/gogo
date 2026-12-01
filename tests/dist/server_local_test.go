package disttest

// gogo-server's local mode (gogo-server [flags] APP.ggb [args...], what
// 'gogo run' starts on host): one program on this computer with its own
// output, gogovm's exit statuses, sys.Args and sys.Config, gogo/peer and
// gogo/resolve, /flash and the emulated board ports, refusing compact
// images and the server's flags. GOGO_SERVER (make test-server-workers).

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// wideProg compiles src (one main.gg) for target host.
func wideProg(t *testing.T, src string) string {
	t.Helper()
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "main.gg"), []byte(src), 0o644); err != nil {
		t.Fatal(err)
	}
	return compileGolden(t, dir, true)
}

func TestServerLocal(t *testing.T) {
	server := serverBin(t)
	t.Setenv("GOGO_CONFIG", filepath.Join(t.TempDir(), "config"))
	if err := os.WriteFile(os.Getenv("GOGO_CONFIG"), []byte("demo.name=local\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	hello := wideProg(t, `package main

import "gogo/sys"

func main() {
	name, _ := sys.Config("demo.name")
	println("hello", name, len(sys.Args()))
	for _, a := range sys.Args() {
		println("arg", a)
	}
}
`)
	// No domain prefix, no server lines; the arguments are the program's,
	// flags among them included.
	code, out, errs := runServer(t, server, hello, "a", "-h", "--star")
	if code != 0 || out != "hello local 3\narg a\narg -h\narg --star\n" || errs != "" {
		t.Fatalf("hello: exit %d\nstdout %q\nstderr %q", code, out, errs)
	}
	// Exit statuses as gogovm's (cmd/gogo/exitcodes.go).
	for _, c := range []struct {
		src  string
		want int
	}{
		{"import \"gogo/actor\"\n\nfunc main() { actor.Exit(123) }\n", 123},
		{"import \"gogo/actor\"\n\nfunc main() { actor.Exit(actor.Failed + 5) }\n", 69},
		{"func main() {\n\tz := 0\n\tprintln(1 / z)\n}\n", 4},
		{"import \"gogo/port\"\n\nfunc main() { _, _ = port.Open(\"acme.widget\", 1) }\n", 3},
		// main ends while another actor still runs: the program goes on.
		{"import \"gogo/actor\"\n\nfunc main() {\n\tactor.Spawn(func() { actor.Sleep(50); println(\"late\") })\n}\n", 0},
	} {
		code, out, errs := runServer(t, server, wideProg(t, "package main\n\n"+c.src))
		if code != c.want {
			t.Errorf("%q: exit %d, want %d\n%s%s", c.src, code, c.want, out, errs)
		}
		if strings.Contains(c.src, "late") && out != "late\n" {
			t.Errorf("an actor outliving main: %q", out)
		}
	}
	// A board's (compact) image is refused, pointing at gogo-sim.
	board := compileGolden(t, filepath.Join("..", "golden", "fs_basic"), false)
	code, _, errs = runServer(t, server, board)
	if code != 2 || !strings.Contains(errs, "is built for a board (the compact identity)") || !strings.Contains(errs, "gogo-sim --board") {
		t.Errorf("compact image: exit %d\n%s", code, errs)
	}
	junk := filepath.Join(t.TempDir(), "junk.ggb")
	os.WriteFile(junk, []byte("not an image"), 0o644)
	if code, _, errs := runServer(t, server, junk); code != 2 || !strings.Contains(errs, "not a gogo image") {
		t.Errorf("junk: exit %d\n%s", code, errs)
	}
	// An image named like a command is an image when given as a path or
	// with its .ggb; the bare word is the command.
	named := t.TempDir()
	img, err := os.ReadFile(hello)
	if err != nil {
		t.Fatal(err)
	}
	for _, n := range []string{"limits", "help", "init-id", "limits.ggb"} {
		if err := os.WriteFile(filepath.Join(named, n), img, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	for _, arg := range []string{filepath.Join(named, "limits"), filepath.Join(named, "help"), filepath.Join(named, "init-id"), filepath.Join(named, "limits.ggb")} {
		if code, out, errs := runServer(t, server, arg); code != 0 || !strings.HasPrefix(out, "hello local 0\n") {
			t.Errorf("%s: exit %d\n%s%s", arg, code, out, errs)
		}
	}
	if code, out, _ := runServer(t, server, "limits"); code != 0 || !strings.Contains(out, "fs-open=") {
		t.Errorf("limits (the command): exit %d\n%s", code, out)
	}
	// A server's flags are not for one program.
	code, _, errs = runServer(t, server, "--domain", "1:x.ggb", hello)
	if code != 1 || !strings.Contains(errs, "--domain is for a server") {
		t.Errorf("--domain with an image: exit %d\n%s", code, errs)
	}
}

// gogo/peer, gogo/resolve, /flash, GPIO and the screen in one program.
func TestServerLocalPorts(t *testing.T) {
	server := serverBin(t)
	t.Setenv("GOGO_CONFIG", filepath.Join(t.TempDir(), "none"))
	prog := wideProg(t, `package main

import (
	"gogo/actor"
	"gogo/fs"
	"gogo/gpio"
	"gogo/peer"
	"gogo/port"
	"gogo/resolve"
	"gogo/sys"
)

func main() {
	id, _ := sys.Config("peer.id")
	door, err := peer.Door(id, 1, 5000)
	println("door", err == nil, door == actor.Self())
	a, err := resolve.Lookup("localhost", 5000)
	println("localhost", a == 0x7f000001, err == nil)
	println("write", int(fs.WriteFile("/flash/x", "data")))
	println("sd", int(fs.WriteFile("/sd/x", "data"))) // NotMounted (16): no DIR/sd
	p, err := port.Open("gpio", gpio.Config{Pin: 5, Mode: gpio.Output})
	println("gpio", err == nil)
	actor.Send(p, gpio.Write{Value: 1})
	actor.Sleep(10)
}
`)
	root, tmp := t.TempDir(), t.TempDir()
	t.Setenv("TMPDIR", tmp)
	// The program's own directory, as gogovm took it: a group-writable
	// one (umask 002) is not refused, as a server's --fs would be.
	if err := os.Mkdir(filepath.Join(root, "flash"), 0o755); err != nil || os.Chmod(filepath.Join(root, "flash"), 0o775) != nil {
		t.Fatal(err)
	}
	code, out, errs := runServer(t, server, "-fs-root", root, prog)
	want := "door true true\nlocalhost true true\nwrite 0\nsd 16\ngpio true\n"
	if code != 0 || out != want || !strings.Contains(errs, "gpio: pin 5 = 1") {
		t.Fatalf("ports: exit %d\nstdout %q\nstderr %q", code, out, errs)
	}
	if b, err := os.ReadFile(filepath.Join(root, "flash", "x")); err != nil || string(b) != "data" {
		t.Errorf("/flash/x: %q %v", b, err)
	}
	// The run's temporary peer state is gone.
	if left, _ := os.ReadDir(tmp); len(left) > 0 {
		t.Errorf("left behind in TMPDIR: %v", left)
	}
}

// 'gogo-server -h' shows the local form.
func TestServerLocalHelp(t *testing.T) {
	server := serverBin(t)
	out, err := exec.Command(server, "-h").Output()
	if err != nil || !strings.Contains(string(out), "gogo-server [flags] APP.ggb [args...]") || !strings.Contains(string(out), "--fs-root DIR") {
		t.Errorf("help: %v\n%s", err, out)
	}
}
