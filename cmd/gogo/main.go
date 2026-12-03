// Command gogo compiles gogo programs to VM images, runs and disassembles
// them, and puts them on a board. `gogo` without arguments prints an
// overview of the commands, and `gogo help <command>` the help of one
// (help.go); flags.go says how every command parses its flags.
//
// `gogo build` compiles a directory (the build root) or one .gg file. Imports
// outside gogo/ are user packages, found in the build root and then in the
// search path: the directories of -path, else of $GOGOPATH, else $HOME/gogo
// (compiler.Config). `gogo env` prints the search path, the runtime and the
// version.
//
// `gogo run` on host builds a directory or a .gg file (one starting with
// #!, an executable script, counts as one too) to a temporary image first,
// then runs it in the host runtime, gogo-server's local mode
// (`gogo-server APP.ggb`), and exits with its status. The runtime is found
// by findServer.
//
// `gogo push` copies an image to the board's /flash (see push.go).
//
// `gogo info` prints an image's format, size, requirements and entries
// (see info.go).
//
// `gogo flash` writes an image to the ESP32-S3 image partition with an
// external esptool (see flash.go); `gogo monitor` captures the board's
// serial console (see monitor.go). `gogo config` edits the configuration
// store that sys.Config reads, on the board or locally (see config.go).
// `gogo device` shows the firmware of, scans, shows the counters of and formats /flash on the
// board (see device.go). `gogo setup` takes a new board to a running program (see setup.go).
package main

import (
	"bufio"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"runtime"
	"strings"
	"syscall"
	"time"

	"gogotools/boards"
	"gogotools/compiler"
)

const (
	buildUsage = "usage: gogo build [flags] <file" + sourceExt + "|dir>"
	envUsage   = "usage: gogo env [flags]"
	disUsage   = "usage: gogo dis <file" + imageExt + ">"
)

func main() {
	var code int
	var err error
	if len(os.Args) > 1 && os.Args[1] == "run" {
		code, err = runCmd(os.Args[2:])
	} else if err = run(os.Args[1:]); err != nil {
		code = exitUsage
	}
	var help helpError
	if errors.As(err, &help) {
		text := help.usage
		if c, ok := lookupHelp(help.cmd); ok {
			text = helpTextTiers(c, help.all)
		}
		fmt.Println(text)
		os.Exit(0)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
	}
	os.Exit(code)
}

const runUsage = "usage: gogo run [flags] <file" + sourceExt + "|dir|file" + imageExt + "> [args...]"

// runVMFlags are the VM's parameters (runtime/board/params.h) gogo run
// forwards to gogo-server as they are; gogo-server checks them.
var runVMFlags = []string{"actor-memory", "memory", "max-actors", "max-ports", "max-links", "bytes-handles"}

// runCmd implements `gogo run` and returns the process exit status: the
// VM's (exitcodes.go), the board's run (boardRun), or exitUsage for a
// usage, build or toolchain error. What it does depends on the target
// (target.go): on host it runs the program on this computer, on a board
// it builds, flashes and shows the board's output.
func runCmd(args []string) (int, error) {
	// -key c=pin (unix tty mode), -fs-root DIR (host directory behind
	// /flash and /sd) and the VM's parameters (runVMFlags, or gogo.toml's
	// [vm]) are forwarded to gogo-server; -path dirs is the package search
	// path of the build; -port, -esptool, -timeout and -no-usb-reset are
	// for a board.
	fs := newFlags("run")
	var keys listFlag
	fs.Var(&keys, "key", "")
	fsRoot := fs.String("fs-root", "", "")
	vmFlags := map[string]*string{}
	for _, f := range runVMFlags {
		vmFlags[f] = fs.String(f, "", "")
	}
	getPath := addPathFlag(fs)
	targetFlag := fs.String("target", "", "")
	port := fs.String("port", "", "")
	esptool := fs.String("esptool", "", "")
	timeout := 0 * time.Second
	fs.Var(secondsFlag{&timeout}, "timeout", "")
	noReset := addNoUSBResetFlag(fs)
	simulate := fs.Bool("simulate", false, "")
	screenMode := fs.String("screen", "", "")
	// Everything after the program is the program's (sys.Args), as for
	// `go run`: flags come before it.
	args, err := parseFlagsRaw(fs, args, runUsage, func(pos []string) bool { return len(pos) > 0 })
	if err != nil {
		return exitUsage, err
	}
	path := getPath()
	if len(args) == 0 {
		return exitUsage, usageError("run", "missing program (a directory, a "+sourceExt+" file or a "+imageExt+" image)", runUsage)
	}
	target, progArgs := args[0], args[1:]
	fi, err := statProgram("run", target)
	if err != nil {
		return exitUsage, err
	}
	tc, err := resolveTarget(*targetFlag, flagSet(fs, "target"), target)
	if err != nil {
		return exitUsage, err
	}
	if *simulate && !tc.linuxBoard() {
		return exitUsage, usageError("run", fmt.Sprintf("-simulate is for a Raspberry Pi target (rpi, rpi-<hat>); the target is %s (from %s)", tc.name, tc.from), runUsage)
	}
	if flagSet(fs, "screen") && !*simulate && tc.linuxBoard() {
		return exitUsage, usageError("run", "-screen is for the simulated board: add -simulate", runUsage)
	}
	var vmArgs []string
	var remote *sshPort // a Pi target run on the Pi
	if tc.linuxBoard() {
		if tc.profile != "" {
			return exitUsage, fmt.Errorf("gogo run: %s: a custom board profile (board = in %s) needs gogo-server --board-file, which is not in this release; use a built-in target (%s)", tc.profile, tc.toml, strings.Join(boards.Names(), ", "))
		}
		for _, f := range []string{"esptool", "timeout"} {
			if flagSet(fs, f) {
				return exitUsage, usageError("run", fmt.Sprintf("-%s is for an ESP32 board target; the target is %s (from %s)", f, tc.name, tc.from), runUsage)
			}
		}
		if *simulate {
			if flagSet(fs, "port") {
				return exitUsage, usageError("run", "-port is for running on the Pi, not with -simulate", runUsage)
			}
			vmArgs = append(vmArgs, "--board", tc.name, "--simulate")
			if *screenMode != "" {
				vmArgs = append(vmArgs, "--screen", *screenMode)
			}
		} else {
			p := *port
			if p == "" {
				p = tc.port
			}
			sp, isSSH, err := parseSSHPort(p)
			if err != nil {
				return exitUsage, fmt.Errorf("gogo run: %v", err)
			}
			if !isSSH {
				return exitUsage, fmt.Errorf("gogo run: target %s (from %s) runs on the Raspberry Pi: give its ssh address, port = \"ssh://HOST\" in gogo.toml (or -port ssh://HOST); or, to run it on this computer with the board simulated, add -simulate", tc.name, tc.from)
			}
			for _, f := range []string{"key", "fs-root"} {
				if flagSet(fs, f) {
					return exitUsage, usageError("run", fmt.Sprintf("-%s is for this computer (host, or -simulate); on the Pi, /flash is ~/.local/share/gogo/flash", f), runUsage)
				}
			}
			remote = &sp
		}
		// The profile's [vm] defaults, below gogo.toml's [vm] and the flags.
		if p, err := boards.Load(tc.name); err == nil {
			for k, v := range p.VM {
				if _, set := tc.vm[k]; !set {
					if tc.vm == nil {
						tc.vm = map[string]string{}
					}
					tc.vm[k] = v
				}
			}
		}
	} else if flagSet(fs, "screen") {
		return exitUsage, usageError("run", "-screen is for -simulate (a Raspberry Pi target)", runUsage)
	}
	if tc.board() {
		for _, f := range append([]string{"key", "fs-root"}, runVMFlags...) {
			if flagSet(fs, f) {
				return exitUsage, usageError("run", fmt.Sprintf("-%s is for target host; the target is %s (from %s)", f, tc.name, tc.from), runUsage)
			}
		}
		if len(tc.vm) > 0 {
			return exitUsage, fmt.Errorf("gogo run: the [vm] section of %s is for target host; on a board, set the limits with 'gogo config set vm.<key> <value>'", tc.toml)
		}
		if len(progArgs) > 0 {
			return exitUsage, usageError("run", "a board program takes no arguments (target "+tc.name+")", runUsage)
		}
		if *port == "" {
			*port = tc.port
		}
		err := boardRun(defaultFlasher(), tc, target, fi.IsDir() || isSourceFile(target), path, *port, *esptool, timeout, *noReset, defaultMonitorEnv())
		if err != nil {
			return exitUsage, err
		}
		return 0, nil
	}
	for _, f := range []string{"port", "esptool", "timeout"} {
		if flagSet(fs, f) && remote == nil {
			return exitUsage, usageError("run", fmt.Sprintf("-%s is for a board target; the target is host (from %s)", f, tc.from), runUsage)
		}
	}
	for _, k := range keys {
		vmArgs = append(vmArgs, "--key", k)
	}
	if *fsRoot != "" {
		vmArgs = append(vmArgs, "--fs-root", *fsRoot)
	}
	for _, key := range sortedKeys(tc.vm) {
		if f := tomlVMKeys[key]; *vmFlags[f] == "" {
			*vmFlags[f] = tc.vm[key]
		}
	}
	for _, f := range runVMFlags {
		if v := *vmFlags[f]; v != "" {
			vmArgs = append(vmArgs, "--"+f, v)
		}
	}
	image := target
	if fi.IsDir() || isSourceFile(target) {
		tmp, err := os.MkdirTemp("", "gogo-run-")
		if err != nil {
			return exitUsage, err
		}
		defer os.RemoveAll(tmp)
		image = filepath.Join(tmp, "main"+imageExt)
		if err := buildFor(target, image, path.path(), tc, true); err != nil {
			return exitUsage, err
		}
	} else if path.set {
		return exitUsage, usageError("run", "-path is for building a directory or "+sourceExt+" file, not for an image", runUsage)
	} else if !strings.HasSuffix(target, imageExt) && !isImageFile(target) {
		return exitUsage, fmt.Errorf("gogo run: %s: not a gogo program: want a %s file, a directory of %s files or a %s image (a file of source without %s must start with #!)", target, sourceExt, sourceExt, imageExt, sourceExt)
	} else if img, err := os.ReadFile(target); err == nil && imageIsCompact(img) {
		return exitUsage, fmt.Errorf("gogo run: %s is built for a board (the compact identity): run it on the board with 'gogo flash %s', or on this computer by the board's rules with 'gogo-sim --board BOARD %s'; to run it here as a host program, build it for target host (gogo build)", target, target, target)
	}
	if remote != nil {
		img, err := os.ReadFile(image)
		if err != nil {
			return exitUsage, err
		}
		if !imageIsWide(img) {
			return exitUsage, fmt.Errorf("gogo run: %s is not built for a Raspberry Pi target (the wide identity): build it with --target %s", target, tc.name)
		}
		return sshRun(newSSHRunner(*remote), tc, img, vmArgs, progArgs)
	}
	if runtime.GOOS == "windows" {
		return exitUsage, fmt.Errorf("gogo run: target host needs gogo-server, which runs on Linux and macOS; on Windows, build the program for a board (--target sticks3) and run it there")
	}
	vm, _, err := findServer()
	if err != nil {
		return exitUsage, err
	}
	cmd := exec.Command(vm, append(append(vmArgs, image), progArgs...)...)
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	// Forward SIGINT/SIGTERM to the VM and wait for it, so the VM can
	// restore the terminal, nothing is orphaned and the temp image is
	// removed by the defer above.
	sigs := make(chan os.Signal, 4)
	signal.Notify(sigs, os.Interrupt, syscall.SIGTERM)
	defer signal.Stop(sigs)
	if err := cmd.Start(); err != nil {
		return exitUsage, fmt.Errorf("gogo: running %s: %v", vm, err)
	}
	done := make(chan struct{})
	go func() {
		for {
			select {
			case s := <-sigs:
				cmd.Process.Signal(s)
			case <-done:
				return
			}
		}
	}()
	err = cmd.Wait()
	close(done)
	if err != nil {
		var exit *exec.ExitError
		if errors.As(err, &exit) {
			if ws, ok := exit.Sys().(syscall.WaitStatus); ok && ws.Signaled() {
				return 128 + int(ws.Signal()), nil
			}
			if exit.ExitCode() >= 0 {
				return exit.ExitCode(), nil
			}
		}
		return exitUsage, fmt.Errorf("gogo: running %s: %v", vm, err)
	}
	return 0, nil
}

// serverName is the host runtime's file name, and serverAsset the name of
// the release asset that holds it for this OS and CPU (tools/release.sh).
var (
	serverName  = "gogo-server" + exeSuffix(runtime.GOOS)
	serverAsset = "gogo-server-" + runtime.GOOS + "-" + runtime.GOARCH + exeSuffix(runtime.GOOS)
)

func exeSuffix(goos string) string {
	if goos == "windows" {
		return ".exe"
	}
	return ""
}

// findServer returns the host runtime `gogo run` starts and where it was
// found: $GOGO_SERVER if set; else gogo-server (or the release asset name
// gogo-server-<os>-<arch>) in the directory of the gogo executable, as a
// release installs them; else build/gogo-server in the gogo repository
// (built by `make server`), the first directory containing a go.mod
// declaring `module gogotools`, searched upwards from the gogo executable
// and then from the current directory.
func findServer() (vm, from string, err error) {
	if vm := os.Getenv("GOGO_SERVER"); vm != "" {
		return vm, "$GOGO_SERVER", nil
	}
	var exeDir string
	if exe, err := os.Executable(); err == nil {
		if real, err := filepath.EvalSymlinks(exe); err == nil {
			exe = real
		}
		exeDir = filepath.Dir(exe)
	}
	wd, _ := os.Getwd()
	return lookServer(exeDir, wd)
}

// lookServer is findServer without $GOGO_SERVER: exeDir is the gogo
// executable's directory, wd the current directory ("" for unknown).
func lookServer(exeDir, wd string) (string, string, error) {
	var starts []string
	if exeDir != "" {
		for _, name := range []string{serverName, serverAsset} {
			vm := filepath.Join(exeDir, name)
			if fi, err := os.Stat(vm); err == nil && !fi.IsDir() {
				return vm, "next to gogo", nil
			}
		}
		starts = append(starts, exeDir)
	}
	if wd != "" {
		starts = append(starts, wd)
	}
	for _, dir := range starts {
		if repo, ok := findRepo(dir); ok {
			vm := filepath.Join(repo, "build", serverName)
			if _, err := os.Stat(vm); err != nil {
				return "", "", fmt.Errorf("gogo: gogo-server not found at %s (run `make server` in %s, or set GOGO_SERVER)", vm, repo)
			}
			return vm, "the gogo repository", nil
		}
	}
	where := "next to gogo"
	if exeDir != "" {
		where = "in " + exeDir
	}
	fix := "download " + serverAsset + " from a release into the directory of gogo (under that name, or renamed " + serverName + "), or set GOGO_SERVER"
	if runtime.GOOS != "darwin" && runtime.GOOS != "linux" {
		fix = "releases have gogo-server for macOS and Linux only"
	}
	return "", "", fmt.Errorf("gogo: cannot find gogo-server, the host runtime: no $GOGO_SERVER, no %s or %s %s, and not inside the gogo repository; %s", serverName, serverAsset, where, fix)
}

// findRepo walks up from dir to the directory whose go.mod says `module gogotools`.
func findRepo(dir string) (string, bool) {
	for {
		if isGogoModule(filepath.Join(dir, "go.mod")) {
			return dir, true
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			return "", false
		}
		dir = parent
	}
}

func isGogoModule(path string) bool {
	f, err := os.Open(path)
	if err != nil {
		return false
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		fields := strings.Fields(sc.Text())
		if len(fields) == 2 && fields[0] == "module" {
			return fields[1] == "gogotools"
		}
	}
	return false
}

func run(args []string) error {
	if len(args) == 0 {
		return errors.New(overview())
	}
	switch args[0] {
	case "build":
		return build(args[1:])
	case "env":
		return envCmd(args[1:], os.Stdout)
	case "dis":
		return disCmd(args[1:], os.Stdout)
	case "info":
		return infoCmd(args[1:], os.Stdout)
	case "flash":
		return defaultFlasher().flash(args[1:])
	case "push":
		return pushCmd(args[1:])
	case "monitor":
		return monitorCmd(args[1:])
	case "config":
		return configCmd(args[1:], os.Stdout)
	case "device":
		return deviceCmd(args[1:])
	case "firmware":
		return firmwareCmd(args[1:], os.Stdout, runIdfInRepo)
	case "setup":
		return setupCmd(args[1:])
	case "version":
		if pos, err := parseFlags(newFlags("version"), args[1:], versionUsage); err != nil {
			return err
		} else if len(pos) > 0 {
			return usageError("version", "no arguments expected", versionUsage)
		}
		fmt.Printf("gogo %s (image format %d.%d)\n", version, compiler.ImageMajor, compiler.ImageMinor)
		return nil
	case "-h", "-help", "--help":
		return helpError{usage: overview()}
	case "help":
		return helpCmd(args[1:])
	case "target":
		return fmt.Errorf("gogo: target is not a command: it is set with --target or in gogo.toml\nRun 'gogo help target' for details.")
	}
	return unknownCommand(args[0])
}

// pathFlag parses the value of -path: nil (the default search path,
// compiler.SearchPath) when not given.
type pathFlag struct {
	set  bool
	dirs []string
}

func (p pathFlag) path() []string {
	if p.set {
		return p.dirs
	}
	return compiler.SearchPath()
}

// addPathFlag defines -path on fs; call get after parsing.
func addPathFlag(fs *flag.FlagSet) (get func() pathFlag) {
	v := fs.String("path", "", "")
	return func() pathFlag {
		if !flagSet(fs, "path") {
			return pathFlag{}
		}
		return pathFlag{true, compiler.SplitPath(*v)}
	}
}

func build(args []string) error {
	fs := newFlags("build")
	out := fs.String("o", "", "")
	identity := fs.String("actor-identity", "", "")
	targetFlag := fs.String("target", "", "")
	path := addPathFlag(fs)
	pos, err := parseFlags(fs, args, buildUsage)
	if err != nil {
		return err
	}
	if len(pos) != 1 {
		return usageError("build", "want one directory or "+sourceExt+" file", buildUsage)
	}
	if _, err := statProgram("build", pos[0]); err != nil {
		return err
	}
	tc, err := resolveTarget(*targetFlag, flagSet(fs, "target"), pos[0])
	if err != nil {
		return err
	}
	wide := tc.wide()
	if flagSet(fs, "actor-identity") {
		if err := checkIdentityFlag(*identity, tc); err != nil {
			return err
		}
		wide = *identity == "wide"
	}
	if *out == "" {
		abs, err := filepath.Abs(pos[0])
		if err != nil {
			return err
		}
		*out = strings.TrimSuffix(filepath.Base(abs), sourceExt) + imageExt
	}
	return buildFor(pos[0], *out, path().path(), tc, wide)
}

// checkIdentityFlag checks -actor-identity: the target decides the
// identity, and -actor-identity compact on host is the explicit way to
// build for the host runtimes that run the compact identity (the v1 star,
// gogo-server --star, and libgogo; docs/plans/2026-12-01-toolchain-server.md).
// wide on a board contradicts the target and is an error; the target's own
// identity is accepted with a note.
func checkIdentityFlag(identity string, tc targetConf) error {
	if identity != "compact" && identity != "wide" {
		return usageError("build", "actor-identity must be compact or wide", buildUsage)
	}
	if identity == "compact" && tc.linuxBoard() {
		return fmt.Errorf("gogo build: -actor-identity compact contradicts target %s (from %s): a Raspberry Pi runs gogo-server, which runs the wide identity; drop -actor-identity", tc.name, tc.from)
	}
	if identity == "wide" && !tc.wide() {
		return fmt.Errorf("gogo build: -actor-identity wide contradicts target %s (from %s): a board runs the compact identity; drop -actor-identity, and build for target host (--target host) for a server", tc.name, tc.from)
	}
	if (identity == "wide") == tc.wide() {
		fmt.Fprintf(os.Stderr, "gogo build: -actor-identity %s is what target %s builds anyway; drop it\n", identity, tc.name)
	}
	return nil
}

// buildFor compiles src (a directory or a source file) with search path
// path for target tc, with the wide identity or not, to the image file
// out. Warnings go to standard error.
func buildFor(src, out string, path []string, tc targetConf, wide bool) error {
	img, err := compileFor(src, path, tc, wide)
	if err != nil {
		return err
	}
	return os.WriteFile(out, img, 0o644)
}

// compileFor is buildFor without the file.
func compileFor(src string, path []string, tc targetConf, wide bool) ([]byte, error) {
	prog, err := loadSource(src, path)
	if err != nil {
		return nil, err
	}
	if err := checkTarget(prog, tc, wide); err != nil {
		return nil, err
	}
	options := compiler.CompileOptions{WideIdentity: wide}
	img, err := compiler.CompileWithOptions(prog, options)
	if err != nil {
		return nil, err
	}
	_, warnings := compiler.RequiresWithOptions(prog, options)
	for _, w := range warnings {
		fmt.Fprintln(os.Stderr, "gogo: warning:", w)
	}
	return img, nil
}

// disCmd implements `gogo dis`.
func disCmd(args []string, out io.Writer) error {
	pos, err := parseFlags(newFlags("dis"), args, disUsage)
	if err != nil {
		return err
	}
	if len(pos) != 1 {
		return usageError("dis", "want one image file", disUsage)
	}
	img, err := os.ReadFile(pos[0])
	if err != nil {
		return err
	}
	text, err := compiler.Disassemble(img)
	if err != nil {
		return err
	}
	fmt.Fprint(out, text)
	return nil
}

// isSourceFile reports whether target is a gogo source file rather than an
// image: a file ending in .gg, or starting with #! (an executable script).
func isSourceFile(target string) bool {
	fi, err := os.Stat(target)
	if err != nil || fi.IsDir() {
		return false
	}
	if strings.HasSuffix(target, sourceExt) {
		return true
	}
	f, err := os.Open(target)
	if err != nil {
		return false
	}
	defer f.Close()
	head := make([]byte, 2)
	n, _ := f.Read(head)
	return string(head[:n]) == "#!"
}

// isImageFile reports whether target starts with the image magic.
func isImageFile(target string) bool {
	f, err := os.Open(target)
	if err != nil {
		return false
	}
	defer f.Close()
	head := make([]byte, 4)
	n, _ := io.ReadFull(f, head)
	return n == 4 && binary.LittleEndian.Uint32(head) == imageMagic
}

// statProgram is os.Stat of the program target of `gogo cmd`, with a
// plain error for a name that does not exist.
func statProgram(cmd, target string) (os.FileInfo, error) {
	fi, err := os.Stat(target)
	if os.IsNotExist(err) {
		return nil, fmt.Errorf("gogo %s: %s: no such file or directory (want a %s file, a directory of %s files or a %s image)", cmd, target, sourceExt, sourceExt, imageExt)
	}
	return fi, err
}

// loadSource loads the program at target, a directory (the build root) or
// one source file, with search path path, and prints the warnings about
// packages found in more than one place.
func loadSource(target string, path []string) (*compiler.Program, error) {
	cfg := compiler.Config{Path: path}
	var prog *compiler.Program
	var err error
	single := isSourceFile(target)
	if single {
		prog, err = cfg.LoadFile(target)
	} else {
		prog, err = cfg.Load(target)
	}
	if err != nil {
		return nil, explainLoadError(target, single, err)
	}
	for _, w := range prog.Warnings {
		fmt.Fprintln(os.Stderr, "gogo: warning:", w)
	}
	return prog, nil
}

// explainLoadError adds a note to the error of loading target when it
// comes from the difference between building one file and a directory:
// a single file is compiled alone, so a name declared in another .gg file
// next to it is undefined; a directory is one program, so two files with
// their own func main collide.
func explainLoadError(target string, single bool, err error) error {
	msg := err.Error()
	if single {
		if !strings.Contains(msg, ": undefined: ") {
			return err
		}
		dir := filepath.Dir(target)
		var others []string
		names, _ := filepath.Glob(filepath.Join(dir, "*"+sourceExt))
		for _, n := range names {
			if fi, e := os.Stat(n); e == nil && !fi.IsDir() && !sameFile(n, target) {
				others = append(others, filepath.Base(n))
			}
		}
		if len(others) == 0 {
			return err
		}
		if len(others) > 3 {
			others = append(others[:3], "...")
		}
		return fmt.Errorf("%w\ngogo: note: %s is compiled alone; the other %s files in %s (%s) are not part of it. To compile them together, give the directory instead: %s", err, target, sourceExt, dirName(dir), strings.Join(others, ", "), dirName(dir))
	}
	if strings.Contains(msg, "main redeclared") {
		return fmt.Errorf("%w\ngogo: note: all the %s files in %s are compiled together as one program, so only one may have func main. To run a single file, give the file instead: %s", err, sourceExt, dirName(target), filepath.Join(target, "<file>"+sourceExt))
	}
	return err
}

// dirName is dir as a user types it: "." for the current directory.
func dirName(dir string) string {
	if dir == "" {
		return "."
	}
	return dir
}

func sameFile(a, b string) bool {
	fa, err1 := os.Stat(a)
	fb, err2 := os.Stat(b)
	return err1 == nil && err2 == nil && os.SameFile(fa, fb)
}

// envCmd implements `gogo env`: the version, the package search path and
// the VM `gogo run` would use.
func envCmd(args []string, out io.Writer) error {
	fs := newFlags("env")
	getPath := addPathFlag(fs)
	targetFlag := fs.String("target", "", "")
	pos, err := parseFlags(fs, args, envUsage)
	if err != nil {
		return err
	}
	if len(pos) != 0 {
		return usageError("env", "no arguments expected", envUsage)
	}
	path := getPath()
	from := "$GOGOPATH"
	if _, set := os.LookupEnv("GOGOPATH"); !set {
		from = "$HOME/gogo, GOGOPATH is unset"
	}
	if path.set {
		from = "-path"
	}
	tc, err := resolveTarget(*targetFlag, flagSet(fs, "target"), "")
	if err != nil {
		return err
	}
	fmt.Fprintf(out, "version   %s (image format %d.%d)\n", version, compiler.ImageMajor, compiler.ImageMinor)
	fmt.Fprintf(out, "target    %s (%s)\n", tc.name, tc.from)
	if tc.port != "" {
		fmt.Fprintf(out, "port      %s (gogo.toml at %s)\n", tc.port, tc.toml)
	}
	fmt.Fprintf(out, "kind      %s\n", targetKind(tc.name))
	if tc.profile != "" {
		fmt.Fprintf(out, "profile   %s (gogo.toml at %s)\n", tc.profile, tc.toml)
	}
	if tc.server != "" {
		fmt.Fprintf(out, "server    %s (on the device; gogo.toml at %s)\n", tc.server, tc.toml)
	}
	if tc.board() {
		fmt.Fprintf(out, "run       build, flash and show the output of the %s connected\n", tc.name)
	} else if tc.linuxBoard() {
		fmt.Fprintf(out, "run       on the Raspberry Pi in gogo-server --board %s; -simulate: on this computer\n", tc.name)
	} else {
		fmt.Fprintf(out, "run       on this computer, in gogo-server\n")
	}
	dirs := path.path()
	fmt.Fprintf(out, "GOGOPATH  %s (%s)\n", strings.Join(dirs, string(os.PathListSeparator)), from)
	fmt.Fprintf(out, "search    1. the build root (imports starting with its directory's name)\n")
	for i, d := range dirs {
		fmt.Fprintf(out, "          %d. %s\n", i+2, d)
	}
	if vm, vmFrom, err := findServer(); err != nil {
		fmt.Fprintf(out, "runtime   not found: %v\n", err)
	} else {
		fmt.Fprintf(out, "runtime   %s (%s)\n", vm, vmFrom)
	}
	return nil
}
