package main

// Targets: who a program is built for (design 2026-12-01 §3). host, the
// default, is this computer, and a server; sticks3 and cardputer are the
// boards. The target comes from --target, else from the gogo.toml in the
// program's directory or the nearest one above it (up to the repository
// root or $HOME), else it is host. Nothing infers it.
//
// The target decides:
//   - the actor identity: wide on host (what the server runtime runs),
//     compact on a board;
//   - what the program may require: a board's drivers and mounts, or
//     host's (everything a board has, simulated, plus the server-only
//     peer and resolve). A requirement another target has and this one
//     lacks is a compile error naming the package (checkTarget);
//   - what 'gogo run' does: run on this computer, or build, flash and
//     show the board's output.
//
// Transition (docs/plans/2026-12-01-toolchain.md): 'gogo run' on host
// still runs gogovm, which has the compact identity and no server ports,
// so it compiles compact and refuses the server-only packages with a
// pointer to the server runtime.

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"gogotools/compiler"
)

const hostTarget = "host"

// targetNames lists the targets, host first.
func targetNames() []string {
	names := []string{hostTarget}
	var boards []string
	for b := range fwBoards {
		boards = append(boards, b)
	}
	sort.Sort(sort.Reverse(sort.StringSlice(boards))) // sticks3, cardputer
	return append(names, boards...)
}

func isBoard(t string) bool { _, ok := fwBoards[t]; return ok }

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
	name string
	from string // "--target", "gogo.toml at <path>" or "default"
	port string // gogo.toml's port ("" when not set)
	toml string // the gogo.toml read, "" for none
	vm   map[string]string
}

func (t targetConf) board() bool { return isBoard(t.name) }

// wide reports whether the target builds the wide identity.
func (t targetConf) wide() bool { return t.name == hostTarget }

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

// readToml reads the small subset of TOML gogo.toml uses: key = "value"
// lines, # comments, and a [vm] section of key = value lines.
func readToml(path string) (target, port string, vm map[string]string, err error) {
	f, err := os.Open(path)
	if err != nil {
		return "", "", nil, err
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
				return "", "", nil, bad(fmt.Sprintf("unknown section %s (gogo.toml has target, port and a [vm] section)", line))
			}
			section = "vm"
			continue
		}
		key, val, ok := strings.Cut(line, "=")
		if !ok {
			return "", "", nil, bad(`want key = "value"`)
		}
		key, val = strings.TrimSpace(key), strings.TrimSpace(val)
		if len(val) >= 2 && val[0] == '"' && val[len(val)-1] == '"' {
			val = val[1 : len(val)-1]
		} else if section == "" {
			return "", "", nil, bad(fmt.Sprintf(`the value of %s must be quoted: %s = "%s"`, key, key, val))
		}
		switch {
		case section == "vm":
			if _, ok := tomlVMKeys[key]; !ok {
				return "", "", nil, bad(fmt.Sprintf("unknown [vm] key %s (want one of %s)", key, strings.Join(sortedKeys(tomlVMKeys), ", ")))
			}
			if vm == nil {
				vm = map[string]string{}
			}
			vm[key] = val
		case key == "target":
			target = val
		case key == "port":
			port = val
		default:
			return "", "", nil, bad(fmt.Sprintf("unknown key %s (gogo.toml has target, port and a [vm] section)", key))
		}
	}
	return target, port, vm, sc.Err()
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
	if p := findToml(dir); p != "" {
		target, port, vm, err := readToml(p)
		if err != nil {
			return t, fmt.Errorf("gogo: %v", err)
		}
		t.toml, t.port, t.vm = p, port, vm
		if target != "" {
			t.name, t.from = target, "gogo.toml at "+p
			if err := checkTargetName(target, "in "+p); err != nil {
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
	return t, nil
}

// hostOnly lists the requirements only the host's server runtime
// provides: gogo/peer's and gogo/resolve's ports (those packages say
// //gogo:targets host; a program of its own may open the ports too).
var hostOnly = map[string]bool{"peer": true, "resolve": true}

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
	for n := range hostOnly {
		m[n] = true
	}
	return m
}

// targetProvides is what target t provides of knownRequirements: host
// simulates every board's hardware and has the server-only ports.
func targetProvides(t string) map[string]bool {
	if isBoard(t) {
		return boardProvides(t)
	}
	return knownRequirements()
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
// target t lacks; onGogovm is 'gogo run' on host, which runs gogovm and
// so lacks the server-only ports too (the transition).
func checkTarget(prog *compiler.Program, t targetConf, wide, onGogovm bool) error {
	srcs, _ := compiler.RequirementSources(prog, compiler.CompileOptions{WideIdentity: wide})
	known, has := knownRequirements(), targetProvides(t.name)
	var msgs []string
	seen := map[string]bool{}
	// A package that names its targets (//gogo:targets) is refused
	// elsewhere when the image uses it (compiler.UsedPackages: not for an
	// import alone, nor a branch the identity prunes); 'gogo run' on host
	// refuses the host-only ones (the transition).
	used := compiler.UsedPackages(prog, compiler.CompileOptions{WideIdentity: wide})
	for _, pkg := range prog.Libs {
		if pkg.Targets == nil || !used[pkg.Pkg.Path()] {
			continue
		}
		path := pkg.Pkg.Path()
		ok := false
		for _, n := range pkg.Targets {
			ok = ok || n == t.name
		}
		switch {
		case !ok:
			where := "available on " + strings.Join(pkg.Targets, ", ")
			if len(pkg.Targets) == 1 {
				where = pkg.Targets[0] + " only"
			}
			msgs = append(msgs, fmt.Sprintf("%s is not available on target %s (%s)", path, t.name, where))
		case onGogovm && len(pkg.Targets) == 1 && pkg.Targets[0] == hostTarget:
			msgs = append(msgs, fmt.Sprintf("%s needs the server runtime, which 'gogo run' does not use yet: build the program with 'gogo build' and run it with gogopeer (book chapter 24)", path))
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
		switch {
		case !has[s.Name]:
			seen[what] = true
			where := "available on " + strings.Join(targetsWith(s.Name), ", ")
			if hostOnly[s.Name] {
				where = "host only"
			}
			msgs = append(msgs, fmt.Sprintf("%s is not available on target %s (%s)", what, t.name, where))
		case onGogovm && hostOnly[s.Name]:
			seen[what] = true
			msgs = append(msgs, fmt.Sprintf("%s needs the server runtime, which 'gogo run' does not use yet: build the program with 'gogo build' and run it with gogopeer (book chapter 24)", what))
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

// targetHelp is 'gogo help target'.
const targetHelp = `A program's target is who it is built for:

  host        this computer, and a server (the default)
  sticks3     the M5StickS3 board
  cardputer   the M5Cardputer board

The target decides how the program is compiled (its actor identity, and
what it may use: a board's hardware, or the host's), and what 'gogo run'
does: on host it runs the program on this computer; on a board it builds
the program, installs it on the board connected ('gogo flash'), and shows
the board's output until the program ends or you press Ctrl-C.

Write the target once, in a file gogo.toml in the program's directory or
any directory above it (up to the repository root or your home):

  target = "sticks3"
  port   = "/dev/cu.usbmodem101"   # optional: the board's serial port

  [vm]                             # optional, host only: the VM limits
  actor_memory = "64K"             # (as 'gogo run -actor-memory'; also
                                   # memory, max_actors, max_ports,
                                   # max_links, handles)

--target overrides it for one command (gogo run --target host app);
without either, the target is host. 'gogo env' prints the target in use
and where it came from.

Using what the target does not have is a compile error, for example:

  gogo/peer is not available on target sticks3 (host only)
  main.gg:9:9: the "kbd" driver is not available on target sticks3
  (available on host, cardputer)

The host simulates a board's screen, keys, GPIO and storage
(-fs-root), so a board program also runs with 'gogo run --target host'.
To try it by the board's own rules (its memory and its hardware) without
the board, build it for the board and run it in gogo-sim:

  gogo build --target sticks3 -o app.ggb app && gogo-sim --board sticks3 app.ggb

Until the host runtime is one program, 'gogo run' on host runs gogovm:
it compiles the compact identity and has no server ports, so a program
that uses gogo/peer or gogo/resolve is built with 'gogo build' and run
with the server runtime (gogopeer; book chapter 24).`
