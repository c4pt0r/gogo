package main

// gogo run for a Raspberry Pi target over ssh (design 2026-12-02 section
// 11.2): port = "ssh://[user@]host[:port]" in gogo.toml (or -port). gogo
// runs the system ssh, so ~/.ssh/config aliases and keys apply; nothing is
// installed or listened on. One run is three ssh commands:
//
//  1. find gogo-server on the Pi: a non-interactive ssh command reads no
//     login profile (its PATH lacks ~/.local/bin), so the places are
//     tried in order: gogo.toml's server key, command -v gogo-server,
//     $HOME/.local/bin/gogo-server, /usr/local/bin/gogo-server;
//  2. copy the image to ~/.cache/gogo/run.ggb (cat over the connection: no
//     scp needed);
//  3. run it in the foreground, gogo-server --board <target>, with a
//     terminal on the Pi (ssh -tt), so Ctrl-C reaches the program there
//     and a dropped connection hangs it up (gogo-server stops the board
//     cleanly on SIGHUP too). The exit status is the program's; a stop by
//     signal N gives 128+N (Ctrl-C: 130), as on host: gogo-server in board
//     mode exits with that status rather than dying by the signal, because
//     the OpenSSH client turns a remote death by signal into its own 255.
//     The remote command is gogo-server alone, so the remote shell execs
//     it and it is the session leader that a hang-up signals (a wrapping
//     shell would take the SIGHUP itself).
//
// $GOGO_SSH names another ssh program (the tests' fake).

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"os/signal"
	"strconv"
	"strings"
	"syscall"
)

// sshPort is a parsed ssh:// port.
type sshPort struct {
	dest string // [user@]host, for ssh
	port int    // 0: ssh's own
}

// parseSSHPort parses "ssh://[user@]host[:port]"; ok false when p is not
// an ssh port.
func parseSSHPort(p string) (sshPort, bool, error) {
	rest, ok := strings.CutPrefix(p, "ssh://")
	if !ok {
		return sshPort{}, false, nil
	}
	rest = strings.TrimSuffix(rest, "/")
	var s sshPort
	if i := strings.LastIndex(rest, ":"); i >= 0 && !strings.Contains(rest[i:], "]") {
		n, err := strconv.Atoi(rest[i+1:])
		if err != nil || n < 1 || n > 65535 {
			return s, true, fmt.Errorf("bad ssh port %q (want ssh://[user@]host[:port])", p)
		}
		s.port, rest = n, rest[:i]
	}
	host, user := rest, ""
	if at := strings.LastIndex(rest, "@"); at >= 0 {
		host, user = rest[at+1:], rest[:at]
	}
	// No option for ssh: a destination or user starting with '-' would be
	// read as one (a cloned gogo.toml's "ssh://-oProxyCommand=..." could
	// run a local command on an older OpenSSH), and no control characters.
	bad := host == "" || strings.HasPrefix(host, "-") || strings.HasPrefix(user, "-") || strings.HasPrefix(rest, "-") ||
		strings.ContainsAny(rest, " /\t'\"\\;`$|&<>")
	for _, c := range rest {
		bad = bad || c < 0x20 || c == 0x7f
	}
	if bad {
		return s, true, fmt.Errorf("bad ssh port %q (want ssh://[user@]host[:port])", p)
	}
	s.dest = rest
	return s, true, nil
}

func (s sshPort) String() string {
	if s.port != 0 {
		return fmt.Sprintf("ssh://%s:%d", s.dest, s.port)
	}
	return "ssh://" + s.dest
}

// shellQuote quotes s for a POSIX shell (the remote command line).
func shellQuote(s string) string {
	if s != "" && strings.Trim(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./=:,+@%") == "" {
		return s
	}
	return "'" + strings.ReplaceAll(s, "'", `'\''`) + "'"
}

// sshRunner runs ssh commands on a Pi.
type sshRunner struct {
	ssh    string // the ssh program
	port   sshPort
	stdin  io.Reader
	stdout io.Writer
	stderr io.Writer
}

func newSSHRunner(p sshPort) sshRunner {
	ssh := os.Getenv("GOGO_SSH")
	if ssh == "" {
		ssh = "ssh"
	}
	return sshRunner{ssh: ssh, port: p, stdin: os.Stdin, stdout: os.Stdout, stderr: os.Stderr}
}

// command makes ssh [opts] dest remote.
func (r sshRunner) command(opts []string, remote string) *exec.Cmd {
	args := append([]string{}, opts...)
	if r.port.port != 0 {
		args = append(args, "-p", strconv.Itoa(r.port.port))
	}
	args = append(args, "--", r.port.dest, remote) // "--": the destination is never an option
	return exec.Command(r.ssh, args...)
}

// findServer is step 1: gogo-server's path on the Pi.
func (r sshRunner) findServer(key string) (string, error) {
	script := `for p in ` + shellQuote(key) + ` "$(command -v gogo-server)" "$HOME/.local/bin/gogo-server" /usr/local/bin/gogo-server; do ` +
		`if [ -n "$p" ] && [ -x "$p" ]; then echo "$p"; exit 0; fi; done; exit 3`
	var out, errOut bytes.Buffer
	cmd := r.command([]string{"-T", "-o", "BatchMode=yes"}, "sh -c "+shellQuote(script))
	cmd.Stdout, cmd.Stderr = &out, &errOut
	err := cmd.Run()
	var exit *exec.ExitError
	if errors.As(err, &exit) && exit.ExitCode() == 3 {
		where := "command -v gogo-server, $HOME/.local/bin/gogo-server, /usr/local/bin/gogo-server"
		if key != "" {
			where = key + " (gogo.toml's server), " + where
		}
		return "", fmt.Errorf("gogo run: no gogo-server on %s (looked at %s): install it there ('gogo setup' for a Pi comes later; for now copy gogo-server-linux-arm64 to ~/.local/bin/gogo-server), or set server = \"/path/on/the/pi\" in gogo.toml", r.port, where)
	}
	if err != nil {
		return "", fmt.Errorf("gogo run: ssh %s: %v%s", r.port.dest, err, tail(errOut.String()))
	}
	path := strings.TrimSpace(out.String())
	if path == "" || strings.ContainsAny(path, "\n") {
		return "", fmt.Errorf("gogo run: ssh %s: unexpected answer %q looking for gogo-server", r.port.dest, out.String())
	}
	return path, nil
}

func tail(s string) string {
	s = strings.TrimSpace(s)
	if s == "" {
		return ""
	}
	return ": " + s
}

// copyImage is step 2.
func (r sshRunner) copyImage(img []byte) error {
	var errOut bytes.Buffer
	cmd := r.command([]string{"-T", "-o", "BatchMode=yes"}, `mkdir -p "$HOME/.cache/gogo" && cat > "$HOME/.cache/gogo/run.ggb"`)
	cmd.Stdin, cmd.Stderr = bytes.NewReader(img), &errOut
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("gogo run: copying the image to %s: %v%s", r.port, err, tail(errOut.String()))
	}
	return nil
}

// run is step 3: the program's exit status.
func (r sshRunner) run(server, board string, vmArgs, progArgs []string) (int, error) {
	remote := shellQuote(server) + " --board " + shellQuote(board) + ` --fs-root "$HOME/.local/share/gogo"`
	for _, a := range vmArgs {
		remote += " " + shellQuote(a)
	}
	remote += ` "$HOME/.cache/gogo/run.ggb"`
	for _, a := range progArgs {
		remote += " " + shellQuote(a)
	}
	cmd := r.command([]string{"-tt", "-o", "LogLevel=ERROR"}, remote)
	cmd.Stdin, cmd.Stdout, cmd.Stderr = r.stdin, r.stdout, r.stderr
	// A SIGINT or SIGTERM of gogo (not a terminal's Ctrl-C, which ssh
	// carries to the Pi itself) ends ssh: the Pi's terminal hangs up and
	// gogo-server stops the program and the board cleanly.
	sigs := make(chan os.Signal, 2)
	signal.Notify(sigs, os.Interrupt, syscall.SIGTERM)
	defer signal.Stop(sigs)
	if err := cmd.Start(); err != nil {
		return exitUsage, fmt.Errorf("gogo run: ssh %s: %v", r.port.dest, err)
	}
	done := make(chan struct{})
	stopped := make(chan os.Signal, 1)
	go func() {
		select {
		case s := <-sigs:
			stopped <- s
			cmd.Process.Signal(syscall.SIGTERM)
		case <-done:
		}
	}()
	err := cmd.Wait()
	close(done)
	select {
	case s := <-stopped: /* stopped by us: the status of a death by s, as for host */
		if n, ok := s.(syscall.Signal); ok {
			return 128 + int(n), nil
		}
	default:
	}
	var exit *exec.ExitError
	if errors.As(err, &exit) {
		if exit.ExitCode() == 255 {
			return exitUsage, fmt.Errorf("gogo run: ssh %s failed (exit 255)", r.port.dest)
		}
		return exit.ExitCode(), nil
	}
	if err != nil {
		return exitUsage, fmt.Errorf("gogo run: ssh %s: %v", r.port.dest, err)
	}
	return 0, nil
}

// sshRun is 'gogo run' of image img (built for tc) on the Pi at port.
func sshRun(r sshRunner, tc targetConf, img []byte, vmArgs, progArgs []string) (int, error) {
	server, err := r.findServer(tc.server)
	if err != nil {
		return exitUsage, err
	}
	if err := r.copyImage(img); err != nil {
		return exitUsage, err
	}
	return r.run(server, tc.name, vmArgs, progArgs)
}
