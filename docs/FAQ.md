# gogo FAQ

## Language and toolchain

### Is gogo Go?
No. gogo programs are written in a subset of Go syntax and checked by Go's
own type checker, but they compile to gogo bytecode for gogo's actor VM, not
to native code, and many Go features are not supported (or not yet). That is
why source files end in `.gg` and compiled images in `.ggb`. See
[book chapter 3](book/03-language-basics.md) for the subset and §3.11 for
what is missing.

### What is gogo for?
Small connected devices that do several things at once and must keep
running: a handheld or sensor node that samples an IMU, records audio to
SD, talks to a server over Wi-Fi/TLS and drives a small screen, all as
separate actors, so one failing part crashes alone and its supervisor
restarts it while the rest keeps going. Typical uses:

- **Connected gadgets and sensor nodes** (the M5StickS3, the Cardputer ADV):
  logging, recorders, remotes (IR), dashboards and tools with a text UI.
- **Devices that are updated in the field**: hot loading replaces modules
  without reflashing firmware or losing the rest of the running program.
- **Fast iteration on hardware**: write Go-like code, test it on your
  computer with simulated hardware (`gogo-sim`), then run the same image on
  the board.
- **Scripting inside other programs**: embed the VM (`libgogo.a`) in a
  desktop, server or mobile app to run untrusted or user-written logic in a
  sandbox (memory limits, capabilities, a jailed `/flash`).
- **Device-to-server systems** (planned): actors on boards and on a server
  sending each other messages directly.

What it is not for: hard real-time work with sub-millisecond deadlines
(code is interpreted, actors have garbage-collected heaps and a TLS
handshake can pause everything for about 200 ms), heavy number crunching or
signal processing (an interpreter with boxed floats; do such work in C drivers),
and the very smallest microcontrollers (the VM core alone is about 36 KB of
code and needs tens of KB of RAM).

### Why actors?
Because a small device is a bundle of things happening at once (button
presses, sensor samples, network packets, audio buffers, timers), and the
usual ways of handling that each have a sharp edge: callbacks tangle state,
RTOS tasks sharing memory need locks and fail by corrupting each other.
Actors keep each activity in its own lightweight process (about 150 bytes
idle) with **its own heap**, talking only by copied messages:

- **Isolation.** A bug or out-of-memory in one actor crashes only that
  actor; no other actor's data can be touched. Each actor can be given a
  memory limit.
- **Supervision.** A supervisor restarts what crashed ("let it crash"), so
  a device can recover from faults instead of rebooting.
- **No locks.** Nothing is shared, so there are no data races or deadlocks
  on shared state.
- **Small GC pauses.** Each heap is collected on its own, so a collection
  touches one actor's data, not the whole program's.
- **One model for everything.** Hardware is ports, which are actors too:
  an interrupt, a key or a TCP packet arrives as an ordinary message in the
  same receive loop. Hot loading swaps actors' code, and distribution
  (`gogo/node`) sends the same messages across devices.

This is the model Erlang has used for decades in systems that must not go
down, scaled down to a microcontroller.

### Why a subset of Go?
Go's syntax is small, familiar and statically typed, so most mistakes are
found when you build, not on the device. Reusing it also gives gogo a
proven front end for free (Go's own parser and type checker), editor syntax
highlighting and a language many people already read.

It is a subset because some of Go conflicts with the design or does not fit
the device: goroutines and channels share memory between threads, which
would break actor isolation (actors and messages replace them); reflection
and a full runtime would not fit the memory budget. What remains is
the part that maps cleanly onto isolated actors and a small VM. The subset
grows where that holds (methods, interfaces, `error` and floats are in; maps and more are planned; see
above), and where gogo differs from Go it says so.

Dynamic languages (Lua, MicroPython) find type errors only at run time and
are harder to keep small and isolated per task; Rust or C give no isolation
between tasks, no hot loading and a slower edit-test loop on hardware.

### Why is gogo so small?
The VM core is about 34 KB of code (32.4 KB built without floats), an idle actor about 150 bytes, and a
"hello" image about 1 KB, because size was a constraint from the first
line, not an afterthought:

- **The compiler stays on your computer.** Parsing, type checking and code
  generation never run on the device, so the firmware carries no compiler,
  parser or type tables, and type questions are settled before the code
  ships.
- **A simple, fixed bytecode.** 32-bit instruction words for a register
  machine, decoded by one `switch` loop: no JIT, no dispatch tables
  generated at run time.
- **Values are compact.** Small integers live directly in a tagged word, so
  they need no heap object, and struct values are immutable and shared
  inside an actor instead of copied.
- **Images run in place.** Code and constants are read straight from flash;
  nothing is copied into RAM to start a program.
- **Small heaps, simple GC.** Each actor has its own small heap collected by
  a copying collector, which is little code and needs no global
  bookkeeping.
- **The library is mostly gogo, not C.** Only the system packages map to VM
  builtins; HTTP, DNS, supervisors, WAV files, the text UI and the rest are
  ordinary gogo code that lives in the program image, so a program only
  pays for what it imports.
- **Everything optional is optional.** Networking, TLS, SD/exFAT, the CJK
  font, audio, IR, the IMU and the screen are compile-time switches; a
  firmware without them is simply smaller.
- **A budget that is enforced.** Every change records the VM core size
  against a 64 KB limit, new mutable globals fail the build, and features
  that would cost too much (a JIT, a hash map in C) are designed out.

The whole firmware image is about 1 MB, but most of that is ESP-IDF itself
(Wi-Fi, the TCP/TLS libraries, the font): the gogo VM is a small part of it.

### How is gogo different from MicroPython?
Both run a high-level language on a microcontroller through a bytecode VM,
but they make opposite choices in several places:

| | gogo | MicroPython |
|---|---|---|
| Language | A subset of Go, statically typed | A subset of Python, dynamically typed |
| Where it compiles | On your computer; the device only runs `.ggb` images | On the device (the compiler is in the firmware), which also gives a REPL |
| Type errors | Found by `gogo build`, before the code ships | Found when that line runs |
| Concurrency | Actors with separate heaps, copied messages, preemption | One shared heap; `asyncio` coroutines and limited threads |
| Faults | A crash stops one actor; a supervisor restarts it | An uncaught exception stops the program unless caught |
| Memory | Per-actor heaps and limits, small collections | One heap and one collector for everything |
| Hardware | Ports (actors that send events) | Python classes and callbacks (`machine.Pin`, IRQ handlers) |
| Updating code | Hot loading of modules with isolation | Copy new `.py` files and restart |
| Size | VM core about 36 KB of code | Larger: it carries the compiler and a big runtime (typically a few hundred KB) |
| Floats, big library, many boards | `float32` and `float64` (boxed; `float32` on the ESP32-S3's FPU), a small `gogo/math`; a small library; two boards | Floats with a full `math` module, a large library and ecosystem, many boards |
| Maturity | Young | Over a decade old, widely used |

Choose MicroPython for interactive exploration at a REPL, quick scripts,
floating-point work, its wide board support and its large community.
Choose gogo when a device must keep several activities running and recover
from faults on its own, when you want errors caught before the code reaches
the device, when code must be updated in the field without a restart, or
when the VM has to fit in a small memory budget or inside another program.

### Is gogo compiled or interpreted?
Both, in two steps. `gogo build` compiles `.gg` source ahead of time, on your
computer, into a `.ggb` bytecode image: parsing, type checking and code
generation all happen there, so type errors are found before anything runs.
The VM on the device then interprets that bytecode; there is no native code
generation. This is the model of Java or Erlang/BEAM, not of Go (native) or
Python (source interpreted on the device). It keeps the device small: the
board never needs the compiler, and an image is portable, so the same
`.ggb` runs on the boards, in the host VM and in embedded hosts.

### What are gogo-server and gogo-sim?
Two builds of the same C runtime that runs on the boards, as command-line
programs for your computer (macOS or Linux), built from source (`make
server vm`) or downloaded from a release (`install.sh` puts them next to
`gogo`):

- **`gogo-server`** is the host runtime: `gogo run` builds a program for
  target host and runs it there (`gogo-server app.ggb`), and a server runs
  the same image as one of its domains (book chapter 24). It has the
  computer's TCP sockets, `gogo/resolve` and `gogo/peer`, and emulates a
  board's screen, keys, GPIO, battery, IMU, IR and audio (script lines on
  standard input) and storage (`--fs-root`). This is how you develop and
  test without a board; the book's examples run this way.
- **`gogo-sim`** is the board simulator: it runs a board's image
  (`gogo build --target sticks3`) by that board's rules (`--board`), with
  its network stack (simulated, or the host's sockets with `--host-net`)
  and Bluetooth. Earlier releases called it `gogo-sim`; the golden tests
  still run it under that name, and `build/gogovm_mcu` is the same VM
  built with the boards' memory limits. `gogo-sim -h` lists its flags and
  `gogo-sim --board B --info` the limits it runs with (book chapter 12).

### How much memory can an actor use on a PC?
1 MB by default, and up to 1 GB: on the host (`gogo run`, gogo-server,
libgogo) an actor's word counts are 32-bit, where a board's are 16-bit
(an actor there holds at most 65535 words, 256 KB, which keeps its
record at 48 bytes). Raise the default for every actor with `gogo run
--actor-memory 64M` (or `gogo-server --actor-memory 64M`, the config key
`vm.actor_memory`, or `gogo_config.actor_memory` when embedding,
`embed.Config.ActorMemory` from Go), or for
one actor with `actor.SpawnOpt(f, actor.Options{MaxMemory: 64 << 20})`;
`actor.Limit(p)` tells a program its limit. The whole VM has no memory
limit on the host unless you set one (`--memory`, `vm.memory`). The
stack lives in the same block, so a bigger limit is a deeper recursion
too. One message is still at most 65535 words (256 KB) and, across
nodes, 4 KB: big data moves as off-heap `bytes.Bytes` (4096 of them in a
host VM, 256 per actor, `vm.handles`). Book 6.2 has the limits of each
platform.

### Is gogo (or gogo-server) an RTOS?
No. gogo is a virtual machine that runs **on top of** an operating system,
not instead of one:

- On the ESP32-S3 boards it runs on ESP-IDF's FreeRTOS: the whole VM is one
  FreeRTOS task pinned to the second core, while Wi-Fi, the LCD renderer and
  the configuration service are ordinary FreeRTOS tasks beside it.
- `gogo-server` and `gogo-sim` are normal macOS or Linux processes; an embedded VM runs inside
  whatever thread its host program gives it.

Inside the VM, gogo has its own scheduler for actors. It is preemptive (each
actor runs for a budget of reductions before the next one gets a turn), but
it is not a real-time scheduler: actors have no priorities or deadlines,
interpretation and garbage collection add jitter, and a TLS handshake can
pause other actors for about 200 ms. Work with hard timing requirements
belongs in C, under the RTOS: interrupt handlers, DMA and drivers (audio
I2S, IR timing, the LCD) do the time-critical part and hand results to
actors as messages. In short: the RTOS gives deterministic tasks and
interrupts; gogo adds isolated, supervised, hot-loadable application logic
above them.

### Does gogo have I/O threads?
Not inside the VM. The VM is single-threaded: every actor, every port
driver's commands and every file operation run on one scheduler thread.
I/O that takes time is moved off that thread by the hardware and the
platform, not by VM threads:

- **Interrupts and DMA.** GPIO edges and the keyboard's interrupt line push
  events into a lock-free ring; audio (I2S) and IR (RMT) run on DMA and
  their interrupts hand finished buffers over. The VM only collects the
  results.
- **Platform tasks** on the ESP32-S3, beside the VM's own FreeRTOS task:
  ESP-IDF's Wi-Fi task delivers frames to gogo's network stack, a renderer
  task (`gogo_lcd`) pushes the screen to the LCD over SPI, and a
  configuration task (`gogo_cfg`) serves `gogo config` on USB serial.
- **One poll loop on the host.** `gogo-sim` waits on its inputs (simulator
  link, stdin script, wake pipe) with one `poll`; an embedded VM is driven
  from whatever thread its host program uses.

A server is different: `gogo-server` runs several VMs in one process, each
still single-threaded on a thread of its own, plus I/O threads for the
sockets (one by default; `--io-threads K` gives each of K threads its own
connections) and a small pool for host calls that block (name lookups);
see the next question.

Some operations still run synchronously on the scheduler thread and pause
all actors while they last: file reads and writes (a flash write can take
milliseconds), I2C reads of the keyboard and IMU, and the unsliced step of
a TLS handshake (about 200 ms). This keeps the VM small and free of locks;
the cost is that a long blocking operation is felt by every actor.
The I/O helper changes that for the slowest of them: a firmware built
with `CONFIG_GOGO_IO_HELPER` (off by default until it has run on the
boards) has one more task (`gogo_io`, on the other core) that runs `/sd`
calls, the TLS key exchange and the Bluetooth radio's start and stop
while only the actor that asked waits. It works on buffers the VM hands
over and never touches the VM; `/flash` stays synchronous (an erase of
the chip's own flash stops both cores anyway). `gogo-sim --io-helper
thread` simulates it. Host
network ports for embedded VMs are planned with an I/O thread that only
reports readiness, so the reads and writes themselves stay on the VM
thread.

### Does the compiler use Go's parser?
Yes. The front end is Go's standard library: `go/parser` for parsing,
`go/ast` and `go/token`, `go/types` for type checking (configured for a
32-bit target, so `int` has the size it has on the device) and
`go/constant`. gogo's own code then rejects what the subset does not
support, resolves imports (`gogo/...` and your own packages) and
requirements, generates bytecode
and writes the image. Syntax and type rules, and the shape of error
messages, are therefore Go's.

### Which Go features are missing, and are they coming?
Expression `switch`, labeled `break`/`continue`, `range` over an int,
variadic functions, packages of your own, methods with value receivers
(`func (p Point) Add(q Point) Point`, called statically), field
assignment (`p.X = v`, `s[i].X += 1`), embedded fields (promoted
fields and methods), arrays (`[N]T`, values as in Go, but not in an
`any`), floating point (`float32` and `float64`, with
`gogo/math` and `strconv.FormatFloat` / `ParseFloat`), the sized integers
(`int8` .. `uint64` and `uint`, 32 bits like `int`), a static
`defer` (not inside loops; deferred calls run on normal returns only,
not when the actor crashes or panics), interfaces (with `error`), type
assertions, `==` on structs, arrays and interfaces, `panic`, pointers and
pointer receivers (copied with what they point to when sent; no
pointers into slices or fields), maps (a library: iteration in key order,
O(n) insert), closures that share what they capture (Go 1.22 loop
variables), read-only package-level variables, and `gogo/fmt` (no
reflection: `%T` and `%p` are missing) are supported.
What remains outside: generics (deferred), goroutines, channels and
`select` (actors instead), `recover` (supervisors instead), `unsafe` and
reflection, `goto`, `defer` inside loops and per-actor mutable globals.

### Why does my function that returns `error` fail on success?
Probably it returns an `errors.Code` from `gogo/fs` or `gogo/code`
(`fs.Err`, `code.Err`): their success is `errors.OK`, the code 0, which
in an `error` is not `nil` (as a typed nil pointer is not in Go). The
compiler rejects `return fs.WriteFile(p, b)` in such a function; for a
code you hold in a variable, check it first: `if c != fs.OK { return c
}; return nil`. Functions that return `error` themselves (`port.Open`,
`strconv.Atoi`, `http.Get`, ...) return a true `nil`.

### Can I import packages?
- **The standard library, yes:** `gogo/actor`, `gogo/http`, `gogo/strconv`,
  `gogo/tui` and the rest are built into the compiler.
- **Your own packages, yes.** An import outside `gogo/` is resolved first
  inside the directory you build (`gogo build app` maps `app/util` to
  `app/util/`), then in each directory of `$GOGOPATH` (colon-separated,
  `;` on Windows; `$HOME/gogo` when unset). The first match wins, with a
  warning when the same path exists in more than one place. No `go.mod`
  is needed. `gogo env` prints the search path and `gogo build -path`
  overrides it (book, section 3.1.1). Fetching packages from the network
  (`gogo get`) and versioning come later.
- **Ordinary Go packages, no.** gogo is a subset of Go, and most Go
  packages use features it does not have (goroutines, reflection, and for
  now maps and methods). Libraries have to be written for gogo.

At run time, separately built modules can also be combined with hot
loading (book chapter 14). A module compiles its own copy of the packages
it imports, so struct types from a shared package still cannot be sent
between modules.

### Can I write scripts?
Yes, on your computer. `gogo run hello.gg` compiles and runs one file, and
a file starting with `#!/usr/bin/env -S gogo run` runs directly after
`chmod +x` (the compiler ignores a first `#!` line; where `env -S` is
missing, as in BusyBox, use `#!/usr/local/bin/gogo run`). A script can import
packages next to it and from `$GOGOPATH`, and reads its command-line
arguments with `sys.Args()` (the words after the script, without its name;
book chapter 12). See the book, chapter 2.

### Can I compile on the device?
No. The compiler is written in Go and needs the Go runtime, which does not
fit a microcontroller. You compile on your computer and push the `.ggb`
image to the board (`gogo flash`), or copy modules to its `/flash`
(`gogo push`) and load them at run time with hot loading (book chapter
14).

### Can a program that embeds gogo compile source at run time?
Yes. A Go program calls `embed.Compile` (package `gogotools/embed`), which
runs the compiler in process and returns the image to load. A C program
links `libgogoc.a` (`make libgogoc`, header `embed/gogoc/gogoc.h`) and
calls `gogoc_compile` on a directory or a source string; the library is
built with Go's c-archive mode, so it carries the Go runtime (it adds
about 5 MB to a program, and a process can hold only one Go c-archive).
A host that only runs precompiled images needs neither. See the book,
sections 18.12 and 18.13.

### Is there editor support for `.gg` files?
Yes, in [`editors/`](../editors/README.md): a VS Code extension, Vim and
Neovim runtime files and an Emacs `gogo-mode`. They give `.gg` files a
`gogo` file type with Go highlighting and indentation plus gogo's
`//gogo:` directives and `#!` scripts, and a black and white color scheme,
*gogo mono*. It is syntax only: `gopls` does not read `.gg` files, so
`gogo build` is the checker. Any other editor works with `.gg` mapped to
Go (book, section 2.4).

### Where is the bytecode documented?
[bytecode.md](bytecode.md) is the per-opcode reference: every opcode with its
number, operands, effect and meaning, the builtins table, the reserved types
and the image file layout. It is generated from `runtime/vm/opcodes.h` (the
compiler parses the same file), so it cannot drift (`make bytecode-doc`
regenerates it; `make test` fails if it is stale). The design behind it (the
instruction encoding, type table, versioning and load-time checks) is in
[design.md](design.md) §5.6; value representation is in §5.5. `gogo dis
file.ggb` prints a program's bytecode.

### Which file paths and names are special?
Paths start with `/flash` (the board's flash) or `/sd` (an SD card, where
there is one); names are 1 to 32 bytes of `A-Z a-z 0-9 . _ -`, a path at
most 96 bytes, and no name may end in `.`. On a computer, `gogo run
--fs-root DIR` maps them to `DIR/flash` and `DIR/sd`. A few names are used
by libraries and tools: `<name>.tmp` (`fs.WriteFile`, and the repair of a
framed `gogo/journal`), `/flash/kv/` (`gogo/kv`), `0.log`/`1.log`
(`gogo/ringlog`) and `.gogo-push` (`gogo push`). Book section 9.1 has the
full tables.

### Can I read the book as a website?
Yes, at <https://gogovm.dev/book/>; it is rebuilt from main
whenever the book or the landing page changes (the pages workflow). To
build it yourself, install [mdBook](https://rust-lang.github.io/mdBook/) (`brew install
mdbook`, or a release binary from its GitHub page), run `make site`, then
open `build/site/index.html`: the landing page, with the book in
`build/site/book`, its sidebar, search, and light and dark themes. The
pages are plain files with relative links, so they work from disk or any
static host. The book's sources stay the markdown in `docs/book`
(`SUMMARY.md` lists the chapters for mdBook); its links to repository
files outside the book point to GitHub on the site.

### What are the best practices for writing gogo programs?
[Book chapter 21](book/21-best-practices.md) collects them, each with the
reason it follows from how gogo works and a tested example: give every
working actor a measured `MaxMemory` (16 KB per actor and about 160 KB in
all on a board, against 1 MB per actor on the host); keep messages small
and move bulk data as frozen `bytes.Bytes`; bound every producer with acks,
`Call` or pulling; keep shared state in one owner actor; give every `Call`
a timeout, check its error and never call in a cycle; persist what must survive a restart;
handle every message type in every state; and keep per-byte loops in C. It
ends with a checklist to review a design against.

## The VM

### How does the VM run code?
A register-based bytecode with fixed 32-bit instructions, interpreted by a
`switch` loop. Actors are preempted by counting reductions (1000 per time
slice, counted on backward jumps), so a busy loop cannot starve other
actors. The VM core is about 34 KB of a 64 KB budget.

### Will there be a JIT?
Not planned. On the ESP32-S3 a JIT would need executable internal RAM (which
is scarce and write-protected by default), a code generator for the Xtensa
instruction set, and cooperation with preemption, garbage collection and hot
loading, all within the memory budget; iOS does not allow JIT at all. If
performance becomes a problem, the order is: measure with benchmarks, then
cheaper interpreter dispatch (computed goto, combined instructions), and
moving hot operations into C builtins.

### What happens when the image format changes?
Since format 15, images are versioned `major.minor`. New builtins, reserved
types and fields appended to reserved types only raise the minor; a VM runs every
image of its major whose minor is not newer than its own, and the compiler
stamps the lowest minor a program needs, so most new images still run on
older firmware. Hot-loaded modules stay valid across such updates.

## Ports and hardware

### What is a port?
Every peripheral (a pin, the keyboard, the IMU, IR, the microphone and
speaker, sockets, TLS, the screen, ports a host program registers) is a
port: an actor-like endpoint with a PID that you open, send commands to,
and that sends typed events to its owner. Ports close automatically when
their owner exits or crashes. [Book §7.6](book/07-ports-and-peripherals.md)
explains how they work inside, and [chapter 22](book/22-extending-with-c.md)
how to write one in C.

### Can gogo call C functions (FFI)?
No, on purpose. gogo code never calls a C function directly; the only
bridge to C is a port. A C function called from an actor could write
anywhere and break the isolation between actors' heaps, could not be
preempted and would stall every other actor while it ran, and would tie
the image to one platform's symbols, while one image runs on every board,
on `gogo-sim` and inside embedding programs, and can be hot-loaded. A port
keeps all of that: its driver is C, but gogo code reaches it only with
`port.Open` and messages, and the image names the drivers it needs, so a
firmware without one refuses it at load. A driver is written against
`gogo.h`, the same header an embedding program uses, and the same
driver runs in a firmware, in `gogo-sim` and in a program that embeds
`libgogo` (next question). [Book chapter 22](book/22-extending-with-c.md)
explains it, walks through a real driver, and lists what is still
missing.

### How do I add my own hardware driver?
Write it as an ESP-IDF component of your own, outside the gogo tree, on
`gogo.h` alone: a `gogo_port_driver` (`open`, `command`, `close`
callbacks) and one line, `GOGO_BOARD_PORT("acme.sensor", &driver, &state);`,
which registers it at boot before the image loads. Its name needs a
vendor prefix and a dot (`acme.sensor`): gogo's own names never have one,
so yours cannot collide with a driver a later gogo adds. Give the component a
`gogo-driver.json` (`{"format": 1, "ports": ["acme.sensor"]}`) and build the firmware
with it: `gogo firmware -board sticks3 -component path/to/sensor
-build app.ggb`. gogo code opens it with `port.Open("acme.sensor",
port.Host{Arg: ...})`, sends `port.Post` commands and gets `port.Post`
events; `gogo device info` lists it among `provides`. The driver's own
task or thread sends events through a `gogo_poster` (never from an
interrupt handler). The same component builds into `gogo-sim` for tests
(`make vm DRIVERS=path/to/sensor`), and an embedding program registers
the same table with `gogo_register_port`. No fork, no VM header, no
image format change. [`examples/dice-driver`](../examples/dice-driver/)
is a complete one, and [book chapter 22](book/22-extending-with-c.md)
the guide; the API is stable from v0.3.

### Which platforms does gogo run on?
Two different questions: where the **toolchain** runs, and where the **VM**
runs.

| | macOS | Linux | Windows |
|---|---|---|---|
| `gogo` CLI (build, flash, push, monitor, config, device, setup) | yes | yes | flash and setup only; no Wi-Fi step or console yet |
| `gogo-sim` (host) | yes | yes | no (it uses POSIX APIs) |
| `libgogo.a` embedding | yes | yes | no |
| Building firmware from source | yes (ESP-IDF) | yes (ESP-IDF) | ESP-IDF supports it; untested here |

Release binaries of the CLI are built for macOS, Linux and Windows on
amd64 and arm64. Development happens on macOS (Apple silicon). The full
test suite has passed on Linux arm64, and the test workflow runs it daily
on macOS and Linux x86-64, where it has passed; see known-issues for what
has not run on Linux yet.

**The VM** runs on:
- **ESP32-S3** under ESP-IDF (v6.1.1) and FreeRTOS: the M5StickS3 and the
  Cardputer ADV.
- **macOS and Linux** as `gogo-server` and `gogo-sim`, on 64-bit x86 and ARM.
- **Inside other programs** through `libgogo.a` on POSIX hosts.

Planned: RP2040 (bare metal on the Pico SDK), iOS and Android through the
embedding API and its bindings, and Windows for `gogo-server`, `gogo-sim` and embedding
later. The VM itself is portable C99 with no OS dependencies; a platform
supplies a small table of hooks (clock, memory, wake and wait, output) and
its port drivers.

### Can I run gogo on a Raspberry Pi?
Yes, as a board target: `rpi` (the bare 40-pin header) and `rpi-<hat>`
for a Pi with a HAT, starting with `rpi-whisplay` (a PiSugar Whisplay:
240x280 screen, one button, RGB LED). The runtime is `gogo-server` on
Raspberry Pi OS, run with the HAT's board profile, so a program written
for the ESP32 boards that uses the screen, `tui`'s keys and gpio (by its
board line aliases, `gpio.ButtonA`, `gpio.LedRed`) runs unchanged where
the hardware exists. Today you can build for the Pi targets and run on
this computer with the Pi simulated (`gogo run -simulate`); running on
the Pi itself comes with the Linux board platform. The Pi 5 is the test
hardware; the Pi 4 and Zero 2 W (64-bit OS) are expected to work but
untested.

### Why is the Pi target wide?
Because its runtime is `gogo-server`, which runs the wide actor identity
(the identity of servers, chapter 24). A Pi has the memory for it, and
it gets what `gogo run` on host gets: real TCP sockets, `gogo/resolve`
and `gogo/peer`. The compact identity stays the ESP32 firmware's.

### Can a Pi join my peer cluster?
Not yet. A Pi board runs `gogo-server`'s local mode, which is a
one-process cluster: `gogo/peer` works between the program's own
domains, as under `gogo run`, but the Pi is not a member of a
multi-server cluster. Binding the board's hardware to one domain of a
peer-mode server is a planned follow-up.

### Can a program use the USB connection?
Not yet. On the ESP32-S3 boards the USB port is the chip's built-in
USB-serial device, and the platform uses it for `println` output,
`gogo config` and flashing; a program cannot read what the computer sends
or tell whether a computer is attached (on the StickS3, `power.Battery`'s
`External` only says that external power is present). Planned: a `usb`
port that gives programs the serial stream (bytes from the computer as
`port.Chunk`, bytes to it with `port.Out`) and `Connected` /
`Disconnected` events, sharing the line with the console and the
configuration protocol. Acting as a USB keyboard, mouse or drive would
need the chip's other USB controller and is not planned for now.

### What hardware does gogo support?
**Boards** (one ESP-IDF firmware tree, `platform/esp32s3`, built per board):

| | M5StickS3 | M5Stack Cardputer ADV |
|---|---|---|
| Chip | ESP32-S3, 8 MB PSRAM | ESP32-S3, no PSRAM |
| Screen | LCD, text console and `screen` port (40×11 cells) | same |
| Input | 2 buttons (GPIO) | 56-key keyboard |
| Battery | gauge through the PM1 power chip | voltage through an ADC divider |
| IMU | BMI270: samples and gestures | same |
| Infrared | send and receive | send |
| Audio | ES8311 codec: microphone and speaker | same |
| Storage | `/flash` (LittleFS) | `/flash` and `/sd` (FAT and exFAT) |
| Network | Wi-Fi, TCP/UDP, TLS | same |
| Bluetooth | BLE peripheral (`ble` port, `gogo/ble`) | same |

Each peripheral is a port and a named requirement, and each can be left
out of a firmware build with a compile-time switch (`gogo firmware`).

**Hosts:** `gogo-server` and `gogo-sim` on macOS and Linux (with simulated GPIO, keys, IMU, IR,
microphone, network, files, screen and a BLE phone over a local
socket), and any program that embeds
`libgogo.a` (C99; Rust, Go and mobile bindings planned), which can add its
own peripherals as host ports.

**Raspberry Pi** (in progress): the Pi as a board target (`rpi`,
`rpi-whisplay`), with `gogo-server` as its runtime; simulated today,
on the hardware next (see "Can I run gogo on a Raspberry Pi?").

**Planned:** the Arduino Nano ESP32 (ESP32-S3 with Wi-Fi, as a native
board), RP2040 boards (the platform layer is being reshaped so a new
board is mostly a small set of hardware hooks), the BLE central role, a
`usb` port, and
general-purpose `uart`, `i2c`, `spi` and display ports. Other ESP32-S3
boards can be added by describing their pins and peripherals in
`platform/esp32s3/main/board.h`.

### Does gogo do Bluetooth?
Yes, as a **peripheral**: the `ble` port (`gogo/ble`, book chapter 23)
makes the board a GATT server whose services the program declares, so a
phone app can read values the program sets, write values the program
receives as messages, and subscribe to notifications. It is in the
default firmware of both boards, and `gogo-sim` simulates it over a local
socket so programs are tested without a radio. Setting up Wi-Fi from a
phone is done by the firmware itself, not by a program.

- **With Wi-Fi?** Yes. Bluetooth and Wi-Fi share the ESP32-S3's one
  2.4 GHz radio and antenna and take turns (coexistence): both work at
  once, TLS included, each a little slower while the other is busy.
  Memory is the real limit: an open `ble` port takes about 65 KB of
  internal RAM, so on the Cardputer (no PSRAM) Wi-Fi, a TLS connection
  and BLE together leave about 40 KB free beside the VM's arena; see the
  known issues.
- **Range?** About 10 m indoors with the boards' small antennas, less
  through walls and bodies.
- **Why no central (scanning, connecting to a sensor)?** The two uses
  asked for so far, a phone app and Wi-Fi setup, need the board to be the
  peripheral. A central role (scan results as events, a connection per
  remote device) is a larger API and more memory; it can come when a
  program needs it.
- **Is it secure?** The port does no pairing or encryption: anyone in
  range can connect, read what the program set and write. Treat it like
  an open network port.

### How do I get started on a board?
Install the `gogo` binary (on macOS and Linux,
`curl -fsSL https://raw.githubusercontent.com/c4pt0r/gogo/main/install.sh | sh`
picks the file for your system and checks it) and `esptool`, connect the
board, run `gogo setup`. It identifies the board, downloads and verifies the firmware,
flashes it without touching your settings, optionally sets up Wi-Fi, and
runs a first program. See [book chapter 2](book/02-getting-started.md).

### Does `gogo setup` reflash every time?
No. Before flashing it asks the firmware on the board which version it
runs (`gogo device info` shows the same), and when that is exactly the
version it is about to flash, built for the same board, it also reads the
app's descriptor from the board's flash (one read-only esptool command)
and compares its SHA256 with the firmware's, since a firmware built with
other features or a driver from a release tag has the release's version.
Only when that build and the partition table are the same too does it say
`the board already runs gogo <version> (<board>, app <sha>); not reflashing` and
go on to Wi-Fi and the first program. When it cannot tell (no answer,
a firmware older than the question, a development or `-dirty` build) it
flashes, and says why in one line. `-reflash` always flashes. Either way
the board's settings (NVS) are never written. See
[book section 2.1](book/02-getting-started.md).

### Can I set up a board's Wi-Fi from my phone?
Yes: the default firmware of both boards has it (the `bleprov` feature,
beside the program's `ble` port; a release older than the first with
Bluetooth does not). Hold the setup key while the board starts (StickS3:
button A; Cardputer ADV: W): the screen shows a device name and a
one-time PIN for 120 seconds. In Espressif's free **ESP BLE
Provisioning** app pick that device, type the PIN, then the network's
name and password. The board checks them by joining, saves them as
`wifi.ssid` and `wifi.password` (the same keys as `gogo setup`) and
restarts; the program never sees the password. The session is
Espressif's security 2 (SRP6a with the PIN, then AES-GCM), and nothing
opens it but the key at boot. See
[book section 2.1](book/02-getting-started.md) for the steps and what
happens on a wrong password, a wrong PIN or a timeout.

### Which firmware does my board run?
`gogo device info` prints its version, board, image format and the
drivers it provides. A firmware older than that command (v0.1.0) says
so; its version is in the boot line, `gogo monitor -reset`.

### The board stopped answering over USB. What do I do?
Usually nothing: the boards' USB serial link sometimes goes silent
while the program keeps running (esptool says `No serial data
received`, `gogo device info` says `no answer from the board`), and
`gogo` recovers it itself on macOS and Linux. When the board's USB
device cannot even return its string descriptor 0 (the sign of this
fault; a board that merely runs other firmware still can), it bus-resets
the device once (the chip and its program keep running), waits for the
port, retries, and prints `gogo: the board's USB link was silent; reset
it (USB bus reset)`. `gogo device usb-reset` does the same by hand, and
`-no-usb-reset` (or `GOGO_NO_USB_RESET=1`) turns the automatic reset
off. Only Espressif devices are reset, and never while another program
of yours (a serial terminal, `gogo monitor`) has the port open: close
it first. gogo cannot see programs run as root or by other users, so
close those yourself.
On Linux the reset needs a udev rule, which `gogo` prints when it is
missing; on Windows, replug the board. If the board still does not
answer, replug it, and check it runs gogo firmware (`gogo setup`). See
[book chapter 12](book/12-toolchain-reference.md) and
[the known issues](known-issues.md).

### How do I configure several boards / many settings at once?
Put the settings in a file of `key=value` lines (`#` comments allowed)
and run `gogo config import <file>`: every line is checked first, and
nothing is written unless all are good; `-n` shows what would be set.
`gogo config export > file` copies a board's settings (secrets left out,
as comments). With two or more boards plugged in, `gogo config` (like
`flash`, `push` and `monitor`) refuses to guess and lists the ports:
pick one with `-port`, e.g.
`gogo config -port /dev/cu.usbmodem1201 import kitchen.cfg`, once per
board. With no board, it fails too, rather than writing your computer's
store: pass `-local` (or set `$GOGO_CONFIG`) when you mean that file. See
[book section 11.2](book/11-configuration-and-devices.md).

### Can gogo read and write JSON?
Yes: `gogo/json`, a library written in gogo (nothing in the VM). It reads
without building a tree: `json.Parse` checks the text once, then
`v.Get("choices", 0, "message", "content")` finds a value in place, so a
response of a few KB can be read in a board's 16 KB actor. It writes with
a `Writer` or `json.Encode(json.Obj(...))`. No floats are needed (numbers
are read as integers or raw text), and no struct tags (gogo has no
reflection). See [section 3.7](book/03-language-basics.md#data-gogojson).

### Can gogo call an LLM API?
Yes, from a board over Wi-Fi: `http.DoAuth` sends an HTTPS POST with
`Authorization: Bearer <key>`, and `gogo/json` builds the request and
reads `choices[0].message.content` from the reply.
[`examples/agents`](../examples/agents/README.md) runs three LLM agents as
actors on a Cardputer against any OpenAI-compatible chat completions API
(OpenAI, or llama.cpp, oMLX, vLLM on your LAN), with the key kept in the
board's config store. On a computer it runs in `gogo-sim` against a local
server over plain http (the simulator's host network has no TLS yet). See
[section 17.9](book/17-https.md#179-example-calling-an-llm-api).

### Is there a UI library?
Yes: `gogo/tui`, a small ncurses-like text UI (frames, windows, boxes,
lists, progress bars, a status line, a line editor) on the `screen` port.
The port is written in C (cell grid, LCD flush, terminal and headless
renderers); the library and widgets are written in gogo. See the Text UI
chapter of the book ([chapter 19](book/19-text-ui.md)).

### How do I write audio or camera software in gogo?
In two layers. The data plane (DMA, the codec, timing, the buffers) is a
C driver behind a port; the control plane (start, stop, where each frame
goes, what to do on failure) is actors, which see the data only as whole
frames, a few to a few dozen times a second. The ports speak the stream
protocol: frames come as `port.Chunk`s, output goes as `port.Out`s with
two in flight, and a stream never kills its owner (a frame that does not
fit is dropped and counted in `Dropped`). Build a pipeline of actors
(capture, process, write to SD or the network) that pass frames with a
window of acknowledgements, so each stage has a known memory need and can
fail and restart alone. Size each stage's `MaxMemory` for the longest stall
with the formula in [§16.1](book/16-audio.md), keep few frames in flight,
and let the driver drop when something falls behind. The microphone and
speaker ports exist today (chapter 16, and `gogo/sound` records and plays
WAV files); **there is no camera port**. A camera driver would follow the
same protocol, but a 10 to 30 KB JPEG frame is more than a board's default
16 KB actor limit and a large share of the 160 KB all actors share, so it
would need one or two frames in flight and raised limits. Keeping frames
in driver memory (PSRAM) and handing actors a handle is a possible future
design, not something that exists. [Book §21.9](book/21-best-practices.md)
has the details and a runnable recorder pipeline.

## Embedding and the future

### Can I embed gogo in my own program?
Yes. `make lib` builds `libgogo.a`, a C99 library with one header
(`runtime/include/gogo.h`, plus `gogo_posix.h` for the ready-made POSIX
host): create VMs, load images, run or step them from your own event
loop, post messages from any thread (through a `gogo_poster`), register
your own ports, and give a VM a sandboxed `/flash` directory. From v0.2
the API is versioned (`gogo_version`, size-first structs that only grow)
and marks its experimental parts, so a host built against one release
keeps working with the next. Go programs use the binding `gogotools/embed` (book 18.12); Rust and mobile bindings are planned.
See book chapter 18.

### Can actors talk across devices?
Yes, with `gogo/node` (book chapter 20). A remote PID is an ordinary
`actor.PID`: `actor.Send`, `Call`, `Monitor` and `Link` work the same
whether the target is local, on another board or on a server. It is a
star: boards connect over TCP to a server node (a host VM with real
sockets, `GOGO_NET=host gogo run ...`), which also relays board-to-board
messages. Nodes prove a shared token (`node.token`) with HMAC-SHA-256,
and every frame then carries a MAC under a session key, so frames cannot
be changed or injected (they are not encrypted, though: use a trusted
network). A peer reaches a node's door, which answers lookups of names
exported with `node.Register`, and the PIDs the node has given out in
messages; never its agent, or a PID it did not give out. `node.Listen`,
`Connect`, `Register` and `Whereis` return an `error` with the shared
`gogo/errors` codes (`Refused`, `Timeout`, `NotFound`, ...), as
`port.Open` does. When a node
becomes unreachable, monitors get a `DownMsg` and links an exit signal
with reason `actor.NoConnection`, and Calls to it fail at once with
`errors.NoConnection`. Messages
may hold the basic values, PIDs, Refs, system structs and your own
structs (matched by qualified name, field count and field kinds), up to
4 KB; delivery is at most once and in order between two actors. The
snake example runs its autopilot on the server.
Direct links between boards on the same network, with the server as
directory and fallback relay, are the next step.

### Can gogo use many cores, or several servers?
Yes, on a server, with the experimental `gogo-server` (book chapter 24).
One process runs up to 32 VMs, its *domains*, each on its own thread;
an actor lives in one domain and never moves, and domains talk only by
messages, encoded as if they crossed the network. Server processes
connect to each other directly, one authenticated connection (shared key
or mutual TLS) per pair, with static peers or discovery from seeds.
Programs are built for target `host` (plain `gogo build`), which makes a
PID name the exact process, domain and actor instance, so an address
from before a restart never reaches the new instance. Work that stays in
its domain scales with the cores, and so do messages between the domains
of one process (no lock is shared per message: 6.4x the 1-pair rate at 8
domain pairs on a 16-core desktop). Network traffic uses one I/O thread
by default; `--io-threads K` spreads the connections over K threads, so a
server with many peers uses more cores (4.5x the Calls with 4 threads
and 16 client processes on that desktop), while one peer's connection
stays on one thread, about one core. One VM never runs its
actors on several threads: that would cost locks in every build,
boards included. See also the
[peer runtime reference](peer-runtime.md).

### How many boards can one server serve?
A server on a host VM serves 512 boards with the defaults, and the tests
fill one to 512. Each board's link costs the server one port (the node
port takes the TCP connection over) and one of its node links; the
defaults are 1024 ports and 512 links, and both can be raised to 2048
with the config keys `vm.max_ports` and `node.max_links` or `gogo-sim
--max-ports` / `--max-links`. The server's node agent's memory follows
the link cap, so the link cap is what refuses the next board; the PID
slots bound the caps themselves: with 1390 ports and 1380 links a server
takes 1380 boards, each of which can call it, and the others carry on
when one more is refused (`make test-dist-scale`; until v0.2 the agent
had a fixed 256 KB and the server stopped near 930).
Give the process enough file descriptors (`ulimit -n`): one per board.
They need not join one at a time, but not all at once either: the server
takes 16 connections into their handshake at a time (its link cap / 32;
2 on a board) and answers the rest `errors.Busy`, so boards should retry
`node.Connect` with backoff and jitter; then hundreds that start together,
after a power cut, all join within seconds (book 20.3). A board keeps the small defaults (16 ports, 8 links) even in a big star:
it holds remote PIDs only for the nodes it talks to (tested in a star of
300). See book 20.9.

## About the project

### Is gogo vibe-coded AI slop?
Vibe-coded, yes. Slop, no.

Most of gogo's code was written by AI coding agents, directed by its author,
who decides what gets built, makes the design calls and accepts or rejects
the result. "Slop" is code nobody checked; gogo is built so that everything
is checked:

- **Every change is reviewed against a written plan**, by a separate review
  pass that did not write it, and its findings are fixed and re-reviewed
  before anything merges.
- **Tests, not trust.** Golden tests for language features and libraries,
  C unit tests for the VM and drivers, AddressSanitizer, UndefinedBehavior-
  and ThreadSanitizer runs, fuzzing of decoders, and tests that guard the
  image format against unregistered changes.
- **Real hardware.** Features that touch the boards are run on an
  M5StickS3 and a Cardputer ADV before they merge, not only in simulation.
- **Budgets enforced by the build.** The VM core size is recorded on every
  change against a 64 KB limit, and new mutable globals fail the build.
- **Honest docs.** The book's examples are run as tests, the design notes are
  checked against the code, and what does not work yet is written down in
  [known-issues](known-issues.md) instead of being glossed over.

Judge it by its tests and its known issues, not by who typed it.
