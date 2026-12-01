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
