# 12. Toolchain Reference

Everything is done with one command, `gogo`: prebuilt in each release
(`gogo-<os>-<arch>`, chapter 2), or built with `go build -o build/gogo
./cmd/gogo`. `gogo run` also needs the host runtime, `gogo-server`
(released as `gogo-server-<os>-<arch>` for macOS and Linux, or built with
`make server`), and the board simulator `gogo-sim` runs board programs
on this computer (`gogo-sim-<os>-<arch>`, or `make vm`). It runs on macOS and Linux; on Windows, `setup` flashes the
firmware and programs, but the serial console commands (`monitor`,
`config` on a board, and the Wi-Fi and first-program steps of `setup`)
are not supported.

The commands come in three groups, as `gogo` lists them:

```text
Develop
  gogo run [-target T] [-fs-root DIR] [-port P] <dir|file.gg|file.ggb> [args...]
  gogo build [-target T] [-o out.ggb] <dir|file.gg>
  gogo info [-target T] <file.ggb|dir|file.gg>
  gogo env [-target T]

Boards
  gogo setup [-port P] [-board sticks3|cardputer] [-version vX.Y.Z] [-skip-wifi] [-yes]
  gogo flash [-port P] [-target T] <app.ggb|dir|file.gg>
  gogo push [-port P] <file.ggb> [/flash/path]
  gogo monitor [-port P] [-timeout seconds]
  gogo config [-port P | -local] set <key> <value|-> | get <key> | list | rm <key> | import [-n] <file|-> | export | keys
  gogo device [-port P] [-yes] info | format-flash
  gogo firmware (-board sticks3|cardputer | -port P) [-o dir] [-build] [-with list] [-without list] [-component dir]... files...

Other
  gogo version
  gogo help [command | target]
  gogo dis <file.ggb>
```

Every flag and operation is in one of three tiers. The ones above are
the everyday ones. The advanced ones (`-path dirs`, `-esptool path`,
`gogo run`'s VM limits and `-key`, `gogo monitor -reset`, `gogo device
scan` and `stats`, ...) are in an Advanced section at the end of each
command's help, and in the command's section below. The maintainer and
test ones (`-no-usb-reset`, `gogo setup`'s release-testing flags, `gogo
monitor -until`, ...) are left out of the help and this book; `gogo help
-all <command>` (or `gogo <command> --help-all`) lists them, and they
work as they always did.

**Flags** work the same in every command:

- A flag is spelt with one dash or two (`-port P`, `--port P`), and its
  value follows as the next argument or after `=` (`-o=app.ggb`).
- Flags may come before or after the other arguments: `gogo build app -o
  app.ggb` and `gogo build -o app.ggb app` are the same. `--` ends the
  flags, so an argument after it that starts with `-` is not one; a lone
  `-` is an ordinary argument. `gogo run` is the exception, as `go run`
  is: its flags come before the program, and what follows the program
  belongs to the program (refused for now).
- The names are the same everywhere: `-target` (who the program is
  for, below), `-port` (the board's serial port), `-board`, `-o` (where
  the output goes), `-timeout` (seconds), `-esptool`, `-path`, `-yes`.
- `gogo help <command>`, `gogo <command> -h` (or `-help`, `--help`)
  print the command's help on standard output and exit 0: its usage
  line, what it does, its flags with their defaults, examples, and an
  Advanced section. `gogo help target` explains targets.
  `gogo`, `gogo help` and `gogo -h` print the list of commands, grouped
  (`gogo` alone exits 1, the others 0). A mistake (an unknown flag, a
  missing value or argument) prints what is wrong, the usage line and
  `Run 'gogo help <command>' for details.`, and exits 1. An unknown
  command says so, suggests a command with a similar name, or `gogo run`
  for a `.gg` or `.ggb` file or a directory (`gogo hello.gg`), and
  exits 1.

**A board that stops answering over USB.** The boards' USB serial link
sometimes goes silent while the program keeps running
([`docs/known-issues.md`](../known-issues.md), "ESP32-S3 boards"). The commands that
talk to a board (`flash`, `push`, `monitor`, `config` on a board,
`device`, `setup`, and `firmware -port`) then recover it themselves on
macOS and Linux. When the board does not answer, or esptool fails (for
`gogo monitor`: when nothing at all arrived), they ask the board's USB
device for its string descriptor 0.
Only when that request times out or comes back empty, the signature of
the silent link, do they bus-reset the device once (the chip keeps
running), wait for the port to come back, retry once, and print

```text
gogo: the board's USB link was silent; reset it (USB bus reset)
```

A device that answers the request (a board without gogo firmware, one
restarting, a quiet program) is never reset, and the original error is
reported as it is. If the retry fails too, the error says so and to
replug the board. esptool keeps the terminal as before (its progress bar
redraws in place). A retried flash is the same command again, which
rewrites every region from its start, so nothing is left half-written
by the first try; if the retry fails too, the firmware refuses the
half-written program as after any failed flash. Only an
Espressif USB device (vendor id 0x303a) is reset, never while another
of your programs has the port open (gogo cannot see programs of root or
other users; if it cannot tell, it does not reset). `GOGO_NO_USB_RESET=1`
in the environment turns this off.
On Linux the reset needs a udev rule (`gogo` prints it; known issues has
it too); on Windows gogo cannot reset a USB device, so replug the board.
Where no reset can happen (turned off, or Windows), an esptool failure
is reported alone, and a board that did not answer gets a line on what
to do about a silent link.

## Targets

A program is built for a **target**, who it runs on:

| Target | What it is | Identity | `gogo run` |
|---|---|---|---|
| `host` (the default) | this computer, and a server | wide | runs the program on this computer |
| `sticks3` | the M5StickS3 board | compact | builds, installs on the board connected (`gogo flash`), shows its output |
| `cardputer` | the M5Cardputer board | compact | the same |
| `rpi` | a Raspberry Pi, the bare 40-pin header | wide | `-simulate`: runs the program on this computer with the Pi simulated |
| `rpi-whisplay` | a Raspberry Pi with a PiSugar Whisplay HAT (240x280 screen, one button, RGB LED) | wide | the same |
| `rpi-whisplay-joy` | the Whisplay Joy variant (the Whisplay plus a five-way switch) | wide | the same |

Each target has a **kind**: `host`; `esp32` (`sticks3`, `cardputer`: a
board that runs gogo's firmware, flashed over USB); or `linux-board`
(`rpi`, `rpi-<hat>`: a Raspberry Pi whose runtime is `gogo-server
--board <target>`, with the HAT's board profile from `boards/` in the
gogo source; `boards/README.md` has the profile format). `host` and the
Pi targets are the **server targets**: their runtime is `gogo-server`,
so they build the wide identity.

Write the target once, in a file `gogo.toml` in the program's directory
or any directory above it (the search stops at the repository root, a
directory with `.git`, or at your home directory):

```toml
# gogo.toml
target = "sticks3"
port   = "/dev/cu.usbmodem101"   # optional: the board's serial port

[vm]                             # optional, server targets: gogo run's VM limits
actor_memory = "64K"             # also memory, max_actors, max_ports,
                                 # max_links, handles (the vm.* key names)
```

A Raspberry Pi target has two more keys, refused for any other target:

```toml
target = "rpi"
server = "/opt/gogo/gogo-server"   # where gogo-server is on the Pi
board  = "hats/myhat.toml"         # a HAT profile of your own (extends rpi)
```

`board` goes only with `target = "rpi"`, and its path is relative to
the `gogo.toml`. The custom profile is checked at build time (what the
program may use is derived from it); running it needs `gogo-server
--board-file`, which comes in a later release, so `gogo run` says so.

`--target T` on the command line wins over `gogo.toml` for that command;
with neither, the target is `host`. Nothing guesses it from the program.
Values are quoted; an unknown key or target is an error naming the file
and line (`unknown target "stick3" (in .../gogo.toml); did you mean
"sticks3"?`). `gogo env` prints the target in use and where it came from
(`target    sticks3 (gogo.toml at /home/you/app/gogo.toml)`, or `(--target)`,
or `(default)`) and its kind (`kind      esp32`). A single `.gg` file looks for `gogo.toml` from its own
directory upwards.

**What the target decides.**

- *The actor identity* (chapter 20, 24): wide on the server targets
  (`host` and the Pi targets), the identity `gogo-server` runs; compact
  on an ESP32 board.
- *What the program may use.* A library may name the only targets it
  supports, by name or by the kind `server` (`//gogo:targets server` in
  `gogo/peer` and `gogo/resolve`, whose ports only `gogo-server` has: it
  means `host`, `rpi`, `rpi-whisplay` and `rpi-whisplay-joy`), and a
  board has only its own
  hardware (no keyboard or `/sd` on the StickS3, no infrared receiver on
  the Cardputer). The host has what this computer can emulate of a
  board (the screen, keys, GPIO, battery, motion sensor, infrared, audio,
  `/flash` and `/sd` with `-fs-root`), its own TCP sockets (`tcp`,
  `tcp_listen`) and the server's ports; not a board's network stack
  (`netif`, `udp`, and so DHCP, DNS, SNTP, HTTP, TLS and `gogo/node`) or
  Bluetooth. Using what the target lacks is a compile error, not a
  failure on the device:

  ```text
  gogo/peer is not available on target sticks3 (available on server targets (host, rpi, rpi-whisplay, rpi-whisplay-joy))
  main.gg:9:9: the "kbd" driver is not available on target sticks3 (available on host, cardputer)
  (target sticks3, from gogo.toml at /home/you/app/gogo.toml; see 'gogo help target')
  ```

  A package counts when the image uses it, not for an import alone, so
  `gogo/node` (which imports `gogo/peer` for its wide form) builds for a
  board. A board program that uses only what the host emulates also
  runs with `gogo run --target host`. A driver of your own firmware component
  (chapter 22) is not checked here: the firmware checks it when it loads
  the image.

  A Pi target provides what its profile derives: `gpio` (with the HAT's
  button and LEDs as aliases, chapter 7.2), `/flash`, `screen` when the
  HAT has one, `tcp`, `tcp_listen`, `gogo/resolve` and `gogo/peer`
  (within the program's own process); never `kbd`, `/sd`, audio, the
  IMU, infrared, Bluetooth or a board's network stack.
- *What `gogo run` does* (the table above, and `gogo run` below).

**Trying a board program without the board.** `gogo run --target host`
runs it on this computer with the host's limits, when it uses only what
the host has. To run it by the board's own rules, its memory and table
limits and only the hardware it has, and with its network stack (no
network) and Bluetooth, build it for the board and run it in `gogo-sim`,
the board simulator (built by `make vm`; see below):

```sh
gogo build --target sticks3 -o app.ggb app
gogo-sim --board sticks3 app.ggb
```

**Trying a Raspberry Pi program without the Pi.** `gogo run -simulate`
runs it here in `gogo-server --board <target> --simulate`, with the
Pi's hardware simulated from the profile: the gpio lines (and their
aliases) on standard input and standard error, the screen on the
terminal at the HAT's grid:

```sh
gogo run --target rpi-whisplay -simulate examples/whisplay
```

`gogo-sim --board rpi-whisplay` is refused with that command:
`gogo-sim` simulates the ESP32 boards only.

**`gogo run` and `gogo-server` are one runtime.** On host, `gogo run`
runs the program in `gogo-server`'s local mode, `gogo-server APP.ggb`
(below): one domain, the program's own output, with the screen, keys and
GPIO emulated. A server runs the same `.ggb` with `gogo-server
--peer-config FILE --domain 1:APP.ggb` (chapter 24). So `gogo build app
&& gogo run app.ggb` works, a program that uses `gogo/peer` or
`gogo/resolve` runs under `gogo run`, and a hot-load module is built
with plain `gogo build` too (chapter 14). An image built for a board is
refused, with the `gogo-sim` command that runs it.

## gogo build

```text
gogo build [-target T] [-o out.ggb] <dir|file.gg>
```

Compiles the `package main` in `<dir>` (all its `.gg` files), the gogo
libraries and the packages of your own it imports into one image file,
for the target (above): for `host` an image for the host runtime
(`gogo-server`, chapter 24); for a board one that `gogo flash` installs and
`gogo-sim` runs. Without `-o` the image is named after the directory,
`<dir>.ggb`, in the current directory. Given a `.gg` file instead (or a
file starting with `#!`), it compiles that file alone as `package main`,
into `<name>.ggb`.

Advanced: `-path dirs` is the package search path (below).
`-actor-identity compact` builds a host program with the compact
identity instead, for the host runtimes that run it: the star
(`gogo-server --star`, above) and libgogo (chapter 18). On a board the
identity is compact already; `-actor-identity wide` for a board is an
error.

Errors are printed as `file:line:col: message` and the exit status is 1
(every `gogo` command exits 1 on an error; `gogo run` has its own
statuses, below).
Messages from Go's type checker look like Go's (`declared and not used: x`);
messages about the subset start with `gogo:`:

```text
main.gg:9:7: gogo: interior pointer &s[0] not supported: gogo has no pointers into a slice element or a struct field; use a []*T or a *T field, or s[i].F = v
```

Type errors are reported first; subset errors appear once the program
type-checks. Chapter 3 lists the subset errors.

### Packages and the search path

An import that does not start with `gogo/` names a package of your own
(section 3.1.1). The program's directory, `<dir>` or the directory of
the single `.gg` file, is the *build root*, and the import is looked up,
first match wins:

1. in the program's directory, when the import's first element is that
   directory's name: `import "app/util"` while building `app/` (or
   `app/main.gg`) is `app/util/`. `import "util"` is not looked up
   there, even if `app/util/` exists; the error then says to write
   `"app/util"`;
2. in each directory of the search path, in order: `import "lib/ring"`
   is `<dir>/lib/ring/`.

A match is a directory holding `.gg` files. The search path is `-path
dirs` if given, else `$GOGOPATH` (directories separated by `:`, or `;`
on Windows; empty elements are skipped, relative ones are taken from the
current directory), else `$HOME/gogo` when `GOGOPATH` is unset. A
build root inside a search path directory counts once (the same directory
is one place). A path found in more than one place is a warning
naming every location; a path found nowhere is an error listing them:

```text
main.gg:3:8: gogo: import "app/nope": package not found; searched:
	app/nope (the program's directory: no such directory)
	/home/you/gogo/app/nope (search path: no such directory)
```

Two mistakes get the fix first: a gogo library imported by its Go path
(`import "fmt"`: `use "gogo/fmt"`), and a package of the program's
directory imported without the directory's name (`import "util"` in
`app/`: `use "app/util"`).

A package's name must be its directory's name (so a Go identifier), only
the build root may be `package main`, an import path must match the
directory names on disk letter case included, and import cycles are
errors that show the chain. Functions of your packages are named by their
import path (`app/util.Sum`) in crash reports and `gogo dis`. A module
built for hot loading resolves its packages in the same way, from its own
directory.

Only `.gg` files are read: `.go` files in the directory are ignored, and a
directory with `.go` files but no `.gg` file is an error that says to
rename them (`no .gg files, only .go files: ...`). gogo sources were `.go`
files before; `.gg` is Go syntax, so map it to Go in your editor for
highlighting (chapter 2, *Editor support*); gopls does not apply.

### Requirements and `//gogo:optional`

The image also records, by name, what it needs from the board (its
requirements, appendix F): the driver of every `port.Open` with a constant
driver name (`"kbd"`, `"tcp"`, a host port's `"ui"`), and the mount `/sd`
for constant `/sd` paths, in `package main` and in every library compiled
in. An image that can make a float (a float constant, a conversion of an
integer to a float, `math.Inf`, `math.NaN`, `strconv.ParseFloat`) also
requires `float`, the firmware option `GOGO_FLOAT`; code that only handles
floats it is given (`gogo/fmt`'s formatting, a float case of a type
switch) requires nothing, since without a source no float can reach it. An
import by itself requires nothing. A firmware that lacks a required
driver or mount refuses the image at boot, naming it:

```text
gogo: image requires kbd, which this VM lacks
```

and `code.Load` returns `Unsupported` with `code.Missing` naming it
(chapter 14). A driver name the compiler cannot see (a variable, a
function call) is a loophole: it requires nothing, so it escapes this
check, and the open simply fails at run time on a board without the
driver. The build warns at each such call, with its position:

```text
gogo: warning: main.gg:12:9: port.Open with a non-constant driver name: the image does not require it and the load does not check it; name the driver and mark it //gogo:optional if the program handles its absence
```

To open a driver that may be absent, name it and mark it soft with
`//gogo:optional` (below), which works in `package main` too.

The image format itself has a version, `major.minor` (major 15; `gogo
version` prints the full one). A firmware runs images of its major whose
minor is at most its own, and the compiler stamps each image with the
lowest minor its program needs, so after a firmware update every module
already on `/flash` keeps loading. An image of another major, or of a newer minor than the
firmware's, is refused (`unsupported image format 15.4 (this VM runs 15.0
to 15.3)`; `code.Load` returns `BadVersion`). The minors so far: 15.1
added `screen.Config`, 15.2 floating point, 15.3 sized integers (only a
program that divides, compares or shifts `uint32`/`uint64` values, uses
`int8`/`int16`/`uint16` arithmetic or prints an unsigned value needs it),
15.4 `panic`, interfaces and `==` on structs and interfaces, 15.5 the
`node` port's types (`gogo/node`), 15.6 pointers, maps, read-only
package-level variables and `gogo/fmt`, 15.7 the errors of `actor.Call`
and `actor.Register` (new builtins: a program that calls either,
directly or through a library call that does, such as any `gogo/node`
call, `dns.Lookup`, `http.Get` or `supervisor.SuperviseModule`, needs
15.7 firmware; `supervisor.Supervise`, `http.Serve` or `sound.Play` alone
do not).

A package, a library or `package main`, can declare that it uses some
drivers only softly: it opens them only when a call asks for that at run
time, and handles their absence (`port.Open` returns an error) as an
ordinary failure. It says so with a directive line in any of its files,
conventionally the last line of the package doc comment, after an empty
`//` line (where gofmt puts directives):

```go
// Package http is a small HTTP/1.x client and server...
//
//gogo:optional tls
package http
```

- The listed drivers add no requirement **for that package's own**
  `port.Open` calls. The same driver opened by another package still
  counts: a program that calls `port.Open("tls", ...)` itself requires
  `tls`, unless `package main` names it in its own directive. A program
  that runs on several boards can so probe for a driver one of them lacks:

  ```go
  // Program keys uses the keyboard when the board has one.
  //
  //gogo:optional kbd
  package main
  ```

- Any driver name is accepted, a board's or a host port's. An empty list
  or a misspelt `//gogo:` directive is a compile error, for example
  `a.gg:3:1: gogo: unknown directive //gogo:optinal (want //gogo:optional,
  //gogo:builtin or //gogo:reserved)`. The other two mark declarations of
  the standard library's system packages (a function the VM implements, a
  struct type with a fixed type index; `lib/README.md`); a program cannot
  use them.
- `gogo/http` declares `tls` (an http-only program runs on a firmware
  without TLS, where an https request fails), and `gogo/sound` declares
  `mic speaker` (`Record` returns false without a microphone, `Play` without a
  speaker).
- The directive is a promise the compiler does not check. A library can still hand `main` a function that opens the
  driver; that open then fails cleanly at run time (an error) on a
  firmware without the driver.
- `gogo firmware` (below) chooses features from the requirements, so it does not
  turn a soft driver on by itself; `tls`, `mic` and `speaker` are on by default,
  and `-without` makes those calls fail at run time instead.

## gogo run

```text
gogo run [-target T] [-fs-root DIR] [-port P] [-simulate] <dir|file.gg|file.ggb> [args...]
Advanced: [-path dirs] [-key c=pin]... [-screen MODE] [-actor-memory SIZE] [-memory SIZE] [-max-actors N]
          [-max-ports N] [-max-links N] [-bytes-handles N[/M]] [-esptool path] [-timeout seconds]
```

Builds the program for its target (above) and runs it there.

**On a board** (`sticks3`, `cardputer`): builds the program for the
board, installs it as `gogo flash` does (on `-port`, else `gogo.toml`'s
`port`, else the only board connected; `-esptool` as for `gogo flash`),
resets the board and shows its output from boot until the program ends
(the firmware's `gogo: vm exited` line), `-timeout` seconds pass, or you
press Ctrl-C. A `.ggb` file is installed as it is, if it was built for a
board. The host's flags (`-fs-root`, `-key`, the VM limits) and program
arguments are refused: set a board's limits with `gogo config set
vm.<key>` (chapter 11).

**On host** (the default): runs the program on this computer, in the
host runtime, `gogo-server`'s local mode (`gogo-server [flags] APP.ggb
[args...]`, the same runtime a server runs; below). Given a directory it builds it first (to a
temporary image), all of its `.gg` files together; given a `.gg` file, or
any file starting with `#!`, it builds that file alone, with its directory
as the build root for packages (an executable script with the first line
`#!/usr/bin/env -S gogo run` runs this way, chapter 2); given a `.ggb`
file it runs that image. `-path dirs` is the search path of the build, as
for `gogo build`. A file that is neither (no `.gg`, no `#!`, not an
image) is refused: `gogo run: notes.txt: not a gogo program`. The VM
limits can also be set in `gogo.toml`'s `[vm]` section; a flag wins.
`-port`, `-esptool` and `-timeout` are for a board and refused here.

**On a Raspberry Pi target** (`rpi`, `rpi-<hat>`): `-simulate` runs the
program on this computer in `gogo-server --board <target> --simulate`,
as on host but with only the board's drivers, the profile's gpio lines
and aliases, and its screen size; `-screen ansi|text|none` picks how the
screen is drawn, and `-key`, `-fs-root`, the VM limits and program
arguments work as on host. Without `-simulate` the program is for the
Pi itself. `-simulate` on another target is a usage error, and `gogo
flash` refuses a Pi target (a Pi runs programs in `gogo-server`, not
from flash).

A file is compiled without the `.gg` files next to it. When that makes a
name undefined, the error adds a note naming those files and saying to
give the directory instead; when a directory's files declare `func main`
more than once, a note says to give one file. A name that does not exist
is `gogo run: <name>: no such file or directory`.

**Program arguments.** Everything after the program is the program's, as
for `go run`: flags come before the program, and what follows it is passed
on untouched (`gogo run tool.gg -v "a b"` gives `tool.gg` the two arguments
`-v` and `a b`; `--` and empty words are passed too). The program reads
them with `sys.Args()`, a `[]string` of the arguments only: unlike Go's
`os.Args` there is no element 0 for the program's own name, so with no
arguments the slice is empty (and not `nil`). A `#!` script gets the
arguments of its own command line the same way (`./tool.gg -v` runs
`gogo run ./tool.gg -v`). `gogo-server` and `gogo-sim` take them after
the image, `gogo-server [flags] prog.ggb [args...]`. Every call to
`sys.Args()` copies the arguments into the actor's heap, so call it once
and keep the result; a very large command line (hundreds of KB) can run
the actor out of memory (a crash, `oom`, not an empty slice). On a board
nothing starts a program with arguments, so `sys.Args()` is empty there; a host
that embeds the VM can provide them (chapter 18).

**Exit status.** `gogo run` exits with the runtime's status, which says
how the `main` actor ended:

| Status | Meaning |
|---|---|
| 0 | `main` exited `Normal` (or `Shutdown`) |
| 1 | a usage, toolchain or build error, or `gogo-server` was not found |
| 2 | the image could not be loaded: not an image, damaged, a format this runtime does not run, or built for a board |
| 3 | the image requires a driver or mount the runtime lacks (for example a driver component's port) |
| 4 | `main` crashed: a VM reason such as `divzero`, `oom` or `killed` (appendix B), or a code below 64 or negative given to `actor.Exit` |
| 64..99 | `main` exited with a library failure, `actor.Failed` plus a shared code (appendix B), as it is: `http.ListenFailed` is 69 |
| 100..255 | `main` exited with your code, `actor.Exit(code)` with `code` from 100; a code above 255 is 255 |

Only `main` counts: other actors' crashes are reported on standard
error but leave the status alone, so a program whose `main` ends
normally exits 0. To fail a script, end `main` with a code:

```go
if !ok {
	println("check failed")
	actor.Exit(100) // gogo run exits 100
}
```

When a linked actor's exit takes `main` down, `main` exits with that
actor's own reason: 4 if it crashed, but 150 if it called
`actor.Exit(150)`, 69 for a library failure.

If the runtime itself is killed by a signal, `gogo run` exits 128 plus
the signal's number, as a shell does (130 for Ctrl-C, 137 for `kill -9`).
Those statuses overlap the user range 100..255, so a script that must
tell them apart should keep its own codes below 128. `gogo-server
APP.ggb` and `gogo-sim` exit with the same statuses.

Options:

- `-target T`: the target (above); on a board the rest of this list
  does not apply.
- `--fs-root DIR`: back `/flash` with `DIR/flash` (created if missing) and
  `/sd` with `DIR/sd` (only if it exists). Without it there is no storage.
  Programs stay inside those directories: symlinks in them are not
  followed (opening one, or a path through one, is `BadPath`; `ReadDir`
  lists it as a file), and neither are FIFOs or devices. On a host file
  system that ignores case (macOS by default) the media ignore case too.
  A file call stops the program's actors until it is done, as on a board
  (a server's domains run them on host threads instead, chapter 9.8).
- `--key c=pin`: in a terminal, pressing the character `c` presses the
  simulated GPIO input `pin` (the level goes to 0, then back to 1). Up to
  16 keys.
- `--actor-memory`, `--memory`, `--max-actors`, `--max-ports`,
  `--max-links`, `--bytes-handles`: the VM's limits, passed to
  `gogo-server` as they are (the parameters are in the `gogo-sim`
  section below). `gogo run --actor-memory 16K --memory 160K --max-actors 1024 --max-ports 16 --max-links 8 --bytes-handles 64/16 prog` runs `prog` with a
  board's limits; all six, since the host's tables are sized from them.
  `gogo-sim --board` (above) sets them, and leaves out the hardware the
  board lacks. The limits can also go in `gogo.toml`'s `[vm]` section
  (Targets, above): `actor_memory`, `memory`, `max_actors`, `max_ports`,
  `max_links`, `handles`; a flag wins.

**Standard input** feeds the simulated hardware:

- If it is **not a terminal** (a file or a pipe), it is a script, read one
  line at a time whenever the VM is idle and a port that can produce events
  is open:

  | Line | Meaning |
  |---|---|
  | `<pin> <0\|1>` | a GPIO input changes level |
  | `key <name>` | a key press and release (`kbd` port) |
  | `keydown <name>`, `keyup <name>` | press or release only, for modifiers |
  | `battery <mV> <charging> <external>` | a battery sample (`power` port) |
  | `imu sample <gx> <gy> <gz> <ax> <ay> <az>`, `imu gesture <kind> [value]` | IMU data (`imu` port, chapter 15) |
  | `ir rx <us> <us> ...` | a received infrared frame (`ir_rx` port, chapter 15) |
  | `mic tone <hz> <ms>`, `mic silence <ms>` | microphone input (`mic` port, chapter 16) |
  | `sleep <ms>` | pause before the next line |

  Unknown lines are reported on standard error and skipped. Key lines are
  dropped while no `kbd` port is open. At the end of the script no more
  input can arrive, so an idle program can end.
- If it **is a terminal**, `--key` characters drive GPIO pins and, while a
  `kbd` port is open, other keys become key presses. Ctrl-D ends the
  input; Ctrl-C stops the program (and restores the terminal).

**Output.** `println` writes to standard output. Crash reports and the
simulated GPIO outputs (`gpio: pin 5 = 1`) go to standard error.

**What the host runtime has.** The emulated board ports above (screen,
keys, GPIO, battery, motion sensor, infrared, audio, `/flash` and
`/sd`), the computer's real TCP sockets (`tcp`, `tcp_listen`: a program
dials and accepts connections, numeric addresses), host name lookups
(`gogo/resolve`) and `gogo/peer`: the program is one domain of a server
process of its own, with a peer identity made for the run (in a
temporary directory, removed at the end) and no other peers, so
`peer.Door` finds its own domain. A board's network stack (Wi-Fi, UDP,
DHCP, DNS, TLS, `gogo/node`) and Bluetooth are board-only (Targets,
above): run such a program in `gogo-sim`. The program ends when its
actors can make no more progress, as on a board; only `main`'s exit sets
the status.

**The runtime.** `gogo run` uses the first of: `$GOGO_SERVER`;
`gogo-server` (or the release asset name `gogo-server-<os>-<arch>`) in
the directory of the `gogo` executable, symlinks resolved;
`build/gogo-server` in the gogo source tree around the `gogo` executable
or the current directory (`make server`). If none is found it says so
and what to do. `gogo env` prints the one it would use. Windows has no
`gogo-server`: there `gogo run` works only for a board target.

**Environment.** `GOGO_SERVER` names the runtime to use (above; maintainers and tests). `GOGOPATH` is the
package search path of the build. `GOGO_CONFIG` names the configuration file that
`sys.Config` reads (default `~/.gogo/config`). `GOGO_UNIX_TIME_MS` starts
the wall clock (`sys.Time`, chapter 10.8) at that Unix time in ms instead of
the computer's clock, in `gogo-sim`; `0`, or a time earlier than the VM's build, starts it
unknown, as on a board.

## gogo-sim

The board simulator: it runs a board's image (`gogo build --target
sticks3`) on this computer by that board's rules, with the board's
simulated hardware, its network stack (with no network) and Bluetooth
(over a local socket, chapter 23). `make vm` builds it (and `gogovm`,
the same program, which the tests run without `--board`); releases have
it as `gogo-sim-<os>-<arch>`.

```text
gogo-sim --board sticks3|cardputer [flags] <file.ggb> [args...]   run a board's image; args are the program's (sys.Args)
gogo-sim --board B [flags] --info                                 print the VM's parameters as this run would resolve them
gogo-sim -h | -help | --help | help                               the flags
```

Flags come before the image; everything after it is the program's. A
flag is spelt `-name` or `--name`. A mistake (an unknown flag, a missing
value) is one line and `Run 'gogo-sim -h' for usage.` (exit 1); a file that
is not an image is `not a gogo image (.ggb)` (exit 2). The help lists the
everyday flags, then an Advanced section; `--help-all` adds the test
flags.

**`--board NAME`** (`sticks3` or `cardputer`) models the board: the
board firmware's defaults for the parameters below (16K, 160K, 1024, 16,
8, 64/16), and only the hardware the board has (no `kbd` or `/sd` on the
StickS3, no `ir_rx` on the Cardputer: a program that requires them is
refused, and `port.Open` of an optional one fails as on that board). It
does not model the board's speed or its 256K ceiling for an actor's
memory.

**The VM's parameters.** Each is also a config key (chapter 11.3) and a
field of an embedding host's `gogo_config` (chapter 18.3); the flag beats
the key, the key beats the default, the same rule on every platform. A
value past the most is cut to it with one line on standard error (`gogo:
vm.actor_memory 2G is over this VM's 1G; using 1G`); a flag that is not
a number, or has no value, is a usage error. SIZE is bytes, with an
optional `K`, `M` or `G`; `--memory 0` is no limit (it undoes a
`vm.memory` key). gogo-sim answers its parameter flags in its config store,
as typed: a program's `sys.Config("vm.actor_memory")` sees what was asked
(`8G`), not what the VM clamped it to (`1G`; `actor.Limit` tells that).
Ports and actors share the 65536 PID slots: ports past what the actors
leave are cut, with a line when you gave them. If the VM cannot start
with the parameters (out of memory), it names the config keys that
changed them and starts without them (the flags kept); a flag that
cannot fit is an error (exit 1).

| Flag | Key | Default (a board's) | Most | Bounds |
|---|---|---|---|---|
| `--actor-memory SIZE` | `vm.actor_memory` | 1M (16K) | 1G (256K) | an actor's memory (heap, stack, mailbox) unless `SpawnOpt` sets it; at least 1K |
| `--memory SIZE` | `vm.memory` | no limit (160K) | none (160K) | all actors together |
| `--max-actors N` | `vm.max_actors` | 16384 (1024) | 61440 | live actors at once (the PIDs above are node links' remote ones) |
| `--max-ports N` | `vm.max_ports` | 1024 (16) | 2048 | ports open at once; actors + ports at most 65536 |
| `--max-links N` | `node.max_links` | 512 (8) | 2048 | node links of distributed actors (chapter 20); at most the ports, and on a board what fits a quarter of its memory |
| `--bytes-handles N[/M]` | `vm.handles` | 4096/256 (64/16) | 65535 (1024) | off-heap `Bytes`, in the VM and (M) per actor |
| | `code.mem` | 16M (64K) | 4G - 1 | loaded module code (chapter 14) |

The defaults are the host's (`gogo run`, `gogo-server`); `gogo-sim
--board` uses the board's, in parentheses. `gogo-sim --info` prints them
as the run would have them, one line of `name=value` fields, the format
of `gogo device info`'s `limits` line:

```sh
$ gogo-sim --board sticks3 --info
actor_memory=16K memory=160K max_actors=1024 max_ports=16 max_links=8 code_mem=16M bytes_handles=64/16
$ GOGO_CONFIG=my.cfg gogo-sim --board sticks3 --actor-memory 32K --info
actor_memory=32K memory=128K max_actors=1024 max_ports=16 max_links=8 code_mem=16M bytes_handles=64/16
```

(the second with `vm.memory=128K` in `my.cfg`).

**Other flags.**

| Flag | Meaning |
|---|---|
| `--fs-root DIR` | `/flash` from `DIR/flash` (created), `/sd` from `DIR/sd` if it exists (above) |
| `--key C=PIN` | in a terminal, the character `C` presses the simulated GPIO input `PIN` (0..63; repeatable) |
| `--screen ansi\|text\|none` | how the `screen` port shows its grid: ANSI on the terminal, a text dump of every frame, or nothing (default: ansi on a terminal, else text) |
| `--host-net` | the `tcp` and `tcp_listen` ports use the host's sockets (`GOGO_NET=host` likewise): a real network peer, such as a server node (chapter 20) |
| `--provides` | print the requirement names this VM provides (drivers, mounts, board ports) and exit |

The test flags (`--net-fd`, `--sim-clock`, `--without`, `--fs-quota`,
`--expect-ports`, `--host-reactor`, `--io-helper`, `--io-delay-ms`,
`--sizeof-*`, `--has-tls`) and environment variables are listed by
`gogo-sim --help-all` and in `platform/unix/main.c`. `--io-helper
step|thread|off` chooses how the board's I/O helper is simulated (the
task that runs `/sd` calls, the TLS key exchange and the Bluetooth
start and stop on a firmware built with `CONFIG_GOGO_IO_HELPER`, chapter
9): `step` (the default) runs each such job at once on the VM thread,
the caller still waiting for it once, so every actor stops as on a
board without the helper; `thread` runs them on a thread, as the board's
task would, and `off` has no helper at all. `--io-delay-ms N` makes every
`thread` job wait N ms first, the stand-in for a slow card or a 0.3 s
key exchange.

**Environment.**

| Variable | Meaning |
|---|---|
| `GOGO_CONFIG` | the config store, one `key=value` a line (default `~/.gogo/config`): `sys.Config`, and the VM's keys above |
| `GOGO_NET=host` | as `--host-net` |
| `GOGO_UNIX_TIME_MS` | start the wall clock at that Unix time in ms (0: unknown, as on a board) |
| `GOGO_TLS_CA_FILE` | the PEM file of trusted certificates for the `tls` port (default the system bundle; chapter 17.6) |

**Exit status** is `gogo run`'s (above): 0 when `main` ends normally, 1
for a usage error or no memory at boot, 2 for a bad image, 3 for an image
that requires what the simulated board lacks, 4 when `main` crashes, and
`main`'s own code from 64.

## gogo env

```text
gogo env [-target T]
Advanced: [-path dirs]
```

Prints the version, the target in the current directory and where it
came from (`--target`, a `gogo.toml`, or the default), the board port
from `gogo.toml` if it names one, the target's kind (`host`, `esp32` or
`linux-board`), a Pi target's `board` and `server` keys when set, what
`gogo run` does for the target, the
package search path (where it comes from: `$GOGOPATH`, `$HOME/gogo` when
`GOGOPATH` is unset, or `-path`) and the runtime `gogo run` would use on
host, with where it was found:

```text
$ gogo env
version   v0.4.0 (image format 15.4)
target    host (default)
kind      host
run       on this computer, in gogo-server
GOGOPATH  /home/you/gogo ($HOME/gogo, GOGOPATH is unset)
search    1. the build root (imports starting with its directory's name)
          2. /home/you/gogo
runtime   /usr/local/bin/gogo-server (next to gogo)
```

A runtime that cannot be found is reported on the `runtime` line, and the exit
status is still 0.

## gogo dis

```text
gogo dis <file.ggb>
```

Prints the bytecode of an image, function by function. Useful to see what
the compiler made of your code, or to compare two builds:

```text
$ gogo build docs/book/examples/02-hello -o hello.ggb
$ gogo dis hello.ggb
func main (params=0 regs=4):
  0000  LOADK r1, "hello, gogo"
  0002  LOADK r2, 42
  0004  LOADK r3, true
  0006  BUILTIN r0, r1, 3, PRINTLN
  0008  LOADK r0, nil
  0010  RET r0
```

The VM is register based: each function has a fixed number of registers,
which live in a stack frame in the actor's memory.

## gogo info

```text
gogo info [-target T] <file.ggb|dir|file.gg>
Advanced: [-path dirs]
```

Says what an image is and what it needs, read from the image file: its
format version (`major.minor`, the lowest the program needs, so the
oldest firmware that runs it), its size, the drivers and mounts it
requires (what a firmware must have to boot it, or to `code.Load` it as
a module), and its entries (the exported functions `code.Spawn` starts by
name; `(boot)` marks the one a board starts):

```text
$ gogo info examples/netdemo
format     15.0
size       46112 bytes: 94 functions, 58 types, 9605 code words, 1462 constant words
requires   gpio, netif, tcp, tcp_listen, udp
optional   tls (gogo/http)
entries    main (boot)
```

Given a directory or a `.gg` file, it builds it in memory first, for the
target (examples/netdemo is for the StickS3, in its `gogo.toml`; `-path`
as for `gogo build`) and adds the `optional` line: the drivers the
program's packages mark `//gogo:optional` (with the packages that do),
which the image does not record because a firmware without them runs it
anyway. A file that is not a gogo image, is damaged, or has a format
this `gogo` does not know is an error.

## gogo flash

```text
gogo flash [-port P] [-target T] <app.ggb|dir|file.gg>
Advanced: [-esptool path] [-path dirs]
```

Writes an image to the board's program partition at 0x210000, with a
header and a CRC that the firmware checks at boot; `gogo run` on a board
target does this, then shows the board's output. Given a directory or a
`.gg` file it builds it first for the target, which must be a board
(`gogo.toml` or `-target sticks3`; on host it says to name the board), so
`gogo flash ./app` is `gogo build` and `gogo flash` in one step. An image
built for host is refused. The port is `-port`, else `gogo.toml`'s, else
the only board connected. Needs the board's gogo firmware to be installed
already (chapter 2).

- `-port P`: the serial port. Default: the only board port, a
  `/dev/cu.usbmodem*` on macOS, a `/dev/ttyACM*` on Linux (one whose USB
  device sysfs shows is not Espressif's, vendor id 303a, is left out);
  with none or several, `gogo flash` stops and asks for `-port`. Windows
  has no default: pass `-port COM5`.
- `-esptool path`: the esptool to run. Default: `esptool` or `esptool.py`
  from `PATH` (`. ~/esp/esp-idf/export.sh` puts it there).

`gogo flash` refuses files that are not gogo images, images of another
format version (`rebuild it with gogo build`) and images over the 1 MB
partition.

## gogo push

```text
gogo push [-port P] <file.ggb> [/flash/path]
Advanced: [-timeout seconds]
```

Copies an image (a module, chapter 14) to the board's `/flash`, over the
serial console while the board runs: to `/flash/<file name>`, or to the
path given (its directory must exist; names as in chapter 9). The board
writes it under a temporary name, reads it back, checks its length and
CRC-32, and only then renames it over the target, so the target is
either the old file or the whole new one. Any failure, a refused chunk,
a mismatch, the cable pulled, leaves the target as it was. The temporary
file is `.gogo-push` in the target's directory (which is why that name
cannot be a target); a push cut off by a pulled cable leaves it there,
taking space and listed by `fs.ReadDir`, until the next push into that
directory.

- `-port P`: as for `gogo flash`.
- `-timeout seconds`: how long to wait for each answer of the board
  (default 5). A board that does not answer is reset (above) and the
  push starts over once.

It refuses a file that is not an image of a format this `gogo` knows,
and a path outside `/flash`. A firmware older than `gogo push` answers
that it has no push. Only one program can have the serial port open:
close `gogo monitor` first.

## gogo monitor

```text
gogo monitor [-port P] [-timeout seconds]
Advanced: [-reset]
```

Copies the board's console to standard output.

- `-timeout seconds`: stop after this long (default 10; fractions such
  as `0.5` are fine).
- `-reset`: reset the board first, so the capture starts at boot. Without
  it, opening the port never resets the board.
- `-port P`: as for `gogo flash`.

It is not interactive. Only one program can have the serial port open, so
stop `gogo monitor` before `gogo flash` or `gogo config`.

## gogo firmware

```text
gogo firmware (-board sticks3|cardputer | -port P [-esptool path]) [-o dir] [-build] [-with list] [-without list] [-component dir]... files...
```

Chooses which optional parts the firmware needs to contain for a set of
images and modules, so a build does not carry a network stack or an SD
driver nobody uses. It reads the requirement names each file carries
(what `gogo build` writes), maps each to the feature that builds it, and writes
`<dir>/sdkconfig.gogo`, a list of `CONFIG_GOGO_*` lines, then prints the
`idf.py` command that builds with it. It never flashes.

- Feature names: `net kbd power sd exfat cjk imu irtx irrx mic speaker tls screen node float ble bleprov`.
  The requirement names they build: `net` the drivers `netif`, `udp`,
  `tcp` and `tcp_listen`; `kbd`, `power`, `imu`, `mic`, `speaker`, `tls`,
  `screen`, `node` (distributed actors, chapter 20) and `ble` (Bluetooth
  LE, chapter 23) the driver of the same name; `irtx` and `irrx` the drivers `ir_tx` and
  `ir_rx`; `sd` the mount `/sd` (appendix F); `float` the requirement
  `float` (floating point in the VM and `gogo/math`). `gpio` and `/flash`
  are in every firmware; any other name is an error unless a driver
  component given with `-component` provides it.
  `net`, `kbd`, `power` and `float` are on only when a file requires them (or
  `-with` adds them). The others are on by default on boards that have
  them: `sd`, `imu`, `irtx`/`irrx` (the infrared sender and receiver),
  `mic`/`speaker`, `tls` (the TLS client, chapter 17), `node` and `ble`
  can be required too,
  so a file that needs one keeps it on, while `exfat` (exFAT media) and
  `cjk` (the Chinese font) are not. `irtx` and `irrx` share one firmware switch, as do `mic` and
  `speaker`, so they go on and off together. `ble` also brings its
  ESP-IDF settings (Bluetooth and NimBLE, `sdkconfig.ble`); `-without ble`
  leaves Bluetooth out of the firmware altogether. `bleprov` (Wi-Fi setup
  from a phone over Bluetooth, section 2.1) is on by default with `ble`
  whenever `net` is on; no program requires it, and it needs both `ble`
  and `net` (not `kbd`: the Cardputer's setup key is read without the
  keyboard driver). `-without bleprov` keeps the `ble` port and drops
  the setup mode.
- `-with a,b` adds features. `-without a,b` removes them; a feature that a
  file requires cannot be removed (error). `exfat` goes off with `sd`,
  `tls`, `node` and `bleprov` with `net`, and `bleprov` with `ble`.
- A required feature the board lacks is an error that names it, for example
  `kbd` or `sd` on the `sticks3`.
- `-board` names the board. Instead, `-port P` asks the board on that
  port: one read-only esptool command (`chip-id`; `-esptool` as for
  `gogo flash`) reads its chip, and an ESP32-S3 with embedded PSRAM is
  the M5StickS3, one without is the Cardputer ADV (as `gogo setup`
  decides). The board resets afterwards and runs its program again.
- `-component dir` (repeatable) builds an ESP-IDF component of your
  own into the firmware: a driver on `gogo.h` that registers itself with
  `GOGO_BOARD_PORT` (chapter 22). The directory has the component's
  `CMakeLists.txt` and a `gogo-driver.json` naming the requirement names
  it provides, `{"format": 1, "ports": ["acme.dice"]}`, which then satisfy the images'
  requirements. The tool turns on `CONFIG_GOGO_BOARD_PORTS` (the
  firmware's host-port layer) and passes the directories to `idf.py` as
  `EXTRA_COMPONENT_DIRS`; without `-component` both are off again. A
  component's name is its directory's, so two components may not share
  one, and none may be called `main`, `driver` or like one of gogo's or
  ESP-IDF's components (a list built into the tool, plus the components
  of an ESP-IDF at `$IDF_PATH` or `~/esp/esp-idf`, so the check holds
  without ESP-IDF exported); the name takes letters, digits, `_` and `-`
  (`acme_dice`), and a path may not contain `;`, a space or `$`. The
  json's names go into `CONFIG_GOGO_BOARD_PORT_NAMES`, and the firmware
  says at boot each one it did not register; with `-build` the tool also
  checks the linker map and fails for a component that put no
  `GOGO_BOARD_PORT` in the firmware (one not linked whole). A
  name of a built-in driver, or one two components give, is an error.
  `gogo device info` lists the registered ports among `provides`.
- `-o dir`: the build directory and where `sdkconfig.gogo` goes (default
  `build-fw-<board>`). `-build` runs the printed command (from the gogo
  repository root, with ESP-IDF exported, chapter 2).

The tool owns the build directory. ESP-IDF would let an existing
`<dir>/sdkconfig` override a changed `sdkconfig.gogo`, so if that file exists
and any `CONFIG_GOGO_*` value in it differs from the new features, the tool
deletes it and prints a line saying so. If nothing differs it is kept and the
next build stays incremental. A lone `-` argument is an error.

## gogo config

```text
gogo config [-port P | -local] set <key> <value|->
gogo config [-port P | -local] get <key>
gogo config [-port P | -local] list
gogo config [-port P | -local] rm <key>
gogo config [-port P | -local] import [-n | -dry-run] <file|->
gogo config [-port P | -local] export
gogo config keys
gogo config [-port P] scan        # deprecated: gogo device scan
gogo config [-port P] stats       # deprecated: gogo device stats
```

Edits the configuration store on the board or in the local file. See
chapter 11 for how the store is chosen, the key rules and the keys gogo
uses (`keys` prints them; `set` checks a key under a gogo prefix, and its
value, against that table). `scan` and `stats` are `gogo device scan` and
`gogo device stats` (below), kept here for this release.

- `-port P`: the board on that serial port.
- `-local`: the local file (`$GOGO_CONFIG`, default `~/.gogo/config`);
  setting `$GOGO_CONFIG` chooses it too. Writing a secret (`wifi.password`,
  `node.token`) there prints a warning that the file is plain text.
- Neither: the one board connected. With no board, or several, the
  command fails (every operation but `keys`), naming the ports found.
- `import <file|->` sets every key of a `key=value` file (`#` comments and
  blank lines skipped, the value to the end of the line; `-` is standard
  input) after checking every line as `set` does; a bad line or a
  repeated key is reported as `file:line` and nothing is written. It
  prints `set <key>` per key (a secret as `(set)`) and `imported N keys
  to ...`. On a board, a refused key stops the import and the error names
  the keys written and not written.
- `-n`, `-dry-run` (import only): check and print what would be set,
  writing nothing.
- `export` prints the store as a file `import` reads, sorted; secrets are
  comment lines without their values (`# wifi.password=(set, not
  exported)`).

## gogo device

```text
gogo device [-port P] info
gogo device [-port P] [-yes] format-flash
Advanced: gogo device [-port P] scan | stats
```

Operations on the board itself, over its serial console:

- `info` shows the firmware the board runs: its version (the `git
  describe` it was built from, `dev` without git, `-dirty` for
  uncommitted changes), the board it was built for, the image format it
  runs (`gogo version` shows the one `gogo` writes), the VM's limits as
  it runs with them (its parameters: the config keys over the board's
  defaults, section 6.2; a firmware before them has no `limits` line) and
  the requirement names it provides (the drivers and mounts an image may
  require, as `gogo info` lists them for an image):

  ```text
  $ gogo device info
  firmware  gogo v0.3.0
  board     sticks3 (M5StickS3)
  image     format 15.8 (runs images 15.0 to 15.8)
  limits    actor_memory=16K memory=160K max_actors=1024 max_ports=16 max_links=8 code_mem=64K bytes_handles=64/16
  provides  gpio netif udp tcp tcp_listen tls node power imu ir_tx ir_rx mic speaker screen /flash float
  ```

  A firmware older than `info` (v0.1.0) says so; its boot line (`gogo
  monitor -reset`) has its version.
- `scan` lists the 2.4 GHz networks the board sees.
- `stats` prints the board's network counters, free memory and how full
  the VM's fixed tables are, as used/capacity: `bytes=N/64` (off-heap
  `bytes.Bytes` handles, of `vm.handles`), `ports=N/16` (open ports, of
  `vm.max_ports`) and `subs=N/4`
  (`net.Subscribe` slots). When a port open fails or a tcp write gets
  `Done{-1}`, these show whether a table is full. A firmware built
  without `net` prints no network counters and no `subs`.
  `console_stack_free=N/4096` is the least stack the console task (which
  answers these commands and writes `gogo push` files) has had free. A
  firmware built with the I/O helper (`CONFIG_GOGO_IO_HELPER`, chapter 9)
  adds `io_jobs` (jobs it has run), `io_max_us` (the longest, in
  microseconds) and `io_stack_free` (the least stack its task has had
  free; 0 until it has started).
- `format-flash` erases every file on `/flash`: the board restarts and
  formats its `/flash` partition at the size `fs.flash.size` sets
  (chapter 9). Nothing else is touched: not the configuration store
  (Wi-Fi settings stay), not the program, not the firmware; the chip is
  never erased. It asks you to type `yes` first; `-yes` skips the
  question.
`-port` as for `gogo flash`. `format-flash` was `gogo config set
fs.flash.format yes` and a restart; the old form still works in this
release, with a note, and goes away in the next.

## gogo setup

```text
gogo setup [-port P] [-board sticks3|cardputer] [-version vX.Y.Z] [-skip-wifi] [-yes]
Advanced: [-esptool path]
```

Takes a board from new to running a program, in six steps (chapter 2
shows a run):

1. finds esptool (version 5 or newer) and the board's serial port
   (`/dev/cu.usbmodem*` on macOS, `/dev/ttyACM*` on Linux; with several,
   it asks);
2. identifies the board with esptool (letting it detect the chip, and
   reading the partition table now on the board): an ESP32-S3 with
   embedded PSRAM is the M5StickS3, one without is the Cardputer ADV; you
   confirm, and any other chip is refused;
3. gets the board's firmware: downloads it from a release, checks every
   file against the release's `SHA256SUMS` (a mismatch stops setup), and
   caches it in the user cache directory (`gogo/release/<sha256>`); without
   a release it builds the firmware locally (below);
4. asks the firmware on the board for its `info` (as `gogo device info`)
   and reads the version of the firmware about to be flashed from its
   app image (`gogo.bin`'s ESP-IDF app descriptor, which carries the same
   `git describe`). When both are the same release or clean commit and
   the board matches, it reads the app's descriptor from the board's
   flash too (`read-flash` of 4 KB at the app's offset, read-only; `info`
   has no build id) and compares its `app_elf_sha256` with the
   firmware's: the same version may be another build (`-with`,
   `-without`, `-component`). Only for the same build and partition table
   does it skip the flash: `the board already runs gogo <version>
   (<board>, app <first 4 bytes of the SHA256>); not reflashing (-reflash
   to flash it anyway)`. The bootloader is not compared.
   Otherwise it says why in one line (`board firmware unknown (...)`:
   no answer, a firmware older than `info`, a `dev` or `-dirty` build on
   the board; `board runs gogo <x> (<board>), flashing ...`; or `board
   runs gogo <x> (<board>), but another build of it (...)`) and
   flashes the bootloader, partition table and app at the offsets in the
   firmware's `flasher_args.json`, then resets the board with a watchdog
   reset (the Cardputer ADV does not come back from esptool's default
   reset). A local build of uncommitted changes (`-dirty`) is always
   flashed;
5. scans for Wi-Fi networks on the board, and writes the chosen network
   and the password (read without echo) like `gogo config set`;
6. flashes a small hello program like `gogo flash` and watches the
   console until it prints.

**What it never does.** It never erases the chip and never writes a merged
image: esptool only ever runs `read-flash`, `write-flash` and `version`.
The partition table must be at 0x8000. Every write must lie in the
bootloader area (below 0x8000), on the partition table sector or inside an
app partition of the partition table being written, and no write, rounded
out to whole 4 KB flash sectors, may touch a protected range: the NVS
partition (where the board keeps its settings, Wi-Fi included) of the
table being written, of the table now on the board, and of the gogo
partition table (0x9000..0xF000), all three. Setup checks this before it
runs esptool. If the board's table puts NVS elsewhere than the new one,
or the partition table sector holds data that is not a readable table
(blank flash is fine), setup stops. The Wi-Fi password is never
printed, logged or stored on the computer.

**Which release.** `-version vX.Y.Z` picks a GitHub release of `c4pt0r/gogo`; otherwise the release matching
this `gogo` (`gogo version`) if that is a release tag (`vX.Y.Z`, or with
`-rcN`, `-beta.N`, `-alpha.N`), else the latest, pinned to its tag on the
first request so every file comes from one release. Drafts are not
visible to setup until published (`platform/esp32s3/README.md`).
The assets setup reads are:

| Asset | What |
|---|---|
| `SHA256SUMS` | the SHA-256 of every other asset |
| `<board>-flasher_args.json` | ESP-IDF's list of files and offsets for the board (`sticks3`, `cardputer`) |
| `<board>-bootloader.bin`, `<board>-partition-table.bin`, `<board>-gogo.bin` | the files it lists, named `<board>-<file name>` |
| `gogo-<os>-<arch>[.exe]` | the gogo command, for `darwin`, `linux`, `windows` on `amd64`, `arm64` |
| `LICENSE`, `THIRD_PARTY_NOTICES.md`, `font-licenses.zip`, `LICENSE-APACHE-2.0.txt` | the licenses that go with the binaries (setup does not read them) |

A release's version is also the C embedding API's: the tag's `X.Y.Z`
(`v0.2.0`, or `v0.2.0-rc1`) must equal `GOGO_VERSION_MAJOR`, `_MINOR` and
`_PATCH` in `runtime/include/gogo.h` (what `gogo_version()` reports, book
chapter 18), and `tools/release.sh` refuses the tag otherwise. So every
release bumps them, a firmware-only patch release included.

Options:

- `-port P`, `-esptool path`: as for `gogo flash`.
- `-board sticks3|cardputer`: skip the board question.
- `-skip-wifi`: leave the board's Wi-Fi settings as they are.
- `-yes`: take the default answer to every question, without asking;
  the Wi-Fi step is then skipped, and a board esptool cannot tell apart
  needs `-board`.
**Local firmware build.** When the release cannot be downloaded (and you
agree), or with `-offline`, setup builds the board's default firmware
with `gogo firmware -build` and every feature the board has, into
`build/setup-<board>` of the gogo source tree. It needs to run inside the
gogo source tree and ESP-IDF v6.1.1 (`idf.py` on `PATH`, else
`$IDF_PATH/export.sh` or `~/esp/esp-idf/export.sh`, which it sources).

On failure setup prints the problem and a `fix:` line, and stops; it is
safe to run again.

## Maintainer and test flags

These are left out of the commands' help (`gogo help -all <command>`
lists them) because they exist for testing, releases or the odd broken
USB adapter. They work as described here.

- `-no-usb-reset` (every board command; or `GOGO_NO_USB_RESET=1`): no
  automatic USB reset (start of this chapter). For `gogo setup`, only a
  device that fails the USB descriptor check is reset anyway, so a new
  board, whose firmware never answers, is left alone.
- `gogo monitor -until text`: stop after the first line containing
  `text`, e.g. `-until "gogo: vm exited"` (scripts and CI; `gogo run` on
  a board stops there by itself). `-t` is the old name of `-timeout`.
- `gogo config scan`, `gogo config stats`: the old names of `gogo device
  scan` and `stats`, with a note; they go away in the next release.
- `gogo setup -release-url URL|DIR` (or `$GOGO_RELEASE_URL`): take the
  files of one release from an `http(s)` URL or a local directory, such
  as one filled by `gh release download` or `tools/release.sh`.
  To try a release layout before publishing it, point setup at the
  directory, or serve it over HTTP:
  
  ```sh
  tools/release.sh v0.1.0                 # build/release/v0.1.0/
  gogo setup -release-url build/release/v0.1.0
  python3 -m http.server -d build/release 8765 &
  gogo setup -release-url http://127.0.0.1:8765/v0.1.0
  ```
- `gogo setup -offline`: build the firmware locally (above) instead of
  downloading it.
- `gogo setup -new-layout`: flash although the board's partition table
  keeps NVS elsewhere than the new firmware's, or cannot be read. Neither
  NVS area is written, but the old settings are then not used, and the
  new firmware (or a later one) may reuse the space where they were.
- `gogo setup -reflash`: flash the firmware even when the board already
  runs the same version (step 4), without asking the board.
- `gogo setup -dry-run`: run only what reads (esptool's chip check, the download,
  the board's `info`, the Wi-Fi scan) and print the esptool commands and
  settings that would be written, or that the firmware would not be
  reflashed, without writing anything.
- `gogo device usb-reset` bus-resets the board's USB device, which brings back a
  USB link that went silent without restarting the chip or its program
  (the other operations do it on their own when the board does not
  answer, unless `-no-usb-reset` is given; see the start of this
  chapter). It finds the device from the serial port, refuses any device
  that is not Espressif's (vendor id 0x303a) and a port another of your
  programs has open (programs of root or other users cannot be seen),
  and waits for the port to come back:

  ```text
  $ gogo device -port /dev/cu.usbmodem5101 usb-reset
  reset USB device 303a:1001 at location 0x05100000 (USB bus reset; the chip keeps running)
  /dev/cu.usbmodem5101 is back
  ```

  On macOS it re-enumerates the device through IOKit; on Linux it is the
  `USBDEVFS_RESET` ioctl on `/dev/bus/usb/BBB/DDD`, which needs the udev
  rule of the known issues; Windows has no `usb-reset` (replug the
  board).

## gogo version

Prints the version of `gogo` (`dev` unless built by `tools/release.sh`)
and the image format version it writes.

## Building the firmware

The firmware is an ESP-IDF project in `platform/esp32s3`, built with
`idf.py` (ESP-IDF v6.1.1). See chapter 2 for the commands and
`platform/esp32s3/README.md` for build options (`GOGO_BOARD`,
`GOGO_CONSOLE=0`, and the `CONFIG_GOGO_*` feature switches `NET`, `KBD`,
`BATTERY`, `SD`, `FS_EXFAT`, `FONT_CJK`, `IMU`, `IR`, `AUDIO`, `TLS`) and hardware
details. To choose the
switches from what your programs need, use `gogo firmware` (above).
`gogo setup` flashes a prebuilt firmware from a release instead.

## gogo-server

`gogo-server` is the host runtime of chapter 24: one program for servers
that call each other (peer mode) and for the host of chapter 20's star.
It is built from source on macOS and Linux (`make server`, which needs
the OpenSSL 3 headers; `make server PEER_TLS=0` builds it without TLS,
and that build refuses `security=mutual-tls` at start):

```text
gogo-server --peer-config FILE --domain ID:APP.ggb [--domain ...] [flags]
gogo-server --star --domain ID:APP.ggb [--domain ...] [flags]
gogo-server init-id /absolute/state-directory
gogo-server limits [--limit KEY=VALUE]...
gogo-server help                      # -h, -help, --help; --help-all adds maintainer flags
```

Each `--domain` runs one image as one VM (a *domain*) on its own thread,
each running its own `main`. The mode is always given:

- **Peer mode** (`--peer-config FILE`): images built for target host
  (plain `gogo build`, the wide identity), 1 to 32 domains; the file
  holds the cluster, the state directory, the addresses and the
  security, `mutual-tls` (TLS 1.3) or `experimental-hmac`
  ([keys](../peer-runtime.md#peer-configuration-file)). `init-id` creates
  (or prints) the process's persistent PeerID in its state directory.
- **The star** (`--star`): compact images, built with
  `gogo build -actor-identity compact`, up to 256 domains, for v1 boards
  that link to them with `gogo/node` (chapter 20). Its domains do not
  message each other by PID. A wide image, or `--star` with
  `--peer-config`, is refused at start with the reason.

The help groups the flags by task:

| Group | Flags |
|---|---|
| Start | `--domain ID:APP.ggb`; `--config ID:FILE`, `--set ID:KEY=VALUE` (the domain's `sys.Config` settings, at most 128) |
| Cluster | `--peer-config FILE`, `--star` |
| Resources | `--memory-mb N` (64), `--max-actors N` (16384; at most 64512 in peer mode, 61440 in the star), `--cpu-limit ID:PCT` (100), `--fs ID:/flash=DIR[,quota=BYTES][,ro]`, `--blocking-threads N`, `--blocking-queue N`, `--blocking-bytes N` (4, 256, 1 MiB), `--limit KEY=VALUE`, `--io-threads K` (peer mode: I/O threads, 1..16, default 1; one connection stays on one) |
| Placement | `--cpu ID:CPU`, `--numa ID:NODE`, `--io-cpu LIST` (the I/O threads, for example `2-3,18-19`, or one list per thread: `0=2-3;1=10-11`) (Linux only) |
| Operations | `--stats-ms N` (statistics on standard error), `--peer-diag all` (with it, in peer mode: every diagnostic entry) |

`--limit KEY=VALUE` sets one host buffer budget or file limit; the help
does not list the keys: `gogo-server limits` prints every key with its
effective value, and the [reference](../peer-runtime.md#host-buffer-limits---limit)
explains them. Flags are written `-name` or `--name`. A usage mistake is
one line saying what is wrong and `Run 'gogo-server -h' for usage.`

`SIGINT`/`SIGTERM` drain and stop; in peer mode `SIGHUP` rebuilds the
domains one at a time. Exit status: 0 after a clean stop, 1 for a usage
or configuration error or when a domain or a rebuild failed. Program
output is prefixed `[domain ID/BOOT] `. The full reference is
[docs/peer-runtime.md](../peer-runtime.md); chapter 24 is the guide.

**Board mode** (`--board PROFILE`, in local mode, `gogo-server [flags]
APP.ggb`): runs the program as the board of a built-in profile (`rpi`,
`rpi-whisplay`, `rpi-whisplay-joy`), with exactly the drivers its
profile derives. A board always mounts `/flash` (`--fs-root DIR` serves
`DIR/flash`; the default is `~/.local/share/gogo`) and never `/sd`.
`--simulate` backs the board's hardware with the simulations (gpio on
standard input with the profile's lines, reserved lines and aliases; the
screen on the terminal at the profile's grid); `--screen` and `--key`
need it. `--board P --simulate --provides` prints the requirement names
the board provides, one a line, and exits (a test checks them against
the target's set). An unknown profile is a usage error that lists the
profiles.

```sh
gogo-server --board rpi-whisplay --simulate --fs-root /tmp/pi app.ggb
gogo-server --board rpi-whisplay --simulate --provides
```

**Maintainer flags** (`--help-all`): `--budget N` (scheduler passes
between control checks, 32), `--rebuild-on-usr1 ID` (`SIGUSR1` rebuilds
domain ID), and `--workers N`, which older releases required and which
is accepted when it equals the number of domains.

**Old names.** Until this release the server was three programs:
`gogoserver` (the star), `gogopeer` (peer mode, HMAC only) and
`gogopeer-tls` (peer mode with TLS). For one release `make server` still
links these names to `gogo-server`, and each runs it with its old
defaults: `gogoserver` is `gogo-server --star`; `gogopeer-tls` refuses
to start in a build without TLS. Each says on standard error, once, that
its name is deprecated. `--init-peer-id DIR` and `--print-limits` are
the old spellings of `init-id` and `limits`, and the Makefile targets
`peer-server` and `peer-server-tls` build `gogo-server`. Releases still
carry the board simulator under its old name too, `gogovm-<os>-<arch>`
(the same file as `gogo-sim-<os>-<arch>`), for a `gogo` older than
`gogo-server` that looks for it. All of these go
in the next release (see the [known issues](../known-issues.md#deprecated-removed-in-the-next-release)).

## Running the book's examples

```sh
make vm && go build -o build/gogo ./cmd/gogo
docs/book/examples/run.sh              # all examples
docs/book/examples/run.sh 04-call      # one
```

`make test-book` does the same. `run.sh` runs each example the way the book shows (with its `input`,
`fsroot` and `config` files) and compares the output with the
`expected.out` and `expected.err` files next to it. An example of several
packages keeps its program in `app/` (the build root, so its imports
start with `app/`); `run.sh` runs it from there, with an empty search
path. Chapter 24's programs run in the server (`make server`):
each has a `peer` script, the chapter's commands on 127.0.0.1, which
`run.sh` runs instead of `gogo run`.

## Checking a change to gogo

`make test` is the full check before a commit. Besides the C and Go
tests, it runs:

- `make lint`: `gofmt` on every `.go` file and on every `.gg` file
  (gogo source is Go syntax, but `gofmt` reads only `.go`, so
  `tools/lint.sh` checks a `.go` copy of each), `go vet ./...`, and
  `shellcheck` on `tools/*.sh` when it is installed. To format a `.gg`
  file, format a `.go` copy (or use `gofmt` on standard input:
  `gofmt < f.gg > f.tmp && mv f.tmp f.gg`).
- `make test-examples`: every program in `examples/` and
  `platform/esp32s3/examples/` must build, each for the target in its
  `gogo.toml` (the board-only ones too:
  building needs no board), and the ones with an `expected.out` run with
  `gogo run --target host` and must print it (`tools/examples.sh`, which reads the
  same `input`, `config`, `fsroot`, `mods/` and `expected.err` files as
  the golden tests). A new example without an `expected.out` is still
  built on every run. An example of several packages keeps its program
  in `app/` (with `app/expected.out`); a `.gg` file beside `app/` is a
  script, run when a `<name>.expected.out` is beside it; and a file
  `gogopath` names the example's `GOGOPATH`, relative to the example
  (`examples/packages` uses all three).
- `make test-book`: every example in this book, through
  `docs/book/examples/run.sh` (above).
- `make site-check`: builds the website (`make site`: this book through
  mdBook, and the landing page `site/index.html`, into `build/site`) and
  checks that every link and anchor in it resolves (`tools/sitecheck`);
  skipped when `mdbook` is not installed.
- `make vmsize` (and `netsize`, `vfssize`, `screensize`, `floatlibsize`): the code size
  of the VM core and of each runtime part as linked into the ESP32-S3
  firmware (the firmware's flags, a relaxed `--gc-sections` link from
  the part's API), against their budgets (skipped without the ESP-IDF
  compiler); `tools/vmsize.sh --objects` gives the older, unlinked sum.
  `vmsize` also prints the VM core's lines of C; `tools/vmsize.sh
  --record` appends the size and the line count to
  `docs/vmsize-history.csv`, and `tools/vmsize.sh --no-float` measures
  the core without floating point.

Outside `make test`: `make test-lib` (the standard library on the host
Go toolchain, also part of `go test ./...`) and `make test-tls-asan`
(the network and TLS tests under AddressSanitizer). The test workflow,
`.github/workflows/test.yml`, runs all three on macOS and Linux
(x86-64) once a day and when started by hand (Actions > test > Run
workflow). The TLS tests need mbedTLS's
source (ESP-IDF's `components/mbedtls/mbedtls`; `MBEDTLS_DIR` names
another copy) and are skipped without it; the workflow fetches the
commit ESP-IDF v6.1.1 pins.
