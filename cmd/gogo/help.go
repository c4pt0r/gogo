package main

// The help of gogo: `gogo`, `gogo help` and `gogo -h` print the overview
// (overview), one line per command in groups; `gogo help <command>`,
// `gogo <command> -h` and `gogo <command> --help` print that command's
// help (helpText): its usage line, what it does, its everyday flags with
// their defaults, examples, and an Advanced section. A usage mistake
// prints the error, the usage line and a pointer to `gogo help <command>`
// (flags.go).
//
// Every flag, subcommand and environment variable is in one of three
// tiers (design 2026-12-01 §5.1): everyday (in the help's body), advanced
// (in its Advanced section and the book's reference chapter) and
// maintainer/test (hidden: only `gogo help -all <command>` or
// `gogo <command> --help-all` shows them; they keep working).
//
// The flags listed here must be the flags each command defines:
// TestHelpListsEveryFlag checks it, and that each appears only where its
// tier says.

import (
	"fmt"
	"os"
	"strings"
)

// tier is where a flag or an operation is shown.
type tier int

const (
	everyday tier = iota // the help's body
	advanced             // the help's Advanced section
	hidden               // only with --help-all
)

// cmdHelp is the help of one command.
type cmdHelp struct {
	name    string
	summary string // one line for the overview
	usage   string // the usage line(s), as printed with errors
	text    string // what it does, in plain words
	flags   []flagHelp
	// examples: a command line, a tab, what it does.
	examples []string
	// advText and hiddenText describe the advanced and the hidden
	// operations (subcommands, environment variables), shown with the
	// flags of their tier.
	advText, hiddenText string
}

// flagHelp documents one flag: its names without the dash (an alias
// second: "n", "dry-run"), the name of its value ("" for a switch), what
// it does, with its default, and its tier.
type flagHelp struct {
	names []string
	arg   string
	text  string
	tier  tier
}

// helpGroups orders the overview.
var helpGroups = []struct {
	title string
	cmds  []string
}{
	{"Develop", []string{"run", "build", "info", "env"}},
	{"Boards", []string{"setup", "flash", "push", "monitor", "config", "device", "firmware"}},
	{"Other", []string{"version", "help", "dis"}},
}

var (
	targetFlagHelp = flagHelp{[]string{"target"}, "T", "host, sticks3, cardputer, rpi or rpi-<hat> (default:\ngogo.toml's target, else host; see 'gogo help target')", everyday}
	pathFlagHelp   = flagHelp{[]string{"path"}, "dirs", "where to look for packages of your own, separated by " + listSepName + "\n(default $GOGOPATH, else $HOME/gogo)", advanced}
	portFlagHelp   = flagHelp{[]string{"port"}, "P", "the board's serial port (default: the only board\nconnected; on Windows always needed: -port COM5)", everyday}
	esptoolHelp    = flagHelp{[]string{"esptool"}, "path", "the esptool to run (default: esptool or esptool.py\non PATH)", advanced}
	noResetHelp    = flagHelp{[]string{"no-usb-reset"}, "", "do not reset the board's USB link when it stops\nanswering (also GOGO_NO_USB_RESET=1)", hidden}
)

// programHelp says what a program argument may be, for run, build, info
// and flash.
const programHelp = `A program is one of:
  file.gg    a single source file, compiled alone. It must be package
             main with a func main. Other .gg files next to it are NOT
             compiled in: to use them, give the directory instead.
             (A file starting with #! counts too, whatever its name.)
  dir        a directory: all of its .gg files are compiled together as
             one package main, so exactly one of them has func main.

Imports: gogo's libraries start with "gogo/" ("gogo/fmt", "gogo/actor",
...); Go's standard library is not available, so write "gogo/fmt", not
"fmt". Any other import is a package of your own: a subdirectory of the
program's directory, imported with that directory's name first
("app/util" for app/util/, when building app/ or app/main.gg), or a
directory on the search path ($GOGOPATH, see 'gogo help env').`

var commands = []cmdHelp{
	{
		name:    "run",
		summary: "Build and run the program on its target (see 'gogo help target')",
		usage:   runUsage,
		text: `Builds a program for its target and runs it there (see 'gogo help target'):
on host (the default), runs it on this computer, in the host runtime
(gogo-server, as a server runs it); on an ESP32 board (sticks3,
cardputer), installs it on the board connected and shows the board's
output until the program ends or you press Ctrl-C; on a Raspberry Pi
(rpi, rpi-<hat>), copies it to the Pi over ssh (port = "ssh://HOST")
and runs it there in gogo-server in the foreground, or with -simulate
runs it here with the Pi's hardware simulated. Given a .ggb image (from
'gogo build'), runs it as it is.

` + programHelp + `

Everything after the program is passed to it (sys.Args; on host only):
gogo's own flags must come before the program.

Exit status: the program's. 0 when main returned, 4 when it crashed, the
code main gave actor.Exit (100..255), 1 for a usage or build error, 2 for
a bad image, 3 for a missing driver; 128+N when killed by signal N.`,
		flags: []flagHelp{
			targetFlagHelp,
			{[]string{"fs-root"}, "DIR", "host: back /flash with DIR/flash and /sd with DIR/sd\n(default: no storage)", everyday},
			{[]string{"port"}, "P", "board: its serial port (default: gogo.toml's port,\nelse the only board connected); a Raspberry Pi: ssh://HOST", everyday},
			pathFlagHelp,
			esptoolHelp,
			{[]string{"timeout"}, "seconds", "board: stop showing its output after this long\n(default: when the program ends)", advanced},
			noResetHelp,
			{[]string{"key"}, "c=pin", "in a terminal, key c presses GPIO input pin (repeatable)", advanced},
			{[]string{"simulate"}, "", "Raspberry Pi target: run on this computer, the Pi's\nhardware simulated (gogo-server --board T --simulate)", everyday},
			{[]string{"screen"}, "MODE", "with -simulate: the screen as ansi, text or none", advanced},
			{[]string{"actor-memory"}, "SIZE", "host: memory of each actor, e.g. 64K (default 1M;\nthe VM limits can also go in gogo.toml's [vm])", advanced},
			{[]string{"memory"}, "SIZE", "memory of all actors together (default: no limit)", advanced},
			{[]string{"max-actors"}, "N", "actors alive at once (default 16384)", advanced},
			{[]string{"max-ports"}, "N", "ports open at once (default 1024)", advanced},
			{[]string{"max-links"}, "N", "node links of distributed actors (default 512)", advanced},
			{[]string{"bytes-handles"}, "N[/M]", "off-heap Bytes in the VM, M per actor (default 4096/256)", advanced},
		},
		examples: []string{
			"gogo run hello.gg\trun one file",
			"gogo run ./app\trun the program in a directory",
			"gogo run tool.gg -v in.txt\tpass -v and in.txt to the program",
			"gogo run -fs-root /tmp/fs app\tgive the program a /flash directory",
			"gogo run --target sticks3 app\tinstall on the StickS3 and show its output",
			"gogo run --target rpi-whisplay -simulate app\ta Pi program, here",
			"gogo run -port ssh://pi app\ta Pi program, on the Pi (target rpi-* in gogo.toml)",
		},
	},
	{
		name:    "build",
		summary: "Build a .ggb for the target",
		usage:   buildUsage,
		text: `Compiles a program, the gogo libraries and your packages it imports into
one image file (.ggb) for the target (see 'gogo help target'): for host,
an image for the host runtime ('gogo run', gogo-server); for a board, one that
'gogo flash' installs and gogo-sim runs. Without -o the image is named
after the directory or file (app/ -> app.ggb, hello.gg -> hello.ggb), in
the current directory.

` + programHelp,
		flags: []flagHelp{
			{[]string{"o"}, "file.ggb", "where to write the image (default: <name>.ggb in the\ncurrent directory)", everyday},
			targetFlagHelp,
			pathFlagHelp,
			{[]string{"actor-identity"}, "compact", "host: build the compact identity, for the v1 star\n(gogo-server --star) and libgogo (default: the\ntarget's: wide on host, compact on a board)", advanced},
		},
		examples: []string{
			"gogo build hello.gg\twrite hello.ggb",
			"gogo build -o app.ggb ./app\tcompile the directory app",
			"gogo build --target sticks3 app\tcompile app for the StickS3",
		},
	},
	{
		name:    "info",
		summary: "Show what a .ggb contains and requires",
		usage:   infoUsage,
		text: `Prints an image's format version, size, the drivers and mounts it
requires from a firmware, and its entry points. Given a directory or a
.gg file, builds it in memory for the target first (nothing is written).`,
		flags: []flagHelp{targetFlagHelp, pathFlagHelp},
		examples: []string{
			"gogo info app.ggb\tdescribe an image",
			"gogo info examples/netdemo\tbuild and describe a program",
		},
	},
	{
		name:     "dis",
		summary:  "Disassemble a .ggb (to debug the compiler's output)",
		usage:    disUsage,
		text:     `Prints the bytecode of an image, function by function.`,
		examples: []string{"gogo dis hello.ggb"},
	},
	{
		name:    "env",
		summary: "Show the target, package search path, runtime and version",
		usage:   envUsage,
		text: `Prints gogo's version, the target in this directory and where it came
from (--target, a gogo.toml, or the default), what 'gogo run' does for
it, the search path for packages of your own (from -path, $GOGOPATH, or
$HOME/gogo when GOGOPATH is unset) and the runtime (gogo-server) that
'gogo run' uses on host, with where it was found.

Environment: GOGOPATH (package search path), GOGO_CONFIG (the local
configuration file, default ~/.gogo/config).`,
		flags:      []flagHelp{targetFlagHelp, pathFlagHelp},
		examples:   []string{"gogo env", "gogo env --target sticks3", "GOGOPATH=$HOME/gogo:$HOME/libs gogo env"},
		hiddenText: "Environment: GOGO_SERVER (the runtime 'gogo run' starts on host).",
	},
	{
		name:    "setup",
		summary: "Get a new board running: firmware, Wi-Fi, your program",
		usage:   setupUsage,
		text: `Takes a board from new to running a program: finds esptool and the
board, identifies it, downloads its firmware, flashes it unless the
board already runs it, sets up Wi-Fi, then flashes a hello program and
waits for it. It never erases the chip or the board's settings, and it
is safe to run again.`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"board"}, "sticks3|cardputer", "the board (default: detected, then confirmed)", everyday},
			{[]string{"version"}, "vX.Y.Z", "the release to install (default: this gogo's, else\nthe latest)", everyday},
			{[]string{"skip-wifi"}, "", "leave the board's Wi-Fi settings as they are", everyday},
			{[]string{"yes"}, "", "take the default answer to every question\n(skips Wi-Fi)", everyday},
			esptoolHelp,
			{[]string{"release-url"}, "URL|DIR", "take the release files from URL or DIR\n(also $GOGO_RELEASE_URL)", hidden},
			{[]string{"offline"}, "", "build the firmware locally instead of downloading it", hidden},
			{[]string{"new-layout"}, "", "flash although the board's partition layout differs", hidden},
			{[]string{"reflash"}, "", "flash the firmware even if the board already runs it", hidden},
			{[]string{"dry-run"}, "", "only read and print what would be written", hidden},
			noResetHelp,
		},
		examples: []string{
			"gogo setup\tset up the one board connected",
			"gogo setup -board sticks3 -skip-wifi",
		},
	},
	{
		name:    "flash",
		summary: "Install a program on the board (part of what 'gogo run' does)",
		usage:   flashUsage,
		text: `Writes an image to the board's program partition; the board runs it at
boot. Given a directory or a .gg file, builds it first for the target,
which must be a board (see 'gogo help target'). 'gogo run' on a board
target does this, then shows the board's output. The board must
already have gogo's firmware ('gogo setup').

` + programHelp,
		flags: []flagHelp{portFlagHelp, targetFlagHelp, esptoolHelp, pathFlagHelp, noResetHelp},
		examples: []string{
			"gogo flash --target sticks3 hello.gg\tbuild for the StickS3 and flash",
			"gogo flash -port /dev/cu.usbmodem101 app.ggb",
		},
	},
	{
		name:    "push",
		summary: "Replace a program file on the board without reflashing (hot load)",
		usage:   pushUsage,
		text: `Copies an image to the board's /flash over the serial console while the
board runs: to /flash/<file name>, or to the path given. The target is
replaced only once the whole file arrived intact.`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"timeout"}, "seconds", "how long to wait for each answer of the board\n(default 5)", advanced},
			noResetHelp,
		},
		examples: []string{
			"gogo push mod.ggb\tcopy to /flash/mod.ggb",
			"gogo push mod.ggb /flash/mods/m.ggb",
		},
	},
	{
		name:    "monitor",
		summary: "Show the board's serial output",
		usage:   monitorUsage,
		text: `Copies the board's console to standard output for a while (10 seconds
by default). It is not interactive.`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"timeout"}, "seconds", "stop after this long (default 10)", everyday},
			{[]string{"reset"}, "", "reset the board first, to capture from boot", advanced},
			{[]string{"until"}, "text", "stop after the first line containing text", hidden},
			{[]string{"t"}, "seconds", "old name of -timeout", hidden},
			noResetHelp,
		},
		examples: []string{
			"gogo monitor -timeout 30",
		},
	},
	{
		name:    "config",
		summary: "Read and change the board's settings",
		usage:   configUsage,
		text: `Edits the configuration store that programs read with sys.Config: on the
board (the one connected, or -port), or with -local in the file that
'gogo run' uses ($GOGO_CONFIG, default ~/.gogo/config). Operations:
  set <key> <value|->   set a key (- reads the value from standard input)
  get <key>             print a key's value
  list                  print every key
  rm <key>              remove a key
  import <file|->       set every key=value line of a file
  export                print the store in the form import reads
  keys                  list the keys gogo itself uses`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"local"}, "", "use the local file instead of a board", everyday},
			{[]string{"n", "dry-run"}, "", "import only: check and print, write nothing", everyday},
			noResetHelp,
		},
		examples: []string{
			"gogo config set wifi.ssid MyNet",
			"gogo config set wifi.password -\tread the password from standard input",
			"gogo config -local list",
		},
		hiddenText: "  scan, stats           old names of 'gogo device scan' and 'gogo device stats'",
	},
	{
		name:    "device",
		summary: "Board status and maintenance (info, scan, stats, format-flash)",
		usage:   deviceUsage,
		text: `Operations on the board itself:
  info           the firmware the board runs, its limits and drivers
  format-flash   erase every file on /flash (asks first)`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"yes"}, "", "format-flash without asking", everyday},
			noResetHelp,
		},
		examples: []string{"gogo device info", "gogo device -port /dev/ttyACM0 info"},
		advText: `  scan           the Wi-Fi networks the board sees
  stats          network counters, free memory, VM table use`,
		hiddenText: "  usb-reset      reset a USB link that went silent",
	},
	{
		name:    "firmware",
		summary: "Build a custom firmware (advanced)",
		usage:   firmwareUsage,
		text: `Reads what the given images and modules require and writes the firmware
build configuration (sdkconfig.gogo) with only the features they need,
then prints the idf.py command that builds it (-build runs it). It never
flashes. Needs ESP-IDF to build.`,
		flags: []flagHelp{
			{[]string{"board"}, "sticks3|cardputer", "the board to build for", everyday},
			{[]string{"port"}, "P", "instead of -board, ask the board on this port", everyday},
			{[]string{"o"}, "dir", "the build directory (default build-fw-<board>)", everyday},
			{[]string{"build"}, "", "run the build command", everyday},
			{[]string{"with"}, "list", "add features, e.g. -with net,tls", everyday},
			{[]string{"without"}, "list", "remove features", everyday},
			{[]string{"component"}, "dir", "build in a driver component of your own\n(repeatable)", everyday},
			esptoolHelp,
			noResetHelp,
		},
		examples: []string{"gogo firmware -board sticks3 app.ggb", "gogo firmware -board cardputer -build -with net app.ggb"},
	},
	{
		name:     "version",
		summary:  "Print the version",
		usage:    versionUsage,
		text:     `Prints the version of gogo and the image format it writes.`,
		examples: []string{"gogo version"},
	},
	{
		name:    "help",
		summary: "Show help for a command or topic (gogo help target)",
		usage:   "usage: gogo help [-all] [command | target]",
		text: `Prints the list of commands, the help of one command (as
'gogo <command> -h' does), or of a topic: target. With -all (or
'gogo <command> --help-all'), also the maintainer and test flags, which
the usual help leaves out.`,
		examples: []string{"gogo help run", "gogo help target"},
	},
}

const versionUsage = "usage: gogo version"

// listSepName names the separator of a list of directories (-path,
// GOGOPATH) on this system.
var listSepName = fmt.Sprintf("'%c'", os.PathListSeparator)

// looksLikeProgram reports whether name, given as a command, is a
// program: a source file, an image or a directory.
func looksLikeProgram(name string) bool {
	if strings.HasSuffix(name, sourceExt) || strings.HasSuffix(name, imageExt) {
		return true
	}
	fi, err := os.Stat(name)
	return err == nil && fi.IsDir()
}

// lookupHelp returns the help of command name.
func lookupHelp(name string) (cmdHelp, bool) {
	for _, c := range commands {
		if c.name == name {
			return c, true
		}
	}
	return cmdHelp{}, false
}

// overview is what `gogo` and `gogo help` print.
func overview() string {
	var b strings.Builder
	b.WriteString("gogo builds and runs gogo programs (Go syntax, .gg files) and puts them on a board.\n\n")
	b.WriteString("usage: gogo <command> [flags] [arguments]\n")
	for _, g := range helpGroups {
		fmt.Fprintf(&b, "\n%s:\n", g.title)
		for _, name := range g.cmds {
			c, _ := lookupHelp(name)
			fmt.Fprintf(&b, "  %-9s %s\n", c.name, c.summary)
		}
	}
	b.WriteString(`
A program is a single .gg file or a directory of .gg files:
  gogo run hello.gg        run one file
  gogo run ./app           run all the .gg files in app/ as one program

A program runs on its target: this computer (host, the default) or a
board, set in a gogo.toml file or with --target ('gogo help target').

Flags are written -name or --name.
Run 'gogo help <command>' for details.
`)
	return strings.TrimSuffix(b.String(), "\n")
}

// writeFlags prints the flags of tier t.
func writeFlags(b *strings.Builder, flags []flagHelp, t tier) {
	for _, f := range flags {
		if f.tier != t {
			continue
		}
		left := "  -" + strings.Join(f.names, ", -")
		if f.arg != "" {
			left += " " + f.arg
		}
		lines := strings.Split(f.text, "\n")
		const col = 24
		if len(left) < col {
			fmt.Fprintf(b, "%-*s%s\n", col, left, lines[0])
		} else {
			fmt.Fprintf(b, "%s\n%*s%s\n", left, col, "", lines[0])
		}
		for _, l := range lines[1:] {
			fmt.Fprintf(b, "%*s%s\n", col, "", l)
		}
	}
}

func hasTier(flags []flagHelp, t tier) bool {
	for _, f := range flags {
		if f.tier == t {
			return true
		}
	}
	return false
}

// helpText is what `gogo help <name>` and `gogo <name> -h` print: the
// everyday flags, examples, then the advanced ones; all adds the hidden
// ones (--help-all).
func helpText(c cmdHelp) string { return helpTextTiers(c, false) }

func helpTextTiers(c cmdHelp, all bool) string {
	var b strings.Builder
	b.WriteString(c.usage)
	b.WriteString("\n\n")
	b.WriteString(c.text)
	b.WriteString("\n")
	if hasTier(c.flags, everyday) {
		b.WriteString("\nFlags:\n")
		writeFlags(&b, c.flags, everyday)
	}
	if len(c.examples) > 0 {
		b.WriteString("\nExamples:\n")
		for _, e := range c.examples {
			cmd, what, ok := strings.Cut(e, "\t")
			if ok {
				fmt.Fprintf(&b, "  %-36s # %s\n", cmd, what)
			} else {
				fmt.Fprintf(&b, "  %s\n", cmd)
			}
		}
	}
	if hasTier(c.flags, advanced) || c.advText != "" {
		b.WriteString("\nAdvanced:\n")
		if c.advText != "" {
			b.WriteString(c.advText + "\n")
		}
		writeFlags(&b, c.flags, advanced)
	}
	if all && (hasTier(c.flags, hidden) || c.hiddenText != "") {
		b.WriteString("\nMaintainer and test (not in the usual help):\n")
		if c.hiddenText != "" {
			b.WriteString(c.hiddenText + "\n")
		}
		writeFlags(&b, c.flags, hidden)
	}
	return strings.TrimSuffix(b.String(), "\n")
}

// helpCmd implements `gogo help [-all] [command]`.
func helpCmd(args []string) error {
	all := false
	if len(args) > 0 && (args[0] == "-all" || args[0] == "--all") {
		all, args = true, args[1:]
	}
	switch len(args) {
	case 0:
		return helpError{usage: overview()}
	case 1:
		if args[0] == "target" || args[0] == "targets" {
			return helpError{usage: targetHelp}
		}
		if c, ok := lookupHelp(args[0]); ok {
			return helpError{usage: helpTextTiers(c, all)}
		}
		msg := fmt.Sprintf("gogo help: unknown command %q", args[0])
		if near := nearCommand(args[0]); near != "" {
			msg += fmt.Sprintf(" (did you mean %q?)", near)
		}
		return fmt.Errorf("%s\nRun 'gogo help' for the list of commands.", msg)
	}
	return fmt.Errorf("gogo help: want one command\nusage: gogo help [-all] [command]")
}

// unknownCommand is the error for `gogo <name>` with no such command:
// a close command name, or `gogo run` for a program, as a hint.
func unknownCommand(name string) error {
	msg := fmt.Sprintf("gogo: unknown command %q", name)
	if looksLikeProgram(name) {
		msg += fmt.Sprintf("\nTo run a program: gogo run %s", name)
	} else if near := nearCommand(name); near != "" {
		msg += fmt.Sprintf(" (did you mean %q?)", near)
	}
	return fmt.Errorf("%s\nRun 'gogo help' for the list of commands.", msg)
}

// nearCommand returns the command at most two edits from name, if any.
func nearCommand(name string) string {
	best, bestD := "", 3
	for _, c := range commands {
		if d := editDistance(name, c.name); d < bestD {
			best, bestD = c.name, d
		}
	}
	return best
}

func editDistance(a, b string) int {
	prev := make([]int, len(b)+1)
	for j := range prev {
		prev[j] = j
	}
	for i := 1; i <= len(a); i++ {
		cur := make([]int, len(b)+1)
		cur[0] = i
		for j := 1; j <= len(b); j++ {
			cost := 1
			if a[i-1] == b[j-1] {
				cost = 0
			}
			cur[j] = min(prev[j]+1, cur[j-1]+1, prev[j-1]+cost)
		}
		prev = cur
	}
	return prev[len(b)]
}
