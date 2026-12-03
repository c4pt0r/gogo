//go:build darwin || (linux && (amd64 || arm64 || arm || 386 || riscv64))

package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// Ctrl-C of a program reading the terminal (raw mode, input_unix.c) in
// gogo-server's local mode: the terminal handler hands the signal on to
// gogo-server's, which stops the program and removes the run's temporary
// peer directory before dying by the signal.
func TestServerLocalTTYInterrupt(t *testing.T) {
	server := realServer(t)
	work := t.TempDir()
	tmp := filepath.Join(work, "tmp")
	if err := os.Mkdir(tmp, 0o700); err != nil {
		t.Fatal(err)
	}
	writeFiles(t, work, map[string]string{
		"prog/main.gg": `package main

import (
	"gogo/actor"
	"gogo/gpio"
	"gogo/port"
)

func main() {
	_, err := port.Open("gpio", gpio.Config{Pin: 3, Mode: gpio.InputPullUp, Edge: gpio.Both})
	println("waiting", err == nil)
	actor.Receive()
}
`,
	})
	image := filepath.Join(work, "prog.ggb")
	if err := build([]string{"-o", image, filepath.Join(work, "prog")}); err != nil {
		t.Fatal(err)
	}
	m, slave := openPty(t)
	defer m.Close()
	tty, err := os.OpenFile(slave, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer tty.Close()
	out := filepath.Join(work, "out")
	f, err := os.Create(out)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	cmd := exec.Command(server, image)
	cmd.Stdin, cmd.Stdout, cmd.Stderr = tty, f, f
	cmd.Env = append(os.Environ(), "TMPDIR="+tmp, "GOGO_CONFIG="+filepath.Join(work, "none"))
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	for deadline := time.Now().Add(10 * time.Second); ; time.Sleep(20 * time.Millisecond) {
		if b, _ := os.ReadFile(out); strings.Contains(string(b), "waiting true") {
			break
		}
		if time.Now().After(deadline) {
			cmd.Process.Kill()
			b, _ := os.ReadFile(out)
			t.Fatalf("the program never waited:\n%s", b)
		}
	}
	time.Sleep(100 * time.Millisecond) // into raw mode and the wait
	cmd.Process.Signal(syscall.SIGINT)
	done := make(chan error, 1)
	go func() { done <- cmd.Wait() }()
	select {
	case err = <-done:
	case <-time.After(10 * time.Second):
		cmd.Process.Kill()
		t.Fatal("gogo-server did not stop on SIGINT")
	}
	ws, _ := cmd.ProcessState.Sys().(syscall.WaitStatus)
	if !ws.Signaled() || ws.Signal() != syscall.SIGINT {
		t.Errorf("exit: %v (want death by SIGINT)", err)
	}
	if left, _ := os.ReadDir(tmp); len(left) > 0 {
		t.Errorf("left behind in TMPDIR: %v", left)
	}
}

// The port debounce of --key presses runs in the VM's clock: a press
// inside the window after the last delivery is held (and dropped when its
// level is the one delivered), a press after it is delivered. Before the
// fix, gogo-server's local mode stamped key edges from its own zero
// (platform_now_ms counted from its first call), not the VM's base
// (CLOCK_MONOTONIC, h_now), so every edge looked like time 0 and the
// second press, 300 ms later, was held as a bounce and lost. gogovm keeps
// its own clock and was never affected; it runs the same check.
func TestLocalKeyDebounceClock(t *testing.T) {
	work := t.TempDir()
	writeFiles(t, work, map[string]string{
		"prog/main.gg": `package main

import (
	"gogo/actor"
	"gogo/gpio"
	"gogo/port"
)

func main() {
	_, err := port.Open("gpio", gpio.Config{Pin: 3, Mode: gpio.InputPullUp, Edge: gpio.Falling, DebounceMs: 100})
	println("waiting", err == nil)
	n := 0
	for {
		msg, ok := actor.ReceiveTimeout(1500)
		if !ok {
			break
		}
		if _, is := msg.(gpio.Edge); is {
			n++
		}
	}
	println("count", n)
}
`,
	})
	run := func(t *testing.T, bin string, compact bool) {
		image := filepath.Join(work, "prog.ggb")
		args := []string{"-o", image}
		if compact {
			args = append(args, "-actor-identity", "compact")
		}
		if err := build(append(args, filepath.Join(work, "prog"))); err != nil {
			t.Fatal(err)
		}
		m, slave := openPty(t)
		defer m.Close()
		tty, err := os.OpenFile(slave, os.O_RDWR, 0)
		if err != nil {
			t.Fatal(err)
		}
		defer tty.Close()
		out := filepath.Join(work, "out")
		f, err := os.Create(out)
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		cmd := exec.Command(bin, "--key", "x=3", image)
		cmd.Stdin, cmd.Stdout, cmd.Stderr = tty, f, f
		cmd.Env = append(os.Environ(), "GOGO_CONFIG="+filepath.Join(work, "none"))
		if err := cmd.Start(); err != nil {
			t.Fatal(err)
		}
		defer cmd.Process.Kill()
		wait := func(what string) string {
			for deadline := time.Now().Add(10 * time.Second); ; time.Sleep(20 * time.Millisecond) {
				b, _ := os.ReadFile(out)
				if strings.Contains(string(b), what) {
					return string(b)
				}
				if time.Now().After(deadline) {
					t.Fatalf("no %q in:\n%s", what, b)
				}
			}
		}
		wait("waiting true")
		time.Sleep(100 * time.Millisecond) // into raw mode and the wait
		m.Write([]byte("xx"))              // a double press: one delivery
		time.Sleep(300 * time.Millisecond)
		m.Write([]byte("x")) // a press after the window: delivered
		got := wait("count")
		if !strings.Contains(got, "count 2") {
			t.Errorf("want 2 presses delivered, got:\n%s", got)
		}
		cmd.Wait()
	}
	t.Run("gogo-server", func(t *testing.T) { run(t, realServer(t), false) })
	t.Run("gogovm", func(t *testing.T) {
		vm := os.Getenv("GOGO_VM")
		if vm == "" {
			t.Skip("GOGO_VM is not set (make test-go sets it)")
		}
		run(t, vm, true)
	})
}
