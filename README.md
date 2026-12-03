<p align="center">
  <img src="logos/gogo-octopus-color.svg" alt="The gogo mascot, a friendly octopus" width="144">
</p>

<h1 align="center">gogo</h1>

<p align="center">Website and book: <a href="https://gogovm.dev/">gogovm.dev</a><br>
Questions and chat: <a href="https://matrix.to/#/#gogo:gogovm.dev">#gogo:gogovm.dev</a> on Matrix</p>

gogo is a small actor VM for microcontrollers and a compiler for a subset
of Go. You write programs in Go syntax as a set of isolated actors, in the
style of *Erlang* : each actor has its own heap and memory limit, they talk
only by copied messages, and supervisors restart the ones that crash.
Peripherals such as GPIO, the keyboard, files, sockets, the IMU, infrared,
audio and Bluetooth LE are **ports**, which are actors that take commands and send
typed events.

The `gogo` tool compiles a program (one `.gg` source file, or a directory of them) to a
compact bytecode image (a `.ggb` file). The same
image runs on the board and on the host VM (macOS and Linux), so you can
develop and test on your computer first. The VM is plain C99 with no
third-party libraries. An idle actor costs about 150 bytes.

## Boards

| Board | Chip | Notes |
|---|---|---|
| M5StickS3 | ESP32-S3 (8 MB PSRAM) | buttons, battery, IMU, IR send and receive, mic and speaker, Wi-Fi |
| Cardputer ADV | ESP32-S3 (no PSRAM) | 56-key keyboard, `/sd` card, IMU, IR send, mic and speaker, Wi-Fi |
| Raspberry Pi + Whisplay HAT | Pi 5 (Linux, aarch64) | in progress: target `rpi-whisplay`, runs on a Pi 5 in `gogo-server` in the foreground over ssh (the screen, one button, RGB LED, the console on the LCD; a boot service later); simulated with `gogo run -simulate` |

The two ESP32 boards use one ESP-IDF firmware tree (`platform/esp32s3`),
selected with `GOGO_BOARD`; a Raspberry Pi is described by a board
profile ([boards/](boards/README.md)). RP2040 boards are planned.

## Architecture

```
                           ┌────────────────────────────────────────────┐
  DEVELOPER HOST           │  gogo program  (*.gg, Go subset)           │
  (macOS / Linux)          │  actors · messages · ports · supervisors   │
                           └──────────────────────┬─────────────────────┘
                                                  │ import "gogo/..."
 ┌────────────────────────────────────────────────▼─────────────────────────┐
 │ lib/   standard library (.gg, embedded in the compiler)                  │
 │  system → VM builtins: actor port bytes fs sys net code kbd power imu ir │
 │                       audio screen gpio                                  │
 │  libraries in gogo:   supervisor strings strconv dhcp dns http sntp kv   │
 │                       ringlog wav sound irproto tui node ble …           │
 └────────────────────────────────────────────────┬─────────────────────────┘
 ┌────────────────────────────────────────────────▼─────────────────────────┐
 │ compiler/  (Go, module gogotools)                                        │
 │  load ─► go/types check ─► subset check ─► codegen ─► assembler ─► image │
 │  capability inference · //gogo:optional                                  │
 └────────────────────────────────────────────────┬─────────────────────────┘
 ┌──────────────────────────────┐                 │
 │ cmd/gogo  CLI                │       *.ggb  bytecode image
 │ build run dis flash monitor  │       (header · consts · code · types ·
 │ firmware config setup        │        requires · exports)
 └──────────────┬───────────────┘                 │
                │ esptool / USB serial            │
════════════════╪═════════════════════════════════╪══════════════════════════
  TARGETS       ▼                                 ▼
 ┌────────────────────────────────────────────────────────────────────────┐
 │ runtime/vm   VM CORE  (C99, ~36 KB, all state per Vm)                  │
 │ ┌──────────┐ ┌───────────┐ ┌─────────────┐ ┌──────────┐ ┌────────────┐ │
 │ │ image    │ │ interp +  │ │ actors      │ │ messages │ │ timers     │ │
 │ │ loader   │ │ scheduler │ │ heap + GC   │ │ copy     │ │ names      │ │
 │ │ requires │ │ step/dl   │ │ mem limits  │ │ quotas   │ │ links/mon  │ │
 │ └──────────┘ └───────────┘ └─────────────┘ └──────────┘ └────────────┘ │
 │ ┌───────────────────────┐ ┌───────────────────────────────────────────┐│
 │ │ modules (hot loading) │ │ port layer: drivers · event ring · sources││
 │ └───────────────────────┘ └───────────────────────────────────────────┘│
 └─────────────────────────────────────┬──────────────────────────────────┘
                                       │ PortDriver / PortSource
 ┌────────┬─────────┬────────┬─────────┴┬───────────┬──────────┬──────────┐
 │ net    │ net/tls │ vfs    │ stream   │ input     │ console  │ dist     │
 │ eth arp│ mbedTLS │ /flash │ Chunk    │ kbd power │ + screen │ node port│
 │ ip udp │ cert    │ /sd    │ Out Done │ imu ir    │ CJK font │ proxies  │
 │ tcp    │ bundle  │ sandbox│ Closed   │ audio     │ (tui)    │ relay    │
 └────────┴─────────┴────────┴──────────┴───────────┴──────────┴──────────┘
                                       │ gogo_host + VmBoard tables
          ┌────────────────────────────┼─────────────────────────────┐
 ┌────────▼───────────────┐ ┌──────────▼───────────┐ ┌───────────────▼─────────┐
 │ platform/esp32s3       │ │ platform/unix        │ │ runtime/embed           │
 │ ESP-IDF · FreeRTOS     │ │ gogo-server, gogo-sim│ │ libgogo.a + gogo.h      │
 │ M5StickS3   Cardputer  │ │ sim net / gpio / mic │ │ gogo_step · gogo_post   │
 │ Wi-Fi LCD I2S IR IMU   │ │ --fs-root --host-net │ │ host ports · sandbox fs │
 │ LittleFS FAT NVS PSRAM │ │                      │ │ → C, Rust, Go, Swift    │
 └────────────────────────┘ └──────────────────────┘ └─────────────────────────┘

```

Above the double line runs on your computer: programs import the
standard library, whose system packages compile to VM builtins and whose
other packages are ordinary gogo code; the compiler turns them into a
`.ggb` image. Below it runs on the target: the VM core schedules actors
and reaches every peripheral through ports, and the same core runs on
the boards, in the host VM, and inside other programs through
`libgogo.a`, each supplying its own `gogo_host` and `VmBoard` tables.

## Repository layout

| Path | What |
|---|---|
| `runtime/vm/` | the VM core: interpreter, actors, scheduler, GC, ports, modules, floats |
| `runtime/floatlib/` | `gogo/math` and `strconv.FormatFloat` / `ParseFloat` (pure C, no libm; built with the `GOGO_FLOAT` option) |
| `runtime/net/` | the TCP/IP stack (Ethernet, ARP, IPv4, ICMP, UDP, TCP), pure C; `runtime/net/tls/`, the TLS client port over it (mbedTLS) |
| `runtime/dist/` | the `node` port of distributed actors: remote PIDs, the wire codec, remote links and monitors, the relay ([book chapter 20](docs/book/20-distributed.md)) |
| `runtime/vfs/`, `runtime/stream/`, `runtime/input/`, `runtime/console/`, `runtime/screen/` | file systems, the stream protocol of every byte port (`Chunk`/`Out`/`Done`/`Closed`), input and audio ports, the screen console and fonts, the `screen` port (a text grid; `gogo/tui` builds on it) |
| `runtime/server/`, `runtime/dist/peer/` | the experimental server runtime (host only): several VMs per process, one per thread, connected to other servers as peers over one authenticated connection each (`gogo-server`; [book chapter 24](docs/book/24-servers.md), [reference](docs/peer-runtime.md)) |
| `runtime/ble/` | the `ble` port: a Bluetooth LE peripheral (GATT server) the program declares, over NimBLE on the boards and a local socket in `gogo-sim` ([book chapter 23](docs/book/23-bluetooth.md)) |
| `platform/unix/` | the board simulator (`build/gogo-sim`, also `build/gogovm` for the tests), the host runtime's entry (`gogo-server`, `server_main.c`) and the simulated hardware both use |
| `platform/esp32s3/` | the ESP-IDF firmware for both boards ([README](platform/esp32s3/README.md)) |
| `compiler/`, `cmd/gogo/` | the compiler and the `gogo` command (Go module `gogotools`, the repository root) |
| `lib/` | the standard library, `gogo/...`, as `.gg` sources embedded into the compiler ([package table](lib/README.md)) |
| `examples/` | demo programs, most of them for a board ([list](examples/README.md)) |
| `tests/` | golden output tests, network simulator tests, the memory footprint test |
| `docs/` | the book, the design document, known issues |

## Quick start

**On a board, in one command.** Install the `gogo` command (macOS and
Linux; on Windows, take `gogo-windows-<arch>.exe` from a
[release](https://github.com/c4pt0r/gogo/releases)) and esptool
(`pip install esptool` or `brew install esptool`), connect an M5StickS3
or Cardputer ADV over USB, and run `gogo setup`:

```sh
curl -fsSL https://raw.githubusercontent.com/c4pt0r/gogo/main/install.sh | sh
gogo setup
```

It identifies the board, downloads and checks the matching firmware,
flashes it (keeping the board's settings; not at all if the board already
runs that firmware), sets up Wi-Fi and runs a first program.

**From source, on your computer.** You need Go 1.27 or newer, a C99
compiler and `make`.

```sh
make server vm                        # build/gogo-server (gogo run's runtime), build/gogo-sim
go build -o build/gogo ./cmd/gogo     # the gogo command
build/gogo run docs/book/examples/02-hello
```

Or without building the command first:

```sh
go run ./cmd/gogo run docs/book/examples/02-hello
```

A program can be one file, or a script: `gogo run hello.gg` builds and
runs a single file (alone: other `.gg` files next to it are not compiled
in), and a file starting with `#!/usr/bin/env -S gogo run`
runs by itself after `chmod +x`. A larger program is a directory, all of
whose `.gg` files make one `package main` (`gogo run app`), with
packages of its own (`import "app/util"` is `app/util/`); packages shared
between programs go in `$GOGOPATH` (default `~/gogo`), and `gogo env`
prints the search path and the runtime `gogo run` uses (`gogo-server`). gogo's libraries are
imported as `gogo/<name>` (`"gogo/fmt"`, not `"fmt"`).

Without building from source, `install.sh` installs `gogo`,
`gogo-server` and `gogo-sim` from a release (macOS and Linux); `gogo run`
finds `gogo-server` next to `gogo`. `gogo-server-linux-arm64` is a
required release asset: it is the runtime of the Raspberry Pi targets.

**On a Raspberry Pi.** Put `gogo-server-linux-arm64` on the Pi as
`~/.local/bin/gogo-server`, set `target = "rpi-whisplay"` and `port =
"ssh://HOST"` in the program's `gogo.toml`, and `gogo run` builds the
program, copies it over ssh and runs it on the Pi. Book chapter
[25](docs/book/25-raspberry-pi.md) has the setup.

`gogo` with no arguments (or `gogo help`) lists its commands, grouped
as Develop (`run`, `build`, `info`, `env`), Boards (`setup`, `flash`,
`push`, `monitor`, `config`, `device`, `firmware`) and Other (`version`,
`help`, `dis`). `gogo help <command>` (or `gogo <command> -h`) shows a
command's flags, defaults and examples, with the rarely needed flags in
an Advanced section. Flags take one dash or two and may follow the
arguments (`gogo build app -o app.ggb`). `gogo run` exits with the
status of the program's `main` (0, 4 if it crashed, or its
`actor.Exit` code).

**Targets.** A program is built for a *target*: `host` (this computer,
and a server; the default), `sticks3` or `cardputer`. Write it once in a
`gogo.toml` next to the program (`target = "sticks3"`), or give
`--target` on the command line; `gogo env` shows the one in use and
where it came from, and `gogo help target` explains it. On a board
target `gogo run` builds the program, installs it on the board connected
and shows the board's output; using what the target lacks (`gogo/peer`
on a board, the keyboard on the StickS3) is a compile error. To try a
board program by the board's rules without the board, build it for the
board and run it in `gogo-sim` (`make vm` builds it):

```sh
build/gogo build --target sticks3 -o hello.ggb docs/book/examples/02-hello
build/gogo-sim --board sticks3 hello.ggb                         # simulated
```

Once a board runs the firmware, `gogo run` puts programs on it; copy
modules to its `/flash` for hot loading:

```sh
build/gogo run --target sticks3 docs/book/examples/02-hello
build/gogo push greeter.ggb               # to /flash/greeter.ggb, for code.Load
build/gogo device info                    # the firmware the board runs
build/gogo device stats                   # the board's counters and memory
```

[Chapter 2 of the book](docs/book/02-getting-started.md) has the details,
including building and flashing the firmware by hand with ESP-IDF v6.1.1,
and editor setup for `.gg` files ([`editors/`](editors/README.md): VS Code, Vim and Neovim, Emacs). Releases are built by `tools/release.sh` (and the
release workflow on a `v*` tag).

Tests: `make test` runs the C tests (host and MCU configurations), the Go
tests (compiler, golden outputs, network simulator), the size checks,
`make lint` (gofmt, also on `.gg` files, go vet, and shellcheck when
installed), `make test-examples` (every example builds; those with an
expected output run) and every example in the book (`make test-book`,
`docs/book/examples/run.sh`). The test workflow
(`.github/workflows/test.yml`) runs it, `make test-lib` and
`make test-tls-asan` on macOS and Linux once a day and when started by
hand; it has passed on both.

## Embedding

gogo also runs inside other programs, the way Lua is embedded: `make lib`
builds `build/libgogo.a`, a C99 library with one header,
[`runtime/include/gogo.h`](runtime/include/gogo.h) (and
[`gogo_posix.h`](runtime/include/gogo_posix.h) for the POSIX host used
below). A host loads an image,
runs it (or steps it from its own event loop), posts messages to its
actors and gives it ports of its own; any number of VMs share one process.

```c
gogo_vm *vm;
if (gogo_new_posix(NULL, &vm) == GOGO_OK && gogo_load(vm, image, len, GOGO_LOAD_COPY) == GOGO_OK)
    gogo_run(vm);
gogo_free(vm);
```

Go programs use the binding `gogotools/embed` (build tag `libgogo`),
which can also compile source in process (`embed.Compile`); C programs
compile at run time with `libgogoc.a` (`make libgogoc`, `gogoc.h`).

The book chapter [Embedding gogo](docs/book/18-embedding.md) is the guide;
[`examples/embed-c/`](examples/embed-c/) and
[`examples/embed-go/`](examples/embed-go/) have the example hosts
(`make example-embed`).

## Documentation

- [Programming gogo](docs/book/README.md): the book, 24 chapters, every
  example tested. Read it online at
  <https://gogovm.dev/book/>, or build the site locally with
  `make site` (mdBook, into `build/site`, next to the landing page).
- [docs/design.md](docs/design.md): the design document: the VM, the
  image format, the term encoding, ports, the network stack, storage and
  hot loading.
- [docs/bytecode.md](docs/bytecode.md): the bytecode reference: every
  opcode, the builtins, the reserved types and the image file layout,
  generated from `runtime/vm/opcodes.h`.
- [docs/peer-runtime.md](docs/peer-runtime.md): the server runtime
  reference: API, options, limits, metrics, the tested environment.
- [docs/known-issues.md](docs/known-issues.md): open limitations by area,
  with workarounds.
- [docs/FAQ.md](docs/FAQ.md): common questions: the language, the VM,
  ports, embedding and what is planned.

## Status and roadmap

Done:
- **Runtime:** actors, links, monitors and supervisors; per-actor memory
  limits; hot loading of modules; image format 15 (newer images run on
  older firmware unless they use something new, and an image names the
  drivers and mounts it needs).
- **Peripherals:** GPIO; keyboard and battery; IMU and infrared; audio;
  the screen as a port plus `gogo/tui`, an ncurses-like text UI; a
  Bluetooth LE peripheral (`gogo/ble`: a GATT server a phone app talks
  to, simulated in `gogo-sim`); Wi-Fi setup from a phone over Bluetooth
  (Espressif's provisioning app, a PIN on the screen; book section 2.1);
  one stream protocol for every byte port.
- **Your own drivers:** one C driver API (`gogo.h`) for firmware,
  `gogo-sim` and embedding hosts; a driver is an ESP-IDF component outside
  the tree, built in with `gogo firmware -component` (book chapter 22;
  stable from v0.3).
- **Networking:** DHCP, DNS, UDP and TCP; HTTP client and server; HTTPS
  (a TLS 1.2 client, keep-alive client, streaming upload); SNTP and the
  wall clock.
- **Storage:** `/flash`, `/sd`, `kv`, `ringlog`, `journal` (group commit).
- **Language and tools:** expression `switch`, labels, `range` over int,
  variadic functions; floating point (`float32`, `float64`, `gogo/math`);
  sized integers (`int8` .. `uint64`); methods, interfaces and `error`,
  `panic`; pointers, maps (in key order), closures that share what they
  capture, read-only package-level variables, `gogo/fmt`;
  packages of your own with a `GOGOPATH` search;
  single-file programs and `#!` scripts; `gogo setup`; optional firmware
  features; releases with the CLI, `gogo-server`, `gogo-sim` and firmware.
- **API v0.2:** shared error codes across the libraries and the C side,
  a versioned C ABI, CLI exit codes and commands (`push`, `info`,
  `device`), and a platform layer (HALs, one boot path) that makes new
  boards cheap.
- **Embedding:** `libgogo.a` with a C API (§5.11 of the design notes);
  a Go binding, and in-process compilation for Go and C hosts
  (`libgogoc.a`).
- **Distributed actors, step one:** `gogo/node`: boards join a server node
  (a host VM with real sockets) that relays between them; remote PIDs
  work with `Send`, `Call`, `Monitor` and `Link`, and a lost node fires
  monitors and links with `NoConnection` and fails Calls with
  `errors.NoConnection` (book chapter 20). Frames are
  authenticated, not encrypted: trusted networks only.
- **Servers (experimental):** `gogo-server` runs up to 32 VMs (domains) per
  process, each on its own thread (its programs are built with plain
  `gogo build`, for target host), and connects server processes
  directly as peers (shared-key or mutual TLS, static or discovered);
  PIDs name the exact process, domain and actor instance, so a restart
  never revives an old address (book chapter 24,
  [peer runtime reference](docs/peer-runtime.md)).

Next, in order:

1. **Distributed actors, next:** direct links between boards on the same
   network (the server as directory and fallback relay), TLS on node
   links.
2. **More hardware:** the Arduino Nano ESP32, RP2040 boards, the
   Bluetooth central role; a `usb` port for the serial connection later.
3. **Embedding bindings:** Rust, iOS and Android.

## License

gogo is licensed under the BSD 3-Clause License, see [LICENSE](LICENSE).
Third-party components (the console font, the BMI270 configuration blob,
FatFs, LittleFS, and the ESP-IDF parts linked into the firmware) keep their
own licenses, listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
