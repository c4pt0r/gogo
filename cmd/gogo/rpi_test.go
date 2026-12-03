//go:build darwin || (linux && (amd64 || arm64 || arm || 386 || riscv64))

package main

import (
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"testing"
	"time"

	"gogotools/boards"
)

// The Raspberry Pi targets against gogo-server --board P --simulate (the
// "simulate e2e" checks of the board design, section 16; make
// test-rpi-sim runs them alone).

// Every built-in profile's derived requirement set (what 'gogo build'
// checks a program against) is what gogo-server registers for it.
func TestBoardProvidesMatchServer(t *testing.T) {
	server := realServer(t)
	for _, name := range boards.Names() {
		out, err := exec.Command(server, "--board", name, "--simulate", "--provides").Output()
		if err != nil {
			t.Fatalf("%s: %v", name, err)
		}
		got := strings.Fields(string(out))
		sort.Strings(got)
		var want []string
		for n := range targetProvides(name) {
			want = append(want, n)
		}
		sort.Strings(want)
		if strings.Join(got, " ") != strings.Join(want, " ") {
			t.Errorf("%s: gogo-server provides %v, the target %v", name, got, want)
		}
	}
}

// runServer runs gogo-server with args, input on standard input; it
// returns stdout, stderr and the exit status.
func runServer(t *testing.T, input string, args ...string) (string, string, int) {
	t.Helper()
	cmd := exec.Command(realServer(t), args...)
	cmd.Stdin = strings.NewReader(input)
	var out, errOut strings.Builder
	cmd.Stdout, cmd.Stderr = &out, &errOut
	cmd.Env = append(os.Environ(), "GOGO_CONFIG="+filepath.Join(t.TempDir(), "none"))
	done := make(chan error, 1)
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	go func() { done <- cmd.Wait() }()
	var err error
	select {
	case err = <-done:
	case <-time.After(30 * time.Second):
		cmd.Process.Kill()
		t.Fatalf("gogo-server %v did not end:\n%s\n%s", args, out.String(), errOut.String())
	}
	code := 0
	var exit *exec.ExitError
	if errors.As(err, &exit) {
		code = exit.ExitCode()
	} else if err != nil {
		t.Fatal(err)
	}
	return out.String(), errOut.String(), code
}

// The Whisplay demo (examples/whisplay) on the simulated board: one
// button on line 17 (active high, so "17 1" is a press), the LED on lines
// 25/24/23 (active low: on is 0 on the wire), the backlight's line
// refused as Busy, the missing ButtonB as NotFound, three short presses
// stepping the colour and a very long one (1.6 s) ending the program
// with the LED off.
func TestSimulatedWhisplayDemo(t *testing.T) {
	work := t.TempDir()
	image := filepath.Join(work, "whisplay.ggb")
	if err := build([]string{"-o", image, filepath.Join("..", "..", "examples", "whisplay")}); err != nil {
		t.Fatal(err)
	}
	input := "17 1\n17 0\n17 1\n17 0\n17 1\n17 0\n17 1\nsleep 1600\n17 0\n"
	out, errOut, code := runServer(t, input, "--board", "rpi-whisplay", "--simulate", "--screen", "none",
		"--fs-root", filepath.Join(work, "fs"), image)
	if code != 0 {
		t.Fatalf("exit %d\n%s\n%s", code, out, errOut)
	}
	wantOut := `whisplay: screen 40x22
whisplay: one button: short = next colour, long = busy mode, very long = quit
whisplay: pin 22 (backlight): Busy
whisplay: ButtonB: NotFound
whisplay: key Down
whisplay: LED red
whisplay: key Down
whisplay: LED green
whisplay: key Down
whisplay: LED blue
whisplay: key Esc
whisplay: bye
`
	if out != wantOut {
		t.Errorf("stdout:\n%s\nwant:\n%s", out, wantOut)
	}
	wantErr := strings.Repeat("x", 0) +
		"gpio: pin 25 = 0\ngpio: pin 24 = 1\ngpio: pin 23 = 1\n" + // red
		"gpio: pin 25 = 1\ngpio: pin 24 = 0\ngpio: pin 23 = 1\n" + // green
		"gpio: pin 25 = 1\ngpio: pin 24 = 1\ngpio: pin 23 = 0\n" + // blue
		"gpio: pin 25 = 1\ngpio: pin 24 = 1\ngpio: pin 23 = 1\n" // off
	if errOut != wantErr {
		t.Errorf("stderr:\n%s\nwant:\n%s", errOut, wantErr)
	}
	if fi, err := os.Stat(filepath.Join(work, "fs", "flash")); err != nil || !fi.IsDir() {
		t.Errorf("no /flash directory under --fs-root: %v", err)
	}
}

// A program that needs what the board lacks: refused at build (gogo
// build --target) and, built for host, at load (exit 3, the requirement
// named), never run.
func TestBoardRefusesMissing(t *testing.T) {
	work := t.TempDir()
	writeFiles(t, work, map[string]string{
		".git/HEAD":   "x\n",
		"kbd/main.gg": "package main\n\nimport (\n\t\"gogo/kbd\"\n\t\"gogo/port\"\n)\n\nfunc main() {\n\t_, err := port.Open(\"kbd\", kbd.Config{})\n\tprintln(\"opened\", err == nil)\n}\n",
		"sd/main.gg":  "package main\n\nimport \"gogo/fs\"\n\nfunc main() { _, _ = fs.ReadFile(\"/sd/a\", 4); println(\"read\") }\n",
	})
	image := filepath.Join(work, "kbd.ggb")
	if err := build([]string{"--target", "rpi-whisplay", "-o", image, filepath.Join(work, "kbd")}); err == nil ||
		!strings.Contains(err.Error(), `the "kbd" driver is not available on target rpi-whisplay`) {
		t.Errorf("build kbd for rpi-whisplay: %v", err)
	}
	for _, prog := range []string{"kbd", "sd"} {
		if err := build([]string{"--target", "host", "-o", image, filepath.Join(work, prog)}); err != nil {
			t.Fatal(err)
		}
		out, errOut, code := runServer(t, "", "--board", "rpi-whisplay", "--simulate", "--fs-root", filepath.Join(work, "fs"), image)
		if code != 3 || strings.Contains(out, "opened") || strings.Contains(out, "read") {
			t.Errorf("%s at load: exit %d\n%s\n%s", prog, code, out, errOut)
		}
	}
}

// --board rules of gogo-server and 'gogo run'.
func TestBoardFlags(t *testing.T) {
	work := t.TempDir()
	writeFiles(t, work, map[string]string{
		".git/HEAD":        "x\n",
		"app/gogo.toml":    "target = \"rpi-whisplay\"\n",
		"app/main.gg":      "package main\n\nfunc main() { println(\"hi\") }\n",
		"host/main.gg":     "package main\n\nfunc main() { println(\"hi\") }\n",
		"custom/gogo.toml": "target = \"rpi\"\nboard = \"hat.toml\"\n",
		"custom/hat.toml":  "name = \"hat\"\nextends = \"rpi\"\n",
		"custom/main.gg":   "package main\n\nfunc main() { println(\"hi\") }\n",
	})
	image := filepath.Join(work, "app.ggb")
	if err := build([]string{"-o", image, filepath.Join(work, "app")}); err != nil {
		t.Fatal(err)
	}
	cases := []struct {
		args []string
		want string
	}{
		{[]string{"--board", "rpi-nope", "--simulate", image}, "unknown board rpi-nope (the boards are rpi, rpi-whisplay, rpi-whisplay-joy)"},
		{[]string{"--simulate", image}, "--simulate goes with --board PROFILE"},
		{[]string{"--board", "rpi-whisplay", "--key", "a=17", image}, "--screen and --key simulate a board's hardware: add --simulate"},
	}
	for _, c := range cases {
		if _, errOut, code := runServer(t, "", c.args...); code != 1 || !strings.Contains(errOut, c.want) {
			t.Errorf("gogo-server %v: exit %d, %s\nwant %s", c.args, code, errOut, c.want)
		}
	}
	out, _, code := runServer(t, "", "--board", "rpi-whisplay", "--simulate", "--fs-root", filepath.Join(work, "fs"), image)
	if code != 0 || out != "hi\n" {
		t.Errorf("a plain program on the simulated board: %d %q", code, out)
	}
	app := filepath.Join(work, "app")
	if code, err := runCmd([]string{app}); code != exitUsage || err == nil || !strings.Contains(err.Error(), "runs on the Raspberry Pi: give its ssh address, port = \"ssh://HOST\" in gogo.toml") {
		t.Errorf("gogo run without -simulate: %d %v", code, err)
	}
	if code, err := runCmd([]string{"-simulate", filepath.Join(work, "host")}); code != exitUsage || err == nil || !strings.Contains(err.Error(), "-simulate is for a Raspberry Pi target") {
		t.Errorf("gogo run -simulate on host: %d %v", code, err)
	}
	if code, err := runCmd([]string{"-simulate", filepath.Join(work, "custom")}); code != exitUsage || err == nil || !strings.Contains(err.Error(), "needs gogo-server --board-file") {
		t.Errorf("gogo run of a custom profile: %d %v", code, err)
	}
	f := flasher{glob: globOf("/dev/cu.usbmodem9"), run: func(string, []string) error { t.Error("esptool ran"); return nil }}
	if err := f.flash([]string{"-esptool", "x", app}); err == nil || !strings.Contains(err.Error(), "is a Raspberry Pi, which runs programs in gogo-server") {
		t.Errorf("gogo flash of a Pi program: %v", err)
	}
	t.Setenv("GOGO_SERVER", realServer(t))
	if code, err := runCmd([]string{"-simulate", app}); code != 0 || err != nil {
		t.Errorf("gogo run -simulate: %d %v", code, err)
	}
}

// A program that keeps the domain busy (never waits) still gets its
// --key presses on the simulated board: the board's pump reads the
// terminal on every loop pass (ServerLocalPorts.pump), as a real board
// reads its gpio edges.
func TestBoardPumpWhileBusy(t *testing.T) {
	server := realServer(t)
	work := t.TempDir()
	writeFiles(t, work, map[string]string{
		"prog/main.gg": `package main

import (
	"gogo/actor"
	"gogo/gpio"
	"gogo/port"
)

// spin keeps the domain runnable: it never waits.
func spin() {
	x := 0
	for {
		x++
	}
}

func main() {
	_, err := port.Open("gpio", gpio.Config{Pin: 5, Mode: gpio.InputPullUp, Edge: gpio.Falling})
	s := actor.Spawn(spin)
	println("busy", err == nil)
	n := 0
	for n < 2 {
		m, ok := actor.ReceiveTimeout(8000)
		if !ok {
			break
		}
		if _, is := m.(gpio.Edge); is {
			n++
		}
	}
	println("presses", n)
	actor.Kill(s, actor.Shutdown)
}
`,
	})
	image := filepath.Join(work, "prog.ggb")
	if err := build([]string{"--target", "rpi", "-o", image, filepath.Join(work, "prog")}); err != nil {
		t.Fatal(err)
	}
	m, slave := openPty(t)
	defer m.Close()
	tty, err := os.OpenFile(slave, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer tty.Close()
	outPath := filepath.Join(work, "out")
	f, err := os.Create(outPath)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	cmd := exec.Command(server, "--board", "rpi", "--simulate", "--key", "x=5", "--fs-root", filepath.Join(work, "fs"), image)
	cmd.Stdin, cmd.Stdout, cmd.Stderr = tty, f, f
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	defer cmd.Process.Kill()
	wait := func(what string) string {
		for deadline := time.Now().Add(15 * time.Second); ; time.Sleep(20 * time.Millisecond) {
			b, _ := os.ReadFile(outPath)
			if strings.Contains(string(b), what) {
				return string(b)
			}
			if time.Now().After(deadline) {
				t.Fatalf("no %q in:\n%s", what, b)
			}
		}
	}
	wait("busy true")
	time.Sleep(200 * time.Millisecond)
	m.Write([]byte("x"))
	time.Sleep(200 * time.Millisecond)
	m.Write([]byte("x"))
	if got := wait("presses"); !strings.Contains(got, "presses 2") {
		t.Errorf("a busy program missed key presses:\n%s", got)
	}
	cmd.Wait()
}

// A board stopped by SIGINT, SIGTERM, SIGHUP or SIGQUIT exits 128+N after leaving
// the hardware safe, rather than dying by the signal: over ssh the OpenSSH
// client would turn a death by signal into its own 255 (gogo run to a Pi
// then reports the program's status, 130 for Ctrl-C).
func TestBoardSignalStatus(t *testing.T) {
	server := realServer(t)
	work := t.TempDir()
	writeFiles(t, work, map[string]string{
		"prog/main.gg": "package main\n\nimport \"gogo/actor\"\n\nfunc main() {\n\tprintln(\"waiting\")\n\tactor.Sleep(60000)\n}\n",
	})
	image := filepath.Join(work, "prog.ggb")
	if err := build([]string{"--target", "rpi", "-o", image, filepath.Join(work, "prog")}); err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct {
		sig  syscall.Signal
		want int
	}{{syscall.SIGINT, 130}, {syscall.SIGTERM, 143}, {syscall.SIGHUP, 129}, {syscall.SIGQUIT, 131}} {
		out := filepath.Join(work, "out")
		f, err := os.Create(out)
		if err != nil {
			t.Fatal(err)
		}
		cmd := exec.Command(server, "--board", "rpi", "--simulate", "--fs-root", filepath.Join(work, "fs"), image)
		cmd.Stdout, cmd.Stderr = f, f
		if err := cmd.Start(); err != nil {
			t.Fatal(err)
		}
		for deadline := time.Now().Add(10 * time.Second); ; time.Sleep(20 * time.Millisecond) {
			if b, _ := os.ReadFile(out); strings.Contains(string(b), "waiting") {
				break
			}
			if time.Now().After(deadline) {
				cmd.Process.Kill()
				t.Fatal("the program never started")
			}
		}
		cmd.Process.Signal(c.sig)
		err = cmd.Wait()
		f.Close()
		ws, _ := cmd.ProcessState.Sys().(syscall.WaitStatus)
		if ws.Signaled() || ws.ExitStatus() != c.want {
			t.Errorf("%v: %v (signaled %v), want exit %d", c.sig, err, ws.Signaled(), c.want)
		}
	}
}
