package main

// The help of gogo: `gogo`, `gogo help` and `gogo -h` print the overview
// (overview), one line per command in groups; `gogo help <command>`,
// `gogo <command> -h` and `gogo <command> --help` print that command's
// help (helpText): its usage line, what it does, its flags with their
// defaults, and examples. A usage mistake prints the error, the usage line
// and a pointer to `gogo help <command>` (flags.go).
//
// The flags listed here must be the flags each command defines:
// TestHelpListsEveryFlag checks it.

import (
	"fmt"
	"os"
	"strings"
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
}

// flagHelp documents one flag: its names without the dash (an alias
// second: "n", "dry-run"), the name of its value ("" for a switch), and
// what it does, with its default.
type flagHelp struct {
	names []string
	arg   string
	text  string
}

// helpGroups orders the overview.
var helpGroups = []struct {
	title string
	cmds  []string
}{
	{"Develop on this computer", []string{"run", "build", "info", "dis", "env"}},
	{"Work with a board", []string{"setup", "flash", "push", "monitor", "config", "device", "firmware"}},
	{"Other", []string{"version", "help"}},
}

var (
	pathFlagHelp = flagHelp{[]string{"path"}, "dirs", "where to look for packages of your own, separated by " + listSepName + "\n(default $GOGOPATH, else $HOME/gogo)"}
	portFlagHelp = flagHelp{[]string{"port"}, "P", "the board's serial port (default: the only board\nconnected; on Windows always needed: -port COM5)"}
	esptoolHelp  = flagHelp{[]string{"esptool"}, "path", "the esptool to run (default: esptool or esptool.py\non PATH)"}
	noResetHelp  = flagHelp{[]string{"no-usb-reset"}, "", "do not reset the board's USB link when it stops\nanswering (also GOGO_NO_USB_RESET=1)"}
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
		summary: "build a program and run it on this computer",
		usage:   runUsage,
		text: `Builds a program and runs it on this computer, in the host VM (gogovm).
Given a .ggb image (from 'gogo build'), runs it as it is.

` + programHelp + `

Everything after the program is passed to it (sys.Args): gogo's own flags
must come before the program.

Exit status: the program's. 0 when main returned, 4 when it crashed, the
code main gave actor.Exit (100..255), 1 for a usage or build error, 2 for
a bad image, 3 for a missing driver; 128+N when killed by signal N.`,
		flags: []flagHelp{
			pathFlagHelp,
			{[]string{"fs-root"}, "DIR", "back /flash with DIR/flash and /sd with DIR/sd\n(default: no storage)"},
			{[]string{"key"}, "c=pin", "in a terminal, key c presses GPIO input pin (repeatable)"},
			{[]string{"actor-memory"}, "SIZE", "memory of each actor, e.g. 64K (default 1M)"},
			{[]string{"memory"}, "SIZE", "memory of all actors together (default: no limit)"},
			{[]string{"max-actors"}, "N", "actors alive at once (default 16384)"},
			{[]string{"max-ports"}, "N", "ports open at once (default 1024)"},
			{[]string{"max-links"}, "N", "node links of distributed actors (default 512)"},
			{[]string{"bytes-handles"}, "N[/M]", "off-heap Bytes in the VM, M per actor (default 4096/256)"},
		},
		examples: []string{
			"gogo run hello.gg\trun one file",
			"gogo run examples/snake\trun the program in a directory",
			"gogo run tool.gg -v in.txt\tpass -v and in.txt to the program",
			"gogo run -fs-root /tmp/fs app\tgive the program a /flash directory",
		},
	},
	{
		name:    "build",
		summary: "compile a program to an image file (.ggb)",
		usage:   buildUsage,
		text: `Compiles a program, the gogo libraries and your packages it imports into
one image file, which runs unchanged on this computer ('gogo run app.ggb')
and on a board ('gogo flash app.ggb'). Without -o the image is named after
the directory or file (app/ -> app.ggb, hello.gg -> hello.ggb), in the
current directory.

` + programHelp,
		flags: []flagHelp{
			{[]string{"o"}, "file.ggb", "where to write the image (default: <name>.ggb in the\ncurrent directory)"},
			pathFlagHelp,
			{[]string{"actor-identity"}, "compact|wide", "actor identity format: compact for boards, wide for\nservers (default compact)"},
		},
		examples: []string{
			"gogo build hello.gg\twrite hello.ggb",
			"gogo build -o app.ggb ./app\tcompile the directory app",
		},
	},
	{
		name:    "info",
		summary: "show what an image needs and contains",
		usage:   infoUsage,
		text: `Prints an image's format version, size, the drivers and mounts it
requires from a firmware, and its entry points. Given a directory or a
.gg file, builds it in memory first (nothing is written).`,
		flags: []flagHelp{pathFlagHelp},
		examples: []string{
			"gogo info app.ggb\tdescribe an image",
			"gogo info examples/netdemo\tbuild and describe a program",
		},
	},
	{
		name:     "dis",
		summary:  "print an image's bytecode",
		usage:    disUsage,
		text:     `Prints the bytecode of an image, function by function.`,
		examples: []string{"gogo dis hello.ggb"},
	},
	{
		name:    "env",
		summary: "show the version, package search path and VM in use",
		usage:   envUsage,
		text: `Prints gogo's version, the search path for packages of your own (from
-path, $GOGOPATH, or $HOME/gogo when GOGOPATH is unset) and the VM
(gogovm) that 'gogo run' uses, with where it was found.

Environment: GOGOPATH (package search path), GOGO_VM (the VM to use),
GOGO_CONFIG (the local configuration file, default ~/.gogo/config).`,
		flags:    []flagHelp{pathFlagHelp},
		examples: []string{"gogo env", "GOGOPATH=$HOME/gogo:$HOME/libs gogo env"},
	},
	{
		name:    "setup",
		summary: "take a new board to a running program (firmware, Wi-Fi, hello)",
		usage:   setupUsage,
		text: `Takes a board from new to running a program: finds esptool and the
board, identifies it, downloads (or builds) its firmware, flashes it
unless the board already runs it, sets up Wi-Fi, then flashes a hello
program and waits for it. It never erases the chip or the board's
settings, and it is safe to run again.`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"board"}, "sticks3|cardputer", "the board (default: detected, then confirmed)"},
			{[]string{"version"}, "vX.Y.Z", "the release to install (default: this gogo's, else\nthe latest)"},
			{[]string{"release-url"}, "URL|DIR", "take the release files from URL or DIR\n(also $GOGO_RELEASE_URL)"},
			esptoolHelp,
			{[]string{"offline"}, "", "build the firmware locally instead of downloading it"},
			{[]string{"skip-wifi"}, "", "leave the board's Wi-Fi settings as they are"},
			{[]string{"new-layout"}, "", "flash although the board's partition layout differs"},
			{[]string{"reflash"}, "", "flash the firmware even if the board already runs it"},
			{[]string{"yes"}, "", "take the default answer to every question\n(skips Wi-Fi)"},
			{[]string{"dry-run"}, "", "only read and print what would be written"},
			noResetHelp,
		},
		examples: []string{
			"gogo setup\tset up the one board connected",
			"gogo setup -board sticks3 -skip-wifi",
			"gogo setup -dry-run\tshow what would happen",
		},
	},
	{
		name:    "flash",
		summary: "write a program to the board",
		usage:   flashUsage,
		text: `Writes an image to the board's program partition; the board runs it at
boot. Given a directory or a .gg file, builds it first (as 'gogo run'
does). The board must already have gogo's firmware ('gogo setup').

` + programHelp,
		flags: []flagHelp{portFlagHelp, esptoolHelp, pathFlagHelp, noResetHelp},
		examples: []string{
			"gogo flash hello.gg\tbuild and flash one file",
			"gogo flash -port /dev/cu.usbmodem101 app.ggb",
		},
	},
	{
		name:    "push",
		summary: "copy an image (a module) to the board's /flash",
		usage:   pushUsage,
		text: `Copies an image to the board's /flash over the serial console while the
board runs: to /flash/<file name>, or to the path given. The target is
replaced only once the whole file arrived intact.`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"timeout"}, "seconds", "how long to wait for each answer of the board\n(default 5)"},
			noResetHelp,
		},
		examples: []string{
			"gogo push mod.ggb\tcopy to /flash/mod.ggb",
			"gogo push mod.ggb /flash/mods/m.ggb",
		},
	},
	{
		name:    "monitor",
		summary: "show the board's console output",
		usage:   monitorUsage,
		text: `Copies the board's console to standard output for a while (10 seconds
by default). It is not interactive.`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"timeout"}, "seconds", "stop after this long (default 10)"},
			{[]string{"until"}, "text", "stop after the first line containing text"},
			{[]string{"reset"}, "", "reset the board first, to capture from boot"},
			noResetHelp,
		},
		examples: []string{
			"gogo monitor -reset -timeout 30",
			`gogo monitor -until "gogo: vm exited"`,
		},
	},
	{
		name:    "config",
		summary: "edit the configuration store (Wi-Fi, ...) on the board or locally",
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
  keys                  list the keys gogo itself uses
  scan, stats           old names of 'gogo device scan' and 'gogo device stats'`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"local"}, "", "use the local file instead of a board"},
			{[]string{"n", "dry-run"}, "", "import only: check and print, write nothing"},
			noResetHelp,
		},
		examples: []string{
			"gogo config set wifi.ssid MyNet",
			"gogo config set wifi.password -\tread the password from standard input",
			"gogo config -local list",
		},
	},
	{
		name:    "device",
		summary: "show, scan or format the board",
		usage:   deviceUsage,
		text: `Operations on the board itself:
  info           the firmware the board runs, its limits and drivers
  scan           the Wi-Fi networks the board sees
  stats          network counters, free memory, VM table use
  format-flash   erase every file on /flash (asks first)
  usb-reset      reset a USB link that went silent`,
		flags: []flagHelp{
			portFlagHelp,
			{[]string{"yes"}, "", "format-flash without asking"},
			noResetHelp,
		},
		examples: []string{"gogo device info", "gogo device -port /dev/ttyACM0 scan"},
	},
	{
		name:    "firmware",
		summary: "choose the firmware features a set of programs needs",
		usage:   firmwareUsage,
		text: `Reads what the given images and modules require and writes the firmware
build configuration (sdkconfig.gogo) with only the features they need,
then prints the idf.py command that builds it (-build runs it). It never
flashes. Needs ESP-IDF to build.`,
		flags: []flagHelp{
			{[]string{"board"}, "sticks3|cardputer", "the board to build for"},
			{[]string{"port"}, "P", "instead of -board, ask the board on this port"},
			esptoolHelp,
			noResetHelp,
			{[]string{"o"}, "dir", "the build directory (default build-fw-<board>)"},
			{[]string{"build"}, "", "run the build command"},
			{[]string{"with"}, "list", "add features, e.g. -with net,tls"},
			{[]string{"without"}, "list", "remove features"},
			{[]string{"component"}, "dir", "build in a driver component of your own\n(repeatable)"},
		},
		examples: []string{"gogo firmware -board sticks3 app.ggb", "gogo firmware -board cardputer -build -with net app.ggb"},
	},
	{
		name:     "version",
		summary:  "print gogo's version",
		usage:    versionUsage,
		text:     `Prints the version of gogo and the image format it writes.`,
		examples: []string{"gogo version"},
	},
	{
		name:    "help",
		summary: "show help for a command",
		usage:   "usage: gogo help [command]",
		text: `Prints the list of commands, or the help of one command (as
'gogo <command> -h' does).`,
		examples: []string{"gogo help run"},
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

Flags are written -name or --name. Run 'gogo help <command>' for a
command's flags and examples.
`)
	return strings.TrimSuffix(b.String(), "\n")
}

// helpText is what `gogo help <name>` and `gogo <name> -h` print.
func helpText(c cmdHelp) string {
	var b strings.Builder
	b.WriteString(c.usage)
	b.WriteString("\n\n")
	b.WriteString(c.text)
	b.WriteString("\n")
	if len(c.flags) > 0 {
		b.WriteString("\nFlags:\n")
		for _, f := range c.flags {
			left := "  -" + strings.Join(f.names, ", -")
			if f.arg != "" {
				left += " " + f.arg
			}
			lines := strings.Split(f.text, "\n")
			const col = 24
			if len(left) < col {
				fmt.Fprintf(&b, "%-*s%s\n", col, left, lines[0])
			} else {
				fmt.Fprintf(&b, "%s\n%*s%s\n", left, col, "", lines[0])
			}
			for _, l := range lines[1:] {
				fmt.Fprintf(&b, "%*s%s\n", col, "", l)
			}
		}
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
	return strings.TrimSuffix(b.String(), "\n")
}

// helpCmd implements `gogo help [command]`.
func helpCmd(args []string) error {
	switch len(args) {
	case 0:
		return helpError{usage: overview()}
	case 1:
		if c, ok := lookupHelp(args[0]); ok {
			return helpError{usage: helpText(c)}
		}
		return fmt.Errorf("gogo help: unknown command %q\nRun 'gogo help' for the list of commands.", args[0])
	}
	return fmt.Errorf("gogo help: want one command\nusage: gogo help [command]")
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
