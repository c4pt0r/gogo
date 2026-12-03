package main

// Targets: who a program is built for (design 2026-12-01 §3, and
// 2026-12-02-rpi-board-design.md §5 for the Linux boards). host, the
// default, is this computer, and a server; sticks3 and cardputer are the
// ESP32 boards (firmware); rpi and rpi-<hat> are Linux boards, a Raspberry
// Pi run by gogo-server with a board profile (boards/). The target comes
// from --target, else from the gogo.toml in the program's directory or the
// nearest one above it (up to the repository root or $HOME), else it is
// host. Nothing infers it.
//
// Each target has a kind: host, esp32 or linux-board. host and the Linux
// boards are the server targets: their runtime is gogo-server, so a
// library may name them all with //gogo:targets server.
//
// The target decides:
//   - the actor identity: wide on a server target (what gogo-server
//     runs), compact on an ESP32 board;
//   - what the program may require: a board's drivers and mounts, or
//     host's (hostProvides: the board hardware this computer emulates,
//     its own TCP sockets, and the server-only peer and resolve). A
//     requirement another target has and this one lacks is a compile
//     error naming the package (checkTarget);
//   - what 'gogo run' does: run on this computer in gogo-server, or build,
//     flash and show the board's output.

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"gogotools/boards"
	"gogotools/compiler"
)

const hostTarget = "host"

// Target kinds.
const (
	kindHost       = "host"
	kindESP32      = "esp32"       // firmware board: compact identity, gogo flash, gogo firmware
	kindLinuxBoard = "linux-board" // gogo-server --board PROFILE: wide identity, deployed over ssh
)

// serverKind is the //gogo:targets name of every target whose runtime is
// gogo-server: host and the Linux boards.
const serverKind = "server"

// targetNames lists the targets: host, the ESP32 boards, the Linux boards.
func targetNames() []string {
	names := []string{hostTarget}
	var fw []string
	for b := range fwBoards {
		fw = append(fw, b)
	}
	sort.Sort(sort.Reverse(sort.StringSlice(fw))) // sticks3, cardputer
	return append(append(names, fw...), boards.Names()...)
}

// isBoard reports whether t is an ESP32 board (has firmware).
func isBoard(t string) bool { _, ok := fwBoards[t]; return ok }

// isLinuxBoard reports whether t is a Linux board (a built-in profile).
func isLinuxBoard(t string) bool { return boards.Builtin(t) }

// targetKind is t's kind.
func targetKind(t string) string {
	switch {
	case isBoard(t):
		return kindESP32
	case isLinuxBoard(t):
		return kindLinuxBoard
	}
	return kindHost
}

// serverTargets lists the targets //gogo:targets server names.
func serverTargets() []string {
	var out []string
	for _, t := range targetNames() {
		if targetKind(t) != kindESP32 {
			out = append(out, t)
		}
	}
	return out
}

// tomlName is the project file.
const tomlName = "gogo.toml"

// tomlVMKeys maps the keys of gogo.toml's [vm] section (the vm.* config
// keys' names) to 'gogo run's flags.
var tomlVMKeys = map[string]string{
	"actor_memory": "actor-memory",
	"memory":       "memory",
	"max_actors":   "max-actors",
	"max_ports":    "max-ports",
	"max_links":    "max-links",
	"handles":      "bytes-handles",
}

// targetConf is the resolved target and where each part came from.
type targetConf struct {
	name    string
	from    string // "--target", "gogo.toml at <path>" or "default"
	port    string // gogo.toml's port ("" when not set)
	toml    string // the gogo.toml read, "" for none
	vm      map[string]string
	profile string // gogo.toml's board: a custom board profile file, made absolute ("" for none)
	server  string // gogo.toml's server: gogo-server's path on the device ("" for none)
}

// board reports whether the target is an ESP32 board (firmware: gogo
// flash, the board's serial console).
func (t targetConf) board() bool { return isBoard(t.name) }

// linuxBoard reports whether the target is a Linux board (gogo-server
// --board on a device).
func (t targetConf) linuxBoard() bool { return isLinuxBoard(t.name) }

// wide reports whether the target builds the wide identity: every server
// target (host and the Linux boards).
func (t targetConf) wide() bool { return !t.board() }

// findToml returns the gogo.toml in dir or the nearest one above it,
// stopping after the repository root (a directory with .git) or $HOME;
// "" for none.
func findToml(dir string) string {
	dir, err := filepath.Abs(dir)
	if err != nil {
		return ""
	}
	home, _ := os.UserHomeDir()
	for {
		p := filepath.Join(dir, tomlName)
		if fi, err := os.Stat(p); err == nil && !fi.IsDir() {
			return p
		}
		if _, err := os.Stat(filepath.Join(dir, ".git")); err == nil {
			return ""
		}
		if home != "" && dir == filepath.Clean(home) {
			return ""
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			return ""
		}
		dir = parent
	}
}

// tomlFile is what a gogo.toml says.
type tomlFile struct {
	target, port string
	board        string // a custom board profile, as written (relative to the gogo.toml)
	server       string // gogo-server's path on a Linux board
	vm           map[string]string
	boardLine    int
	serverLine   int
}

// readToml reads the small subset of TOML gogo.toml uses: key = "value"
// lines, # comments, and a [vm] section of key = value lines.
func readToml(path string) (t tomlFile, err error) {
	f, err := os.Open(path)
	if err != nil {
		return t, err
	}
	defer f.Close()
	section := ""
	sc := bufio.NewScanner(f)
	for n := 1; sc.Scan(); n++ {
		line := sc.Text()
		quoted := false
		for i, c := range line {
			if c == '"' {
				quoted = !quoted
			} else if c == '#' && !quoted {
				line = line[:i]
				break
			}
		}
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		bad := func(why string) error { return fmt.Errorf("%s:%d: %s", path, n, why) }
		if strings.HasPrefix(line, "[") {
			if line != "[vm]" {
				return t, bad(fmt.Sprintf("unknown section %s (gogo.toml has target, port, board, server and a [vm] section)", line))
			}
			section = "vm"
			continue
		}
		key, val, ok := strings.Cut(line, "=")
		if !ok {
			return t, bad(`want key = "value"`)
		}
		key, val = strings.TrimSpace(key), strings.TrimSpace(val)
		if len(val) >= 2 && val[0] == '"' && val[len(val)-1] == '"' {
			val = val[1 : len(val)-1]
		} else if section == "" {
			return t, bad(fmt.Sprintf(`the value of %s must be quoted: %s = "%s"`, key, key, val))
		}
		switch {
		case section == "vm":
			if _, ok := tomlVMKeys[key]; !ok {
				return t, bad(fmt.Sprintf("unknown [vm] key %s (want one of %s)", key, strings.Join(sortedKeys(tomlVMKeys), ", ")))
			}
			if t.vm == nil {
				t.vm = map[string]string{}
			}
			t.vm[key] = val
		case key == "target":
			t.target = val
		case key == "port":
			t.port = val
		case key == "board":
			t.board, t.boardLine = val, n
		case key == "server":
			t.server, t.serverLine = val, n
		default:
			return t, bad(fmt.Sprintf("unknown key %s (gogo.toml has target, port, board, server and a [vm] section)", key))
		}
	}
	return t, sc.Err()
}

func sortedKeys(m map[string]string) []string {
	var k []string
	for n := range m {
		k = append(k, n)
	}
	sort.Strings(k)
	return k
}

// checkTargetName reports an unknown target, with the nearest name.
func checkTargetName(name, from string) error {
	for _, t := range targetNames() {
		if t == name {
			return nil
		}
	}
	msg := fmt.Sprintf("unknown target %q (%s)", name, from)
	best, bestD := "", 3
	for _, t := range targetNames() {
		if d := editDistance(name, t); d < bestD {
			best, bestD = t, d
		}
	}
	if best != "" {
		msg += fmt.Sprintf("; did you mean %q?", best)
	}
	return fmt.Errorf("%s; the targets are %s", msg, strings.Join(targetNames(), ", "))
}

// resolveTarget returns the target of a program at program ("" for the
// current directory): flagVal (--target) if set, else gogo.toml's, else
// host.
func resolveTarget(flagVal string, flagGiven bool, program string) (targetConf, error) {
	dir := "."
	if program != "" {
		if fi, err := os.Stat(program); err == nil && fi.IsDir() {
			dir = program
		} else {
			dir = filepath.Dir(program)
		}
	}
	t := targetConf{name: hostTarget, from: "default"}
	var tf tomlFile
	if p := findToml(dir); p != "" {
		var err error
		if tf, err = readToml(p); err != nil {
			return t, fmt.Errorf("gogo: %v", err)
		}
		t.toml, t.port, t.vm, t.server = p, tf.port, tf.vm, tf.server
		if tf.board != "" {
			t.profile = tf.board
			if !filepath.IsAbs(t.profile) {
				t.profile = filepath.Join(filepath.Dir(p), t.profile)
			}
		}
		if tf.target != "" {
			t.name, t.from = tf.target, "gogo.toml at "+p
			if err := checkTargetName(tf.target, "in "+p); err != nil {
				return t, fmt.Errorf("gogo: %v", err)
			}
		}
	}
	if flagGiven {
		t.name, t.from = flagVal, "--target"
		if err := checkTargetName(flagVal, "--target"); err != nil {
			return t, fmt.Errorf("gogo: %v", err)
		}
	}
	// board and server describe a Linux board: refused for any other target.
	if !t.linuxBoard() {
		if tf.board != "" {
			return t, fmt.Errorf("gogo: %s:%d: board is for target rpi (a custom Raspberry Pi HAT profile); the target is %s (from %s)", t.toml, tf.boardLine, t.name, t.from)
		}
		if tf.server != "" {
			return t, fmt.Errorf("gogo: %s:%d: server is for a Raspberry Pi target (rpi, rpi-<hat>); the target is %s (from %s)", t.toml, tf.serverLine, t.name, t.from)
		}
	}
	if tf.board != "" && t.name != "rpi" {
		return t, fmt.Errorf("gogo: %s:%d: a custom board profile goes with target = \"rpi\" (it extends rpi), not %s", t.toml, tf.boardLine, t.name)
	}
	return t, nil
}

// serverOnly lists the requirements only gogo-server provides: gogo/peer's
// and gogo/resolve's ports (those packages say //gogo:targets server; a
// program of its own may open the ports too).
var serverOnly = map[string]bool{"peer": true, "resolve": true}

// boardProvides is what board's firmware can provide: the base, and what
// each of its features builds (fwFeatures, fwBoards).
func boardProvides(board string) map[string]bool {
	m := map[string]bool{}
	for _, n := range fwBase {
		m[n] = true
	}
	for _, f := range fwFeatures {
		if fwBoards[board].has[f.name] {
			for _, n := range f.provides {
				m[n] = true
			}
		}
	}
	return m
}

// knownRequirements is every requirement name some target provides.
// Others (a board port of a driver component, an embedding host's port)
// are not checked here: the runtime checks them when it loads the image.
func knownRequirements() map[string]bool {
	m := map[string]bool{}
	for b := range fwBoards {
		for n := range boardProvides(b) {
			m[n] = true
		}
	}
	for _, f := range fwFeatures {
		for _, n := range f.provides {
			m[n] = true
		}
	}
	for n := range serverOnly {
		m[n] = true
	}
	for _, b := range boards.Names() {
		for n := range targetProvides(b) {
			m[n] = true
		}
	}
	return m
}

// hostProvides is what the host runtime has (gogo-server's local mode,
// platform/unix/server_local.c, and its server ports): the board hardware
// a computer can emulate (the screen, GPIO, the keyboard, battery, motion
// sensor, infrared and audio simulated from standard input, /flash and
// /sd), float, the computer's own TCP sockets, and the server-only peer
// and resolve. A board's network stack (netif, udp, and so DHCP, DNS, TLS
// and the v1 node port) and Bluetooth are not: a program that uses them
// is a board program, which gogo-sim runs on this computer.
var hostProvides = []string{"gpio", "/flash", "/sd", "kbd", "power", "imu", "ir_tx", "ir_rx", "mic", "speaker",
	"screen", "float", "tcp", "tcp_listen", "peer", "resolve"}

// targetProvides is what target t provides of knownRequirements.
func targetProvides(t string) map[string]bool {
	if isBoard(t) {
		return boardProvides(t)
	}
	if isLinuxBoard(t) {
		m := map[string]bool{}
		if p, err := boards.Load(t); err == nil {
			for _, n := range p.Provides() {
				m[n] = true
			}
		}
		return m
	}
	m := map[string]bool{}
	for _, n := range hostProvides {
		m[n] = true
	}
	return m
}

// targetsWith lists the targets that provide requirement name.
func targetsWith(name string) []string {
	var out []string
	for _, t := range targetNames() {
		if targetProvides(t)[name] {
			out = append(out, t)
		}
	}
	return out
}

// checkTarget reports, as one error, every requirement of prog that
// target t lacks.
func checkTarget(prog *compiler.Program, t targetConf, wide bool) error {
	srcs, _ := compiler.RequirementSources(prog, compiler.CompileOptions{WideIdentity: wide})
	known, has := knownRequirements(), targetProvides(t.name)
	if t.profile != "" {
		p, err := boards.LoadFile(t.profile)
		if err != nil {
			return fmt.Errorf("gogo: board profile: %v", err)
		}
		has = map[string]bool{}
		for _, n := range p.Provides() {
			has[n] = true
		}
	}
	var msgs []string
	seen := map[string]bool{}
	// A package that names its targets (//gogo:targets) is refused
	// elsewhere when the image uses it (compiler.UsedPackages: not for an
	// import alone, nor a branch the identity prunes).
	used := compiler.UsedPackages(prog, compiler.CompileOptions{WideIdentity: wide})
	for _, pkg := range prog.Libs {
		if pkg.Targets == nil || !used[pkg.Pkg.Path()] {
			continue
		}
		path := pkg.Pkg.Path()
		ok := false
		var names []string // the targets named, the server kind expanded
		for _, n := range pkg.Targets {
			if n == serverKind {
				names = append(names, serverTargets()...)
			} else {
				names = append(names, n)
			}
		}
		for _, n := range names {
			ok = ok || n == t.name
		}
		if !ok {
			where := "available on " + strings.Join(names, ", ")
			if len(pkg.Targets) == 1 && pkg.Targets[0] == serverKind {
				where = "available on server targets (" + strings.Join(names, ", ") + ")"
			} else if len(names) == 1 {
				where = names[0] + " only"
			}
			msgs = append(msgs, fmt.Sprintf("%s is not available on target %s (%s)", path, t.name, where))
		}
		seen[path] = true
	}
	for _, s := range srcs {
		if !known[s.Name] {
			continue
		}
		what := s.Pkg
		if s.Pkg == "main" || !strings.HasPrefix(s.Pkg, "gogo/") {
			kind := fmt.Sprintf("the %q driver", s.Name)
			if strings.HasPrefix(s.Name, "/") {
				kind = s.Name
			}
			what = fmt.Sprintf("%s: %s", s.Pos, kind)
		}
		if seen[what] || seen[s.Pkg] {
			continue
		}
		if !has[s.Name] {
			seen[what] = true
			where := "available on " + strings.Join(targetsWith(s.Name), ", ")
			if serverOnly[s.Name] {
				where = "available on server targets (" + strings.Join(serverTargets(), ", ") + ")"
			} else if t.name == hostTarget {
				where += "; on this computer, build it for a board and run it in gogo-sim"
			}
			msgs = append(msgs, fmt.Sprintf("%s is not available on target %s (%s)", what, t.name, where))
		}
	}
	if len(msgs) == 0 {
		return nil
	}
	return fmt.Errorf("%s\n(target %s, from %s; see 'gogo help target')", strings.Join(msgs, "\n"), t.name, t.from)
}

// imageIsWide reports whether img requires the wide identity (an image
// built for target host).
func imageIsWide(img []byte) bool {
	names, err := compiler.ImageRequires(img)
	if err != nil {
		return false
	}
	for _, n := range names {
		if n == compiler.WideIdentityRequirement {
			return true
		}
	}
	return false
}

// imageIsCompact reports whether img is a well-formed image built with
// the compact identity (for a board, the v1 star or libgogo).
func imageIsCompact(img []byte) bool {
	_, err := compiler.ImageRequires(img)
	return err == nil && !imageIsWide(img)
}

// targetHelp is 'gogo help target'.
const targetHelp = `A program's target is who it is built for:

  host               this computer, and a server (the default)
  sticks3            the M5StickS3 board
  cardputer          the M5Cardputer board
  rpi                a Raspberry Pi, the bare 40-pin header
  rpi-whisplay       a Raspberry Pi with a PiSugar Whisplay HAT
  rpi-whisplay-joy   a Raspberry Pi with a Whisplay Joy HAT

Each target has a kind: host; esp32 (sticks3, cardputer: boards that run
gogo's firmware); or linux-board (rpi, rpi-<hat>: a Raspberry Pi that runs
gogo-server with the HAT's board profile, boards/ in the gogo source).
host and the Raspberry Pi targets are the server targets: their runtime
is gogo-server, and a library may name them all as //gogo:targets server.

The target decides how the program is compiled (its actor identity, and
what it may use: a board's hardware, or the host's), and what 'gogo run'
does: on host it runs the program on this computer; on an ESP32 board it
builds the program, installs it on the board connected ('gogo flash'),
and shows the board's output until the program ends or you press Ctrl-C;
for a Raspberry Pi it copies the image to the Pi over ssh (the port is
ssh://HOST, an alias of your ~/.ssh/config works) and runs it there in
gogo-server --board <target>, in the foreground: Ctrl-C ends it, and the
exit status is the program's. 'gogo run -simulate' runs a Pi program on
this computer instead, in gogo-server --board <target> --simulate, with
the Pi's hardware simulated (the HAT's button and LEDs as gpio lines on
standard input and stderr, its screen on the terminal at the HAT's size).

Write the target once, in a file gogo.toml in the program's directory or
any directory above it (up to the repository root or your home):

  target = "sticks3"
  port   = "/dev/cu.usbmodem101"   # optional: the board's serial port
                                   # (a Raspberry Pi: "ssh://HOST")

  [vm]                             # optional, server targets: the VM
  actor_memory = "64K"             # limits (as 'gogo run -actor-memory';
                                   # also memory, max_actors, max_ports,
                                   # max_links, handles)

A Raspberry Pi target may also say where gogo-server is on the Pi
(server = "/opt/gogo/gogo-server"; otherwise gogo looks for it with
command -v, in ~/.local/bin and in /usr/local/bin), and target = "rpi" may name a custom
HAT profile of your own (board = "hats/myhat.toml", extending rpi; it is
checked at build time, and running it needs a later release).

--target overrides it for one command (gogo run --target host app);
without either, the target is host. 'gogo env' prints the target in use
and where it came from.

Using what the target does not have is a compile error, for example:

  gogo/peer is not available on target sticks3 (available on server
  targets (host, rpi, rpi-whisplay, rpi-whisplay-joy))
  main.gg:9:9: the "kbd" driver is not available on target sticks3
  (available on host, cardputer)

A Raspberry Pi target provides gpio (with the HAT's button and LEDs as
gpio.ButtonA, gpio.LedRed, ...), /flash, the screen if the HAT has one,
TCP sockets, gogo/resolve and gogo/peer (within the program's own
process); not kbd, /sd, audio, IMU, infrared, Bluetooth or a board's
network stack.

On host, 'gogo run' runs the program in gogo-server, the same runtime a
server runs (book chapter 24): it has this computer's TCP sockets,
gogo/peer and gogo/resolve, and emulates a board's screen, keys, GPIO,
battery, motion sensor, infrared, audio and storage (-fs-root), so a
board program that uses only those also runs with 'gogo run --target host'.
A board's network stack (Wi-Fi, UDP, DHCP, DNS, TLS, gogo/node) and
Bluetooth are board-only. To try a board program by the board's own rules
(its memory and its hardware) without the board, build it for the board
and run it in gogo-sim:

  gogo build --target sticks3 -o app.ggb app && gogo-sim --board sticks3 app.ggb`
