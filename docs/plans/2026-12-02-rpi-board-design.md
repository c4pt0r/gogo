# Design: the Raspberry Pi as a gogo board and build target

Status: draft for review, 2026-12-02. Nothing is implemented yet. Base:
b2ca3baa. The owner's fixed decisions are in section 2. Every other
choice is a recommendation, and section 20 lists the open ones.

Related: [toolchain design](2026-12-01-cli-design.md) and its
[record](2026-12-01-toolchain-server.md) (targets, `gogo-server` local
mode, releases); [host async fs](2026-12-01-host-async-fs-design.md) (the
server's blocking pool and parked calls). The board async design
(`2026-12-02-board-async-design.md`, ESP32 I/O helper) is on branch
`worktree-agent-ab3715dc959467f08` and not yet on main, so this design
relies only on what main has (the server blocking pool). Section 9.6 says
how the two fit together once it lands. Also: `docs/known-issues.md`,
book chapters 7 (ports, GPIO), 19 (text UI) and 24 (servers).

## 1. Problem

gogo has two kinds of target today:

- **host**: this computer and servers. It runs `gogo-server` with the
  wide actor identity and simulated board hardware.
- **sticks3** and **cardputer**: ESP32-S3 boards. Each has a firmware
  feature set (`cmd/gogo/firmware.go` `fwBoards`), pins and reserved pins
  (`platform/esp32s3/main/board.h`), and a simulator (`gogo-sim --board`).

A Raspberry Pi with a HAT is neither of these. It has real GPIO, SPI and
I2C and often a small screen and buttons, so it is board-shaped. But it
runs Linux, where `gogo-server` already runs (release builds for
linux/arm64 exist). The owner wants it treated as a board: a target with
its own profile, the standard ports (`screen`, buttons, `gpio`) backed by
real hardware, and programs written for the ESP32 boards running
unchanged where the hardware exists. The owner also wants two new
board-independent ports, `gogo/i2c` and `gogo/spi`.

## 2. Owner decisions (fixed)

- The Pi behaves like a gogo board, not a generic Linux host. Programs
  written for the ESP32 boards that use `screen`, the button or keyboard
  input, `gpio` and so on run on the Pi unchanged, where the hardware
  exists.
- It is a build target (`gogo build --target <rpi-...>`) with its own
  board profile: capability set, reserved pins and limits, as for
  sticks3 and cardputer. Images are checked against it at build time and
  at load time.
- The runtime is the existing `gogo-server` on Raspberry Pi OS (Linux
  userspace), not a bare-metal unikernel. A "gogo-server as PID 1"
  buildroot image is a follow-up and out of scope here.
- New board-independent ports `gogo/i2c` and `gogo/spi`. The Linux
  backends (`/dev/i2c-*`, `/dev/spidev*`) come first. The API must be
  implementable on the ESP32; that backend is a later phase.
- A real Linux GPIO backend over the gpiochip v2 character-device uAPI,
  behaving like the ESP32 driver: edge events, debounce, and refusal of
  reserved pins.
- Acceptance: on the owner's Pi 5 (`pi5-whisplay`, Debian 13, aarch64)
  with a PiSugar Whisplay HAT, a program built for the Pi target lights
  the screen through `screen`, reacts to the button through the standard
  input path, and drives the RGB LED.

## 3. Facts this design rests on

From the repository:

- **Targets** (`cmd/gogo/target.go`). A target fixes the actor identity
  (host is wide, boards are compact) and the set of requirement names it
  provides. `checkTarget` makes a missing one a compile error.
  `boardProvides` comes from `fwBase` plus the board's features.
  `gogo.toml` holds `target`, `port` and `[vm]`. The "capability bitmap"
  of the early design is now a list of requirement names in the image
  (driver names, mount prefixes, `float`, `wide_identity`). The runtime
  checks it against registered drivers at boot and on every `code.Load`
  (`runtime/vm/module.h`).
- **gpio** (`runtime/gpio/gpio.h`). One shared driver runs over a
  per-board `GpioHal` with hooks `npins`, `reserved` (bitmask), `config`,
  `write`, `read`, `release`, `live` and `raw_edges`. The shared code
  handles validation, reserved pins (refused as Busy), edge matching, the
  single-edge bounce filter and port debounce (default 20 ms). The HAL
  reports level changes with `gpio_edge(hal, pin, level, now_ms)`. That
  call is interrupt-safe, but must not overlap `release` for the same
  pin. Today's backends are `gpio_esp.c` (any-edge ISR) and `gpio_unix.c`
  (simulation from stdin).
- **Buttons** are not a port. `gogo/tui`'s `OpenKeys` opens `kbd` and,
  when that fails, two `gpio` inputs given as `tui.Buttons{A, B}`.
  `tui.ButtonA = 11` and `ButtonB = 12` are StickS3 pin numbers with
  pull-up, active low. The examples (`clock`, `snake`, `mailbox`) pass
  these constants. So a "standard input path" for buttons only exists
  today as board-specific pin numbers. Section 6 fixes this.
- **screen** (`runtime/screen/screen_port.h`). A board supplies a
  `ScreenHw` (`def/max cols/rows`, `attrs`, `open`, `present`, `close`).
  The ESP32 renders dirty rows with `screen_render_row` (6x12 cells,
  RGB565) on a render task that paces itself at no more than one frame
  per 50 ms, and shows the text console (`runtime/console`, fixed at
  40x11) whenever the port is closed. `lcd_st7789.c` drives the 240x135
  panel. The host's `screen_unix.c` draws on the terminal.
- **gogo-server local mode** (`platform/unix/server_local.c`,
  `ServerLocalPorts` in `runtime/server/worker.h`). Local mode runs
  exactly one domain. Its hook table has a NULL-terminated driver list,
  `attach`/`detach`, `idle`, one `poll_fd` with a `readable` handler, and
  `config_get`. The domain's wait includes that descriptor.
- **Blocking work on the server** (`runtime/server/blocking.h`). A bounded
  pool copies a request into a task and runs it on a pool thread with no
  VM access. The owner thread takes the result. Cancellation and
  deadlines are handled by the owner. The `resolve` port
  (`runtime/server/resolve.h`) is the pattern for a port built on it: one
  request in flight per port, answered with a `port.Post{Kind: code,
  Data}`.
- **Host-defined port messages.** `port.Host{Arg, Data}` (config) and
  `port.Post{From, Kind, Data}` (commands and events) are reserved types
  that already exist. `gogo/ble` and `gogo/resolve` build their APIs on
  them as libraries. A new port that does the same needs no new reserved
  type and no VM change.
- **Board tooling** (`gogo device|config|push|monitor`) speaks the
  firmware's console framing (`\x02gogo-config` frames, `config.go`
  `boardConn`) over an `io.ReadWriteCloser`, which is a serial port
  today.
- **VM core size** (`tools/vmsize.sh`): 34423 bytes for `runtime/vm/*.c`
  against a 64 KB budget. Drivers, `runtime/gpio`, `runtime/screen` and
  platform code are outside it.

From the Pi (read-only inspection, 2026-12-02):

- Raspberry Pi 5 Model B Rev 1.1, kernel 6.18.50+rpt-rpi-2712, aarch64.
  libgpiod tools v2.2.1 are installed.
- `gpiodetect`: `gpiochip0 [pinctrl-rp1] (54 lines)` is the 40-pin
  header, with lines 0-27 named `GPIO0`..`GPIO27` and lines 28-53 used
  internally (`PCIE_RP1_WAKE`, `FAN_PWM`, `ETH_RST_N` and so on).
  `/dev/gpiochip4` is a symlink to `gpiochip0`, kept for compatibility.
  `gpiochip10`-`13` are `gpio-brcmstb` on the SoC.
- `/dev/gpiochip*` are `root:gpio 0660`, `/dev/spidev0.{0,1}` are
  `root:spi 0660`, and `/dev/i2c-{1,13,14}` are `root:i2c 0660`. User
  `dongxu` is in `gpio`, `spi` and `i2c`, so no root is needed.
- `/boot/firmware/config.txt` has `dtparam=spi=on` and
  `dtparam=i2c_arm=on`. There is no HAT EEPROM (`/proc/device-tree/hat`
  is absent), so nothing is described automatically.
  `/sys/module/spidev/parameters/bufsiz` is **4096**: one spidev message
  carries at most 4096 bytes.
- Lines the kernel holds: 2 and 3 (I2C1), 7 and 8 (`spi0 CS1`/`CS0`,
  active-low) and 9-11 (SPI0). Lines 4, 22, 23, 24, 25 and 27
  (`whisplay`) and 17 (`whisplay-btn`, `bias=disabled`) are held by the
  running `whisplay-status` service. The acceptance test needs that
  service stopped, which is the owner's step.

The Whisplay HAT (from `~/Whisplay/runtime/whisplay.py`; BOARD pin
numbers converted to BCM with its own table):

| Function | BCM | Polarity / notes |
|---|---|---|
| LCD SPI | SPI0 CE0, `/dev/spidev0.0` | mode 0; the vendor library asks for 100 MHz (the controller rounds down) |
| LCD DC | 27 | 0 = command, 1 = data |
| LCD RST | 4 | high, low 100 ms, high, wait 120 ms |
| Backlight | 22 | **active low**; the vendor library uses soft PWM at 1 kHz |
| LED red / green / blue | 25 / 24 / 23 | **active low**; vendor soft PWM at 100 Hz |
| Button | 17 | **active high**, external pull-down, internal bias disabled |
| WM8960 codec | I2C1 0x1a, I2S on 18-21 | not used by gogo here |

ST7789 panel: 240x280 portrait, with rounded corners (the vendor's
`CornerHeight = 20`). The panel RAM is 240x320 and the visible rows are
offset by 20 (`set_window` adds 20 to y). The init sequence is SLPOUT,
120 ms; MADCTL 0xC0; COLMOD 0x05 (RGB565); porch B2 0C 0C 00 33 33; B7
35; BB 32; C2 01; C3 15; C4 20; C6 0F; D0 A4 A1; positive and negative
gamma E0/E1 (14 bytes each); INVON 0x21; DISPON 0x29. The vendor
library measured about 17 ms per full frame from Python.

## 4. Overview

```
  gogo build --target rpi-whisplay          (profile: provides, reserved pins, limits)
        │  image (wide identity, requirement names)
        ▼
  gogo run  ──ssh──▶  Pi: gogo-server --board rpi-whisplay app.ggb
                        │ local mode, one domain, the board's drivers:
                        │  gpio    → gpiochip v2 uAPI (line fds in the domain's epoll)
                        │  screen  → ST7789 over /dev/spidev0.0 + render thread
                        │  i2c/spi → /dev/i2c-N, /dev/spidevB.C on the blocking pool
                        │  /flash  → /var/lib/gogo/flash   console → stdout + LCD
                        ▼
                      the program's actors (unchanged ESP32 programs where hardware exists)
```

Three layers:

1. **Board profiles** (section 5) are data: a built-in `rpi` base and HAT
   profiles such as `rpi-whisplay`, in one small text format that both
   `gogo` (Go) and `gogo-server` (C) read. A profile gives the target's
   requirement names, reserved lines, board line aliases, the screen
   description, the allowed I2C and SPI devices, and the VM's default
   limits.
2. **The Linux board platform** (`platform/linux/`, new; it builds only
   on Linux into `gogo-server`). It contains the gpio v2 HAL, the ST7789
   spidev display, the I2C and SPI backends, and Pi model detection. It
   provides a `ServerLocalPorts` that `gogo-server --board P` uses
   instead of the simulated one.
3. **Shared runtime pieces** (board-independent C): gpio line aliases in
   `runtime/gpio` (section 6), and the `i2c`/`spi` port protocol in
   `runtime/bus/` (new, section 9) over a small async HAL, which the ESP32
   implements later.

## 5. Targets and board profiles

### 5.1 Target names, and Pi 4 vs Pi 5 vs Zero 2 W

**Recommendation: one Pi family with the model detected at run time.
Target names are `rpi` (the bare 40-pin header) and `rpi-<hat>` for each
HAT profile, starting with `rpi-whisplay`.**

- What a program may use depends on the HAT, not the Pi model. A Pi 4, a
  Pi 5 and a Zero 2 W with the same HAT have the same screen, button,
  LED, buses and header numbering (BCM 0-27). So the capability set
  belongs to the HAT, and one target per HAT is the right granularity.
  Separate `rpi4`/`rpi5`/`rpizero2` targets would multiply targets with
  no difference a program can see.
- What does differ is handled at run time by the platform (section 7.2):
  which gpiochip is the header (`pinctrl-rp1` on the Pi 5;
  `pinctrl-bcm2711` on the Pi 4; `pinctrl-bcm2835` on the Zero 2 W and
  Pi 3), the SPI clock the controller actually reaches, and memory (the
  Zero 2 W has 512 MB, and the default VM limits fit it).
- `gogo device info` reports the detected model, kernel and header chip.
- Only aarch64 is supported (the linux/arm64 release). 32-bit Pi OS
  (armhf) is not, and the Pi 3 and Zero 2 W need the 64-bit OS.
- Acceptance hardware is a Pi 5 only. The docs mark Pi 4 and Zero 2 W as
  "expected to work, untested" until someone runs the acceptance test on
  them.

The target list becomes `host`, `sticks3`, `cardputer`, `rpi`,
`rpi-whisplay`. `target.go` gains a kind per target: `host`, `esp32`
(firmware board: compact identity, `gogo flash`, `gogo firmware`) and
`linux-board` (wide identity, runs `gogo-server --board`, deployed over
ssh). Code that now tests `isBoard` asks the specific question instead:
"has firmware", "compact identity" or "runs on a device".

### 5.2 Identity: wide

A Pi target builds the **wide** identity, because `gogo-server` local
mode runs wide images ("one host runtime", toolchain record phase 4). As
a result `gogo/peer` and `gogo/resolve` work on a Pi, so a Pi board can
be a peer of a server cluster. `hostOnly` becomes "server runtime only",
and both `host` and the `linux-board` targets have those names. The
compact-image star (`--star`) is unaffected.

### 5.3 What a profile holds, and where it lives

**Recommendation: profiles are data files in one small format (the
`gogo.toml` subset: `key = value`, `[section]`, `#` comments). The
built-in ones are embedded in both `gogo` and `gogo-server`. Code is
compiled in only for chips (ST7789 and later others). A different HAT
needs only a new profile file, with no recompile, as long as its parts
are chips gogo already drives. A new display controller needs code.**

The built-in profiles live in `boards/rpi.toml` and
`boards/rpi-whisplay.toml`. Go embeds them with `//go:embed`, and the
Linux server build turns them into C string constants (a generated file,
as `embed/` does for libraries). Both sides parse the same text. The C
parser (`platform/linux/profile.c`, about 300 lines) is needed anyway for
custom files.

Sketch of `boards/rpi-whisplay.toml`:

```toml
name     = "rpi-whisplay"
extends  = "rpi"                  # header, buses, reserved lines of the bare Pi
describe = "Raspberry Pi with a PiSugar Whisplay HAT (240x280 LCD, button, RGB LED)"

[gpio]
reserved  = "4 18 19 20 21 22 27" # LCD RST, codec I2S, backlight, LCD DC (rpi adds 0-3, 7-11)
button_a  = "17 high none"        # line, active level, bias: alias gpio.ButtonA (section 6)
led_red   = "25 low"              # alias gpio.LedRed, on = 1 in the program
led_green = "24 low"
led_blue  = "23 low"

[screen]
driver    = "st7789"
spi       = "0.0"
hz        = "100000000"           # asked for; the controller rounds down
dc        = "27"
reset     = "4"
backlight = "22 low"
panel     = "240x280"
offset    = "0 20"                # panel RAM column, row of the visible area
madctl    = "0xC0"
invert    = "yes"
init      = "st7789-whisplay"     # a named init table compiled into the driver
grid      = "40x22"               # cells of 6x12; see section 10.4
margin    = "0 8"                 # pixels: left, top

[i2c]
buses    = "1"
reserved = "1:0x1a"               # WM8960 codec

[spi]
devices  = "0.1"                  # 0.0 is the screen's

[vm]                              # defaults, as gogo.toml's [vm]; flags still override
```

`rpi.toml` gives the header chip labels, lines 0-27, and these reserved
lines: 0 and 1 (HAT ID EEPROM), 2 and 3 (I2C1, owned by the `i2c` port),
and 7-11 (SPI0, owned by the `spi` port). It allows bus `1` and devices
`0.0 0.1`, and it has no screen. A HAT profile can only add reservations
and remove buses or devices. It cannot free what the base reserves.

**Derived capability set.** A profile's requirement names are computed:
`gpio`, `/flash`, `float`, `tcp`, `tcp_listen`, `peer` and `resolve`
always; `screen` if `[screen]` is present; `i2c` if any bus is allowed;
`spi` if any device is allowed. Section 12 lists what is never provided.
Nothing in the profile states the list directly, so the list cannot
disagree with what the server registers.

**Custom HATs.** A project uses its own file through `gogo.toml`:
`target = "rpi"` together with `board = "hats/myhat.toml"` (a profile
that `extends` `rpi`). The same file goes on the Pi as
`/etc/gogo/board.toml` and is passed with `--board-file`. `gogo setup`
copies it there (section 11). Two copies can drift, so the server prints
the profile's name and content hash at boot, `gogo device info` reports
them, and `gogo run` warns when they differ from the local file.

### 5.4 Build-time and load-time checks

- **Build**: `targetProvides("rpi-whisplay")` returns the derived set,
  and `checkTarget` works unchanged. For example: `main.gg:9: the "kbd"
  driver is not available on target rpi-whisplay (available on host,
  cardputer)`.
- **Load**: `gogo-server --board P` registers exactly the drivers of
  profile P's derived set, so the VM's existing requirement check at
  boot, `code.Load` and `code.Install` refuses a missing one with its
  name (`code.Missing`). This needs no new mechanism. A test (section 16)
  asserts that the Go set and the server's registered set are equal for
  every built-in profile, as `TestFirmwareTableMatchesSources` does for
  the ESP32.
- **Pins** are not checked at build time. They are not checked for
  sticks3 either, because pin numbers are values, not requirement names.
  Reserved pins are refused at `port.Open` (Busy), as on the ESP32.

### 5.5 Limits

The profile's `[vm]` section gives the defaults for `--actor-memory`,
`--memory`, `--max-actors`, `--max-ports`, `--max-links` and
`--bytes-handles`. Without one, the defaults are the host's (they fit in
512 MB). Flags and `gogo.toml` `[vm]` override as on host. The new
per-port limits (transfer size, one request in flight) are in section
9.5. Each comes with a platform default and a cap that can be
configured, per the dynamic-limits rule.

### 5.6 Simulation without a Pi

`gogo-sim` runs compact images, and a Pi image is wide. So **the Pi's
simulator is `gogo-server` itself**: `gogo-server --board rpi-whisplay
--simulate app.ggb` on any computer loads the same profile and registers
the same driver set, backed by the unix simulations instead of hardware.
The screen goes to the terminal at the profile's grid size, gpio is
simulated (aliases map to `--key` keys: `a` is ButtonA by default), and
`i2c`/`spi` are scriptable fakes (section 16). `gogo run --target
rpi-whisplay --simulate` runs it. The rule matches the ESP32 boards: a
board's simulator is its runtime with simulated hardware.

## 6. Portable board lines: gpio aliases

To run "unchanged", a program needs a pin-free name for "the board's
button" and "the board's LED", and it needs the same polarity on every
board.

**Recommendation: board line aliases in the shared gpio driver.**

- `gogo/gpio` gains constants with fixed values above any real pin:
  `ButtonA = 1000`, `ButtonB = 1001`, `LedRed = 1010`, `LedGreen = 1011`,
  `LedBlue = 1012` and `Led = 1013` (a single-colour LED). More can be
  added later. Values below 1000 stay physical pins (BCM numbers on the
  Pi).
- `GpioHal` gains `const GpioAlias *aliases` with `{alias, pin, invert,
  bias}` entries (NULL means none). `gpio_open` resolves an alias to its
  pin before anything else. An alias the board lacks fails with
  **NotFound** ("the board lacks it", as for an absent driver). The
  physical pin then goes through the usual reserved and open checks.
- **Polarity is normalised in the shared code.** For an aliased line,
  `gpio.Edge` and reads report the logical level: a button reads 0 when
  pressed (today's tui convention, "pressed = low") and an LED is on at
  `Write{1}`. The driver XORs `invert` into `write`, `read` and
  `gpio_edge`. An output's first level is set already inverted, so an
  active-low LED does not flash at open (the HAL's `config` gets the
  initial level).
- **Bias is taken from the board.** The program asks for `InputPullUp`,
  as tui does. For an alias, the HAL uses the alias's bias instead
  (Whisplay: none, because the HAT has an external pull-down). A raw pin
  gets exactly the mode asked for.
- `gpio.Edge.Pin` carries the number the program opened (the alias), so
  `tui.Event`'s `m.Pin == k.PinA` keeps working.
- Opening pin 17 and `ButtonA` at the same time is Busy, because they are
  the same line.
- **ESP32 tables**: StickS3 `ButtonA → 11`, `ButtonB → 12` (active low,
  pull-up). The Cardputer ADV has `ButtonA → 0` (the G0 button) and no
  B. Neither has LED aliases unless the board has one.
- **tui**: `tui.ButtonA`/`ButtonB` become `gpio.ButtonA`/`gpio.ButtonB`,
  and the examples that pass them need no edit. For one release,
  `OpenKeys` falls back to pins 11/12 when the alias open fails with
  Busy (an old StickS3 firmware refuses pin 1000 as Busy), so a new
  image still works on old firmware.
- **One button.** The Whisplay has only button A. `OpenKeys` accepts a
  missing B (NotFound) and runs in one-button mode: short press is
  `KeyDown` (next), a press of at least `LongPressMs` (600 ms) is
  `KeyEnter`, and one of at least 1500 ms is `KeyEsc` (section 20, Q3).
  With two buttons nothing changes.

The acceptance program uses `tui.OpenKeys(tui.Buttons{A: tui.ButtonA,
B: tui.ButtonB})` and `gpio.LedRed`/`LedGreen`/`LedBlue`, which is the
same source a StickS3 build would use.

## 7. The Linux board runtime

### 7.1 Process shape

`gogo-server --board PROFILE` (or `--board-file FILE`) is local mode, one
domain, with the board's `ServerLocalPorts`
(`platform/linux/board_local.c`) in place of `server_local_ports`. It
accepts the local-mode flags (`--fs-root`, `--memory` and so on) and
refuses `--screen` and `--key` unless `--simulate` is given. `--board`
with `--peer-config` is refused for now (section 20, Q9). The flag exists
only in Linux builds, except `--simulate`, which works everywhere.

Driver list for `rpi-whisplay`: `gpio` (v2 HAL), `screen` (ST7789), `i2c`
and `spi` (runtime/bus over the Linux HALs). `/flash` is the existing
`--fs` / `--fs-root` mount (default `/var/lib/gogo/flash` in service
mode, section 11).

**Wait loop.** Local mode waits on one descriptor (`poll_fd`). The board
platform returns an **epoll fd** that holds every open gpio line
request's fd and, with `--simulate` or a terminal, the input fd.
`readable()` drains it on the domain thread. Pool completions
(`i2c`/`spi`) already wake the domain through the runtime's own path, as
`resolve` does. This keeps `ServerLocalPorts` unchanged: an epoll fd is a
pollable descriptor. On a platform without epoll, the hook would need a
small fd list, but `platform/linux` is Linux only.

**Console.** `println` goes to stdout (the journal under systemd), as in
local mode today, and also to the LCD console while the screen port is
closed (section 10.3), as on the ESP32. Under `--control` (section 11)
it also goes to attached `gogo monitor` clients.

**Program end.** Without `--control`, the process exits with the
program, as local mode does now. With `--control` (service mode), it
behaves like the board firmware: it prints `gogo: vm exited`, keeps the
console and screen, and waits for a new image or a restart.

### 7.2 Model and header detection

At start, the platform:

1. reads `/proc/device-tree/model` and `compatible` and records the
   model;
2. opens each `/dev/gpiochip*` and reads its label
   (`GPIO_GET_CHIPINFO_IOCTL`). It picks the chip whose label is in the
   base profile's list (`pinctrl-rp1`, `pinctrl-bcm2711`,
   `pinctrl-bcm2835`) and checks that lines 0-27 are named `GPIO0`..
   `GPIO27`. If no chip matches, `gogo-server` refuses to start with the
   labels it found. Symlinks such as `gpiochip4` are skipped;
3. checks `/dev/spidevB.C` and `/dev/i2c-N` for each device and bus the
   profile allows. A missing one is an error at start for a screen's SPI
   device (with a hint to enable `dtparam=spi=on`) and a warning for the
   others, which `port.Open` then refuses with NotFound;
4. reads `/sys/module/spidev/parameters/bufsiz` (the per-message cap).

## 8. GPIO over the gpiochip v2 uAPI

**No libgpiod.** The v2 uAPI is a stable kernel ABI (Linux 5.10 and
later) and the backend needs six ioctls: `GPIO_GET_CHIPINFO_IOCTL`,
`GPIO_V2_GET_LINEINFO_IOCTL`, `GPIO_V2_GET_LINE_IOCTL`,
`GPIO_V2_LINE_SET_CONFIG_IOCTL`, `GPIO_V2_LINE_GET_VALUES_IOCTL` and
`GPIO_V2_LINE_SET_VALUES_IOCTL`, plus `read()` of
`gpio_v2_line_event`. libgpiod would add a run-time dependency to a
release binary that now links only glibc, and its 1.x/2.x API split is
exactly the compatibility code the Whisplay Python library carries. The
header is `<linux/gpio.h>` from the build's kernel headers (Ubuntu
22.04's cross toolchain has 5.15, which includes v2).

**Line requests.** There is one request per open pin, with 1 line and
consumer `"gogo"`. `config` maps the modes as follows:

| gogo mode | v2 flags |
|---|---|
| Output | `OUTPUT`, with an `OUTPUT_VALUES` attribute holding the initial level (after the alias's inversion) |
| Input | `INPUT` + `BIAS_DISABLED` |
| InputPullUp / InputPullDown | `INPUT` + `BIAS_PULL_UP` / `BIAS_PULL_DOWN` (an alias's bias replaces it) |
| any input with `watch` | adds `EDGE_RISING | EDGE_FALLING` (both, as the ESP32's ANYEDGE; the shared code matches the edge) |

Kernel `ACTIVE_LOW` is not used, because inversion is the shared
driver's (section 6). `write` and `read` are `SET_VALUES` and
`GET_VALUES` on the request fd. Neither call sleeps. `release` changes
an output line to an input (`SET_CONFIG`) and then closes the fd. This
matches the ESP32's `gpio_reset_pin`, so an LED does not stay lit after
its port closes. Before closing, `release` removes the fd from the epoll
set.

**Refusals.** A reserved line (profile mask, 28 lines, `npins = 28`) is
Busy without touching the kernel, as on the ESP32. A line another
process holds makes `GET_LINE` fail with `EBUSY`, which becomes Busy.
The backend logs the holder once on stderr (from `GET_LINEINFO`'s
consumer, for example `gpio: line 22 is held by "whisplay"`), so the
`whisplay-status` case explains itself.

**Edge events into the poll loop.** Each watched request's fd is in the
domain's epoll set. `readable()` reads events (non-blocking) and calls
`gpio_edge(hal, pin, level, ms)`. The level comes from the event id
(rising gives 1, falling gives 0, then the alias inversion). The time is
the event's `timestamp_ns` (CLOCK_MONOTONIC by default) converted to
`platform_now_ms`'s base, so the bounce filter sees kernel timestamps,
not the time the domain got around to reading. Because `gpio_edge` and
`release` both run on the domain thread, the "no edge during release"
rule holds by construction (better than the ESP32, which needs the ISR
on the VM's core). If the kernel queue overflows (default 16 events per
line), the event `line_seqno` has a gap. The backend then reads the
current value and, if it differs from the last delivered level, calls
`gpio_edge` with it, so the program's last view is never stale.

**Debounce: ours, not the kernel's.** The kernel's
`GPIO_V2_LINE_ATTR_ID_DEBOUNCE` is not set. The shared driver's bounce
filter and port debounce (20 ms default, `DebounceMs`) apply exactly as
on the ESP32 (`raw_edges = false`). Reasons:

- identical semantics on every board is the point;
- on RP1 the kernel debounce is gpiolib's software timer anyway, with no
  hardware gain;
- the kernel version suppresses both edges in its own way, which would
  change the single-edge filter's behaviour.

A profile could opt into kernel debounce later if a noisy HAT needs it.

`live` is NULL (always live), as on the ESP32.

## 9. `gogo/i2c` and `gogo/spi`

### 9.1 Shape

Both are **library packages over `port.Host` and `port.Post`**, as
`gogo/ble` and `gogo/resolve` are, with driver names `i2c` and `spi`
(`PORT_NAME_I2C`, `PORT_NAME_SPI` in `runtime/vm/port_names.h`, firmware
table, `tests/portnames_test.go`). They add no reserved type and no VM
change.

There are two levels:

- **The port protocol** (raw, asynchronous). It suits a program that
  wants its own event loop, as the screen port does.
- **The library API** (synchronous calls). `i2c.Open` spawns a small
  driver actor that owns the port. Each call is an `actor.Call` to it, so
  the caller's mailbox is never touched (the `resolve` pattern, with a
  long-lived helper instead of one per call). The driver actor is linked
  to the opener and closes the port when the opener exits.

### 9.2 Configuration

```go
package i2c
type Config struct {
	Bus int // the board's bus number (on a Pi: N of /dev/i2c-N; must be in the profile)
	Hz  int // the fastest the devices allow; 0: the board's default
	SDA, SCL int // ESP32 only: pins for a bus the board does not name; -1 (default) elsewhere
}

package spi
type Config struct {
	Bus, Device int // a Pi: /dev/spidevBus.Device; on an ESP32 the board's numbering
	Mode        int // 0..3 (CPOL, CPHA)
	Hz          int // clock; 0: 1 MHz
	Bits        int // word size; 0 means 8 (only 8 in phase 4)
	LSBFirst    bool
	MOSI, MISO, SCLK, CS int // ESP32 only, -1 elsewhere
}
```

On the wire, `port.Host{Arg: 1 (format), Data: the fields, little-endian
int32 each}`. The format number lets fields be appended later.

- **Linux I2C `Hz`**: user space cannot set the I2C rate (it is
  `dtparam=i2c_arm_baudrate`). `Hz` is therefore a maximum: open is
  refused (BadArg) when the bus's configured rate (`clock-frequency` in
  the bus's device tree node) is faster. On the ESP32 it sets the rate.
- **Linux SPI** sets mode, speed, bits and bit order per transfer
  (`spi_ioc_transfer.speed_hz`, `SPI_IOC_WR_MODE32` at open).
- **Ownership**: one `spi` port per device per process (a second is
  Busy). Across processes, spidev does not lock, so the backend takes
  `flock(LOCK_EX|LOCK_NB)` on the device fd. That catches a second gogo
  but not Python, and is documented. Several `i2c` ports on one bus are
  allowed, because the kernel serialises `I2C_RDWR` transactions.
- **Board reservations**: a device the profile reserves (Whisplay's
  `0.0`) is Busy at open. An I2C address the profile reserves (`1:0x1a`)
  is refused per transaction with Busy, because `I2C_RDWR` bypasses the
  kernel's own address-in-use check.

### 9.3 Transactions

A command is `port.Post{Kind: timeoutMs (1..60000), Data: segments}`,
from the owner only. The reply is `port.Post{From: port, Kind: code,
Data: the bytes read}`. There is **one transaction in flight per port**.
A second gets an immediate Busy reply, as `resolve` does. Order is
therefore trivially kept, and a program that wants parallel transfers on
different devices opens more ports.

- **I2C segment**: `addr u16` (7-bit; bit 15 means 10-bit), `flags u8`
  (`Read`, `NoStart`, `IgnoreNak`, mapped to `I2C_M_*` where the adapter
  supports them, otherwise Unsupported), `len u16`, and then the write
  bytes for a write. This allows up to 8 segments, so write-then-read
  with a repeated start is one transaction (`I2C_RDWR`). At open the
  backend checks `I2C_FUNCS` for `I2C_FUNC_I2C`. An SMBus-only adapter is
  Unsupported in this design (SMBus emulation is later).
- **SPI segment**: `len u16`, `flags u8` (`Read`: keep the bytes
  received; `KeepCS`: `cs_change` between segments; `NoTx`: send zeros),
  `delay_us u16`, and then the tx bytes unless `NoTx`. Up to 8 segments
  go into one `SPI_IOC_MESSAGE(n)`. The reply holds the received bytes of
  the `Read` segments, concatenated.

Library calls (package functions, as in tui, until the subset has
methods on these types):

```go
b, err := i2c.Open(i2c.Config{Bus: 1})
v, err := i2c.ReadReg(b, 0x44, 0xFD, 6)           // write reg, repeated start, read 6
err = i2c.WriteReg(b, 0x3c, 0x00, bytes.Of(0xAF))
out, err := i2c.Transfer(b, []i2c.Msg{{Addr: a, Write: w}, {Addr: a, Read: 2}})
d, err := spi.Open(spi.Config{Bus: 0, Device: 1, Mode: 0, Hz: 8000000})
rx, err := spi.Exchange(d, tx)                     // full duplex, len(rx) == len(tx)
err = spi.Write(d, data)                           // chunked above the transfer cap (CS toggles between chunks)
i2c.Close(b); spi.Close(d)
```

### 9.4 Sync vs async: the blocking pool

Linux `ioctl(I2C_RDWR)` and `ioctl(SPI_IOC_MESSAGE)` block, usually for
microseconds to a few milliseconds, but up to the adapter's timeout
(about a second) on a stuck bus or with clock stretching. On the server,
nothing that can block runs on a domain thread. So:

- The port's command handler (domain thread) checks and decodes the
  request, applies the reservations, copies it into a **blocking-pool
  task** (new ops `SERVER_I2C_OP` and `SERVER_SPI_OP`; input is the
  segments, output capacity is the read length), and records (port
  index, incarnation, task id, deadline) in the same kind of owner-only
  table `resolve` uses.
- A pool thread opens no files. The device fd, opened at port open,
  belongs to the task through a reference count, so a close while the
  ioctl runs does not free it under the thread. This is the `VfsFile`
  rule from the async-fs design. The thread runs the ioctl and writes the
  bytes read into the task.
- The owner takes the completion, checks the client generation and the
  port incarnation, and posts the reply. At the deadline it cancels the
  task and replies Timeout. A transfer already in the kernel cannot be
  interrupted, so the port stays Busy until the ioctl returns and the
  late result is dropped and counted (the pool's terminal rule).
- Pool bounds (threads, queue, bytes, per-client tasks) apply unchanged.
  A request is at most `transfer cap + 8 x 6 header bytes`.

This is the GOGO_FS_ASYNC idea applied at the port level, where it is
simpler: a port is already asynchronous (command, then event), so
nothing parks in the VM.

### 9.5 Errors and limits

| Code | When |
|---|---|
| NotFound | open: no such bus or device on this board (or the driver is absent); transaction: the address was not acknowledged (`ENXIO`/`EREMOTEIO`: Linux adapters do not reliably tell an address NACK from a data NACK, so both mean "no device answered") |
| BadArg | malformed segments, bad mode or bits, `Hz` below the bus's rate (I2C, Linux), ESP32-only fields on Linux, a timeout outside 1..60000 |
| Busy | reserved device or address, a transaction already in flight, the device held by another gogo, arbitration lost (`EAGAIN`), the pool or this domain's share of it full |
| Overflow | a transaction above the transfer cap |
| Timeout | the deadline passed |
| IO | any other bus failure |
| NoMemory | the reply does not fit the owner's quota, or the pool's byte budget refused the task |
| Unsupported | an I2C flag the adapter lacks; an SMBus-only adapter |
| Closed | a command from a non-owner |

Limits, with platform defaults and a configurable cap:

| Limit | Pi default | Hard ceiling | Configured by |
|---|---|---|---|
| bytes per transaction (sum of segments) | spidev `bufsiz` (4096 here) for SPI, 4096 for I2C | 65535 (u16 length) | `--limit bus-transfer-bytes=N`, profile `[vm]` |
| segments per transaction | 8 | 42 (`I2C_RDWR_IOCTL_MAX_MSGS`) | fixed in phase 4 |
| transactions in flight per port | 1 | 1 | fixed |
| open ports | `--max-ports` | (VM) | existing |

`spi.Write` splits larger data into several transactions. CS rises
between them, and the docs say so. A device that needs one long CS-low
burst needs `bufsiz` raised (`spidev.bufsiz=` on the kernel command
line), which the book explains.

### 9.6 What an ESP32 backend needs (later phase)

The shared part, `runtime/bus/i2c.c` and `spi.c`, holds the protocol
decoding, segment checks, reservations, the in-flight rule and the reply
building, over a HAL:

```c
typedef struct BusHal {
    void *ctx;
    int  (*open)(void *ctx, int kind, const int32_t *cfg, uint32_t n, void **dev);   /* 0 or GOGO_E_* */
    int  (*submit)(void *ctx, void *dev, const BusReq *req);  /* start; completion later */
    bool (*take)(void *ctx, BusDone *out);                    /* VM thread: a finished request */
    void (*close)(void *ctx, void *dev);                      /* may wait for an in-flight one */
} BusHal;
```

The server implements `submit`/`take` with the blocking pool. An ESP32
implementation needs:

- **Kconfig and table**: `CONFIG_GOGO_I2C` and `CONFIG_GOGO_SPI`, rows in
  `fwFeatures` (`provides: i2c` / `spi`), `HAS_I2C_EXT` / `HAS_SPI_EXT`
  in `board.h`, and the off state is "absent hardware" (open is
  NotFound).
- **Buses and pins**: board-named buses in `board.h` (the Grove / header
  ports' pins, from M5Stack's docs at implementation time), plus the
  `SDA/SCL` and `MOSI/MISO/SCLK/CS` config fields for a bus the board
  does not name. IDF's `i2c_master` bus and device API, and `spi_master`
  on a free host. The StickS3's SPI2 is free; on the Cardputer ADV, SPI2
  is the SD card's, so the port adds a device on the same host (IDF
  arbitrates the bus between devices).
- **Shared internal I2C bus** (`i2c_bus.c`): the port may use the board's
  own bus only with that bus's lock, and with the addresses the board
  uses reserved (StickS3: M5PM1 0x6E, BMI270 0x68/0x69, ES8311 0x18;
  Cardputer: TCA8418 0x34, ES8311 0x18).
- **A pin-claim table** shared by `gpio`, `i2c` and `spi` in
  `runtime/gpio`, because nothing like the Linux kernel stops a gpio
  open on a pin an SPI port holds, and the reverse. Both directions are
  Busy.
- **Off the VM task**: short transfers may complete inside `submit` (the
  completion is still delivered through `take`, so the protocol is
  unchanged). Long ones go to the I/O helper of the board async design
  once it is on main. The HAL contract is asynchronous from the start, so
  this needs no change visible to programs.
- **DMA-capable buffers** for SPI in internal RAM, sized by the transfer
  cap (default 4092 on the ESP32), counted in the RAM budget the async
  design keeps.

## 10. Screen: ST7789 over spidev

### 10.1 Driver

`platform/linux/st7789_spidev.c` implements the existing `ScreenHw`
(`open`, `present`, `close`) from the profile's `[screen]` section:

- **Owned lines**: at server start it opens `/dev/spidevB.C` (mode 0,
  profile `hz`) and requests DC, RST and the backlight as v2 output lines
  that the server holds for its whole life. These are reserved in the
  profile, so `gpio` refuses them. It resets the panel (RST high, low
  100 ms, high, 120 ms), sends the named init table (section 3; the table
  lives next to the ESP32's in a shared `runtime/screen/st7789_init.h` so
  both drivers read init sequences from one place), and turns the
  backlight on.
- **Rendering**: the same `screen_render_row` as the ESP32, into a band
  of one cell row (240 x 12 RGB565, byte-swapped to big-endian). Each
  band is a CASET/RASET window (with the profile `offset` and `margin`
  applied) and a RAMWR. The data goes out in chunks of at most `bufsiz`
  bytes, so a 5760-byte band takes two ioctls. DC switches between
  command and data through the held line.
- **Font**: the CJK font blob (`gogo12.font`) is embedded in the Linux
  server build (size does not matter there). An ASCII-only build is
  possible as on the ESP32.

### 10.2 Frame pacing and threads

The ESP32's structure carries over with a pthread in place of the render
task:

- `present` runs on the domain thread. It copies the dirty rows of the
  grid into a shared snapshot under a mutex (a few microseconds per row)
  and signals the render thread. It never waits for SPI.
- The **render thread** sleeps until signalled. It takes the dirty mask
  and copies one row at a time under the mutex, renders and sends outside
  it, and starts at most one frame per **20 ms** (`frame_ms` in the
  profile; 50 ms on the ESP32). A stream of `Out`s coalesces into few
  frames, and a frame never blocks the VM. A full 22-row repaint is
  about 127 KB, which takes about 20 ms at the 50-60 MHz the controller
  likely reaches. Phase 3 measures it.
- The screen port's `Done` semantics are unchanged: `Done` means
  "applied to the grid", not "on the glass", as on the ESP32.

### 10.3 Console on the LCD

As on the ESP32, the LCD shows the text console whenever the `screen`
port is closed, and the console comes back whole when it closes. The
console grid is `CONSOLE_COLS x CONSOLE_ROWS`, fixed at 40x11 today.
`CONSOLE_ROWS` becomes a build-time define, and the Linux build uses the
profile grid's row count (22), still a constant per build. With a
profile whose grid differs from the build's, the console draws only the
top rows. The ESP32 build is unchanged.

### 10.4 Grid size

At 6x12 cells, 240x280 gives 40x23 (276 px). The rounded corners (about
20 px radius) clip parts of the corner cells. **Recommendation: 40x22,
with 8 px margins at top and bottom.** The clip then cuts at most about
4 px of the four corner characters. `Config{0,0}` gives 40x22, and
`max` is 40x22. Programs and tui already adapt to the size `Chunk`,
because 40x11 is only the ESP32 boards' size.

### 10.5 Backlight

On at start and off when `gogo-server` stops (and the panel gets SLPIN),
so a stopped service leaves a dark screen. The Python library left it
lit. Brightness (PWM) is out of scope. GPIO22 has no hardware PWM on the
Pi 5 (RP1's PWM pins are 12, 13, 18 and 19), and soft PWM costs a thread
waking 1000 times a second. A later `backlight` level could come with a
PWM design.

### 10.6 Why not the kernel's mipi-dbi / fbdev

**Decision: userspace spidev**, for these reasons:

- **Configuration and ownership.** `panel-mipi-dbi-spi` needs a
  `dtoverlay=mipi-dbi-spi,...` line, a firmware init blob in
  `/lib/firmware`, and a reboot. That means root changes to the owner's
  boot config for every HAT. The HAT description would be split between
  device tree and the gogo profile. The owner already chose the
  userspace route for this HAT.
- **One description, one driver.** The profile alone describes the HAT.
  The ST7789 init tables and the row renderer are shared with the ESP32
  driver, and `gogo-server --simulate` follows the same code up to the
  SPI write.
- **Console handover and pacing** stay ours: the same dirty-row model as
  the ESP32, with no DRM dirty-fb ioctls and no fbcon fighting over the
  panel.
- **Cost**: CPU for rendering and SPI from userspace. Measured in Python
  at 17 ms per full frame. C with dirty rows only is well within budget.

The kernel route stays open as **a second screen driver, `fbdev`**, for
displays that only have kernel drivers (HDMI, DSI, SPI panels with
overlays): `driver = "fbdev"` with `device = "/dev/fb0"` in a profile.
It is a follow-up, not part of this design.

## 11. Deployment and the development loop

### 11.1 The connection: `port = "ssh://..."`

`gogo.toml`'s `port` (today a serial device) also accepts
`ssh://[user@]host[:port]`, for example `port = "ssh://pi5-whisplay"`.
It is also set with `-port`. ssh does the authentication: no new daemon,
no TCP listener, no new keys. gogo runs the system `ssh` binary, so
`~/.ssh/config` aliases (`pi5-whisplay` with its `IdentityFile`) work.

### 11.2 Phase 2 loop: foreground over ssh

`gogo run --target rpi-whisplay` with an `ssh://` port:

1. builds the image;
2. copies it with `ssh host 'cat > ~/.cache/gogo/run.ggb'` (one
   connection, no scp dependency);
3. runs `ssh -t host gogo-server --board rpi-whisplay --fs-root
   ~/.local/share/gogo ~/.cache/gogo/run.ggb`, streaming the output;
4. Ctrl-C ends the remote program (the ssh `-t` hang-up), and the exit
   status is the program's.

This needs only `gogo-server` on the Pi. It is the shortest path to
acceptance.

### 11.3 Phase 5: the service, and board tooling over ssh

**systemd unit** `/etc/systemd/system/gogo.service` (installed by `gogo
setup`):

```ini
[Unit]
Description=gogo board runtime
After=local-fs.target
[Service]
User=gogo
Group=gogo
SupplementaryGroups=gpio spi i2c
StateDirectory=gogo
RuntimeDirectory=gogo
ExecStart=/usr/local/bin/gogo-server --board rpi-whisplay --fs-root /var/lib/gogo \
          --control /run/gogo/control.sock /var/lib/gogo/boot.ggb
Restart=on-failure
ProtectSystem=strict
ProtectHome=yes
NoNewPrivileges=yes
PrivateTmp=yes
DevicePolicy=closed
DeviceAllow=char-gpiochip rw
DeviceAllow=char-spidev rw
DeviceAllow=char-i2c rw
[Install]
WantedBy=multi-user.target
```

**The control socket** (`--control PATH`, mode 0660, group `gogo`)
speaks the **same framing the ESP32 console speaks**: console text,
plus `\x02gogo-config` frames for `info`, `config get/set/list/rm`,
`push/data/end/abort` and `stats`. It adds two frames, `run` (install
the pushed image as the boot image and restart the domain) and `reset`
(restart the domain). `gogo-server attach [PATH]` connects stdio to the
socket. For an `ssh://` port, the CLI's `boardConn` is `ssh host
gogo-server attach`, an `io.ReadWriteCloser` like a serial port. As a
result:

| Command | On a Pi (service mode) |
|---|---|
| `gogo run` | push to the boot image (`run` frame), then monitor until `gogo: vm exited` or Ctrl-C (as `run_board.go`) |
| `gogo flash` | push and `run`, without monitoring |
| `gogo monitor` | attach: the console stream |
| `gogo push app.ggb /flash/x.ggb` | the push frames, atomic rename and CRC, as on the board; `code.Load` finds the file (hot load works unchanged) |
| `gogo config ...` | the domain's config file `/var/lib/gogo/config`, which `sys.Config` reads |
| `gogo device info` | firmware becomes server version, profile name and hash, model, kernel, header chip, VM limits, requirement names |
| `gogo device stats` | the domain's and pool's counters |
| `gogo device format-flash` | empties `/var/lib/gogo/flash` (asks first) |
| `gogo device scan` | Unsupported (Wi-Fi belongs to the OS) |

`gogo run` uses the service when `attach` answers, and otherwise falls
back to the phase 2 foreground run. When the service holds the hardware,
the foreground run would fail with Busy lines, so it is never tried in
that case.

**Who may attach**: members of group `gogo`. `gogo setup` adds the ssh
user to it. Ownership is by Unix permissions, so the security of the
whole loop is ssh's.

### 11.4 `gogo setup --target rpi-whisplay -port ssh://host`

Each step says what it does. Steps that write ask first (`-yes` skips
the questions), and `-dry-run` prints the commands:

1. Checks for aarch64, glibc ≥ 2.35, kernel ≥ 5.10, the header chip, the
   `gpio`/`spi`/`i2c` groups, and `dtparam=spi=on` / `i2c_arm=on`. It
   never edits `config.txt` and never reboots. It prints the line and the
   reboot as a step for the user.
2. Downloads `gogo-server-linux-arm64` from the release (checked against
   SHA256SUMS), the same release the board firmware comes from, and
   installs it as `/usr/local/bin/gogo-server` (sudo, after asking).
3. Creates the `gogo` user and group, adds the ssh user to `gogo`,
   installs the unit, copies a custom profile to `/etc/gogo/board.toml`
   when there is one, and enables and starts the service. It asks before
   stopping a service that holds the HAT's lines (it names it, for
   example `whisplay-status`).
4. Runs a first program (the Whisplay demo of section 17) and shows its
   output.

### 11.5 Boot image and `code.Install`

The service boots `/var/lib/gogo/boot.ggb` when it exists. Otherwise it
shows `gogo: no program` on the console and waits, as a fresh board
does. `code.Install` writes `/var/lib/gogo/next.ggb` (atomic rename),
and `--control` swaps it in at the next restart, the Pi's equivalent of
the ESP32's spare slot. This is phase 5 (section 20, Q12).

## 12. What stays absent on the Pi

A profile's derived set never contains these, so using them is a build
error naming the target, and a load error naming the requirement:

| Name | Why |
|---|---|
| `kbd` | no keyboard on the HATs in scope; a USB keyboard through evdev is a possible later driver |
| `power` | no battery gauge (a PiSugar battery board would be a separate I2C driver and profile) |
| `imu`, `ir_tx`, `ir_rx` | not on the Whisplay |
| `mic`, `speaker` | the WM8960 is on the HAT but needs its kernel driver and ALSA; later, through ALSA |
| `netif`, `udp`, `tls`, `node` | the board network stack (lwIP, the board TLS port, the v1 node port) is not on any server target; the Pi has the host's `tcp`/`tcp_listen` and `gogo/peer` instead |
| `ble` | the board's NimBLE peripheral; Linux BlueZ is a separate design |
| `/sd` | no card the program owns; a profile or `--fs` may map a directory later |

## 13. Permissions and running as a normal user

- Raspberry Pi OS creates groups `gpio`, `spi` and `i2c` and udev rules
  that give the device nodes to them (confirmed on the Pi). `gogo-server`
  needs no root and no capabilities. It never touches `/dev/mem`,
  `/sys/class/gpio` or pinctrl.
- The phase 2 foreground run uses the ssh user's groups. Phase 5's
  service runs as `gogo` with `SupplementaryGroups=gpio spi i2c` and the
  device allow-list above.
- On missing access (`EACCES`), the error names the device and the
  group: `gpio: /dev/gpiochip0: permission denied (add the user to group
  gpio)`. `gogo setup` checks for this first.
- Real-time scheduling is not needed: edges are timestamped by the
  kernel (section 8), so debounce timing does not depend on when the
  domain wakes.

## 14. VM size impact

- **VM core (`runtime/vm`)**: no change. The new port names are macros in
  `port_names.h`, and `PORT_RESERVED_NAMES` is used by `runtime/embed`,
  not the core. i2c and spi use existing reserved types. The record row
  after phase 4 should show the same bytes.
- **ESP32 firmware outside the core**: the gpio aliases add the alias
  lookup and the inversion XOR to `runtime/gpio` (estimated under 200
  bytes) and a few table entries per board. `runtime/bus` is built only
  with `GOGO_I2C`/`GOGO_SPI` (later phase).
- **Images**: `gogo/i2c` and `gogo/spi` are libraries compiled only into
  images that import them. tui's one-button mode adds a few branches to
  `tui.Event`.
- **Server**: `platform/linux` and the embedded font add perhaps
  300-500 KB to the Linux binary. That is reported but has no budget.

Each phase reports `make vmsize` as usual.

## 15. Risks

- **Pi 5 SPI clock**: the panel takes 62.5 MHz writes in practice, but
  the RP1 divider may give less. Frame time is measured in phase 3, and
  a 20 ms pacing floor hides it.
- **Different HAT revisions**: the backlight is active low on this HAT.
  The vendor code has a simple on/off mode for the original Pi Zero. The
  profile covers both.
- **Lines held by other software** (the owner's `whisplay-status`
  service). These are reported clearly (section 8), and `gogo setup`
  offers to stop the service.
- **ssh loop latency**: one ssh connection per `gogo` command adds about
  100-300 ms. `ControlMaster` in the user's ssh config removes it, and
  the book says so.

## 16. Test plan

**Host-side, in CI (no Pi):**

- `runtime/gpio/test`: aliases (resolve, NotFound for a missing one, Busy
  for alias plus raw pin, inversion of write, read and edges, initial
  level, bias override), on the existing test HAL.
- `platform/linux/test` (Linux CI only): the gpio v2 HAL over a **fake
  kernel**. The backend calls `open`/`ioctl`/`read`/`close` through a
  small `LinuxIo` table, and the fake models a chip (labels, line info,
  requests, EBUSY, event queues with seqno gaps). The tests cover
  request flags per mode, releasing an output to an input, edge reading
  with kernel timestamps and overflow resync, and the EACCES/EBUSY
  messages. An optional `make test-gpio-sim`, for a Linux machine with
  root, runs the same tests against the kernel's `gpio-sim` module.
- `runtime/bus/test`: protocol decode, segment limits, reservations, one
  in flight, Busy, Timeout with a late result, Overflow, error mapping,
  over a fake `BusHal`. The server pool path is tested in
  `runtime/server/test` like `resolve` (cancel, deadline, port closed
  mid-transfer, fd reference count). Optional `make test-i2c-stub` uses
  the kernel `i2c-stub` module.
- ST7789: a fake spidev records the stream. Golden tests check the init
  sequence, the window commands with offset and margin, chunking at
  `bufsiz`, and a rendered band's checksum for a known grid.
- Go: `target_test.go` (names, kinds, identity, derived provides per
  profile, error text); profile parsing, including inheritance and the
  rule that a HAT cannot unreserve; a Go-vs-C test that the derived
  requirement set equals what `gogo-server --board P --simulate
  --provides` prints for each built-in profile; `boardConn` over a fake
  `ssh` runner; and the `port = "ssh://..."` parsing.
- End to end, simulated: `gogo-server --board rpi-whisplay --simulate`
  runs the Whisplay demo and the tui examples with scripted `--key`
  input (button A short and long presses), checks the console and the
  `text`-mode screen output, and checks a refused image (`kbd`) at build
  and at load.
- `lib/tui` host tests for one-button mode.

**On the Pi (acceptance, owner-run, `tools/rpi-acceptance.sh`):**

Prerequisites: stop `whisplay-status`; `gogo-server` (phase build) in
`~/.local/bin`.

1. `gogo run --target rpi-whisplay -port ssh://pi5-whisplay
   examples/whisplay`.
2. **Screen**: the program opens `screen` and draws a coloured title, the
   grid size and a counter. The program also prints the grid size on the
   console. Pass: text is readable, upright, and not cut off at the
   edges (owner's eye).
3. **Button**: through `tui.OpenKeys`, short press, long press and very
   long press. The screen shows `Down`, `Enter` and `Esc` and the console
   prints them. Pass: each press gives exactly one key (no bounce
   doubles) within about 50 ms.
4. **LED**: the program cycles red, green, blue, white and off through
   `gpio.LedRed`/`Green`/`Blue`, one per button press. Pass: colours
   match, and off is fully off.
5. **Refusals**: opening pin 22 (backlight) prints Busy; opening
   `gpio.ButtonB` prints NotFound.
6. Ctrl-C: the screen goes dark and the LED goes off.
7. Phase 4 adds: `i2c.Open(Bus 1)` and a scan of 0x08-0x77 lists 0x1a as
   reserved. `spi.Open(0,1)` with MOSI-MISO looped by a jumper (if the
   owner fits one) echoes data. Otherwise the open and transfer simply
   succeed with zeros read.
8. Phase 5 adds: `gogo setup`, a reboot, and the demo starts by itself;
   `gogo push` plus `code.Load` hot load; `gogo monitor`.

## 17. Docs and book

Every phase lands with its documentation (owner rule: no feature without
its book, FAQ, design, known-issues and README updates). All
user-facing text is in English.

| Phase | Must update |
|---|---|
| 1: profiles, targets, aliases, simulation | **Book ch. 2** (2.5 "Targets": the `rpi` targets; how a Pi program runs on a computer, `--simulate`); **ch. 7** (7.2 GPIO: board line aliases, logical polarity, "Which pins": per-board alias table); **ch. 12** toolchain reference (`--target` list, `gogo.toml` `board =`, `gogo-server --board/--board-file/--simulate`, `gogo help target` text); **ch. 19** (19.4 "Keys on both boards" becomes "Keys on every board": aliases, one-button mode); **docs/design.md** 5.4 Ports (aliases), 5.9 toolchain (target kinds, profiles), 5.11.1 platform layer (profiles as data); **docs/known-issues.md** (new "Raspberry Pi" section: simulation only so far; tui fallback to pins 11/12 for one release; breaking-change note if any); **docs/FAQ.md** ("Can I run gogo on a Raspberry Pi?", "Why is the Pi target wide?"); **README.md** boards table (Raspberry Pi + Whisplay, "in progress"); `boards/README.md` (the profile format, reference) |
| 2: gpio v2 backend, board mode, ssh loop | **Book**: new chapter **"25. Raspberry Pi"** (what the Pi target is, models, enabling SPI/I2C, groups, `port = "ssh://"`, first run, the LED and button); ch. 7 (Pi pin numbering is BCM, reserved lines, kernel-held lines are Busy); ch. 11 (11.4 "The two boards" becomes "The boards", with the Pi's console and config file); **known-issues** (no service yet, foreground only; one domain; lines left held by other software; Pi 4 and Zero 2 W untested); **design.md** (platform/linux; gpio v2 and the poll-loop rule); **README** (Pi status, quick start link); `platform/linux/README.md` |
| 3: screen | **ch. 25** (screen size 40x22, corners, backlight, console on the LCD); **ch. 19** (19.6 Limits: per-board grid sizes); ch. 7.5 if it lists peripherals; **known-issues** "Text screen" (no brightness, Pi frame pacing, held SPI device); **design.md** 5.4.9 (second ScreenHw, render thread, why userspace not mipi-dbi); **examples/whisplay** with README (the acceptance program, runnable in `--simulate` too); README boards table updated |
| 4: i2c and spi | New **book chapter "26. I2C and SPI"** (Config, the sync API, the raw port protocol, errors, limits, chunking and CS, reservations, a sensor example); ch. 7 (7.1 port list) and ch. 22 (extending: when to use `gogo/i2c` instead of a C board port); **lib/README.md** (gogo/i2c, gogo/spi: library packages over `port.Host`/`port.Post`); package doc comments; **design.md** (5.4 new section: runtime/bus, BusHal, pool use); **known-issues** (Linux `Hz` is a maximum; SMBus-only adapters unsupported; spidev locks only against other gogos; host target has no i2c/spi); **FAQ** ("talking to a sensor"); `examples/i2cscan` (and an SPI loopback example) |
| 5: service and tooling | **ch. 2** (`gogo setup` for a Pi); **ch. 25** (service, `gogo device|config|push|monitor` over ssh, boot image, hot load and `code.Install`, the `gogo` group, uninstalling); **ch. 11** (device commands per target); **ch. 12** (`--control`, `gogo-server attach`, the `ssh://` port everywhere); **ch. 14** hot loading (the Pi's next-image swap); **ch. 24** (24.6: running board mode under systemd, and how it differs from peer servers); **known-issues** (no Wi-Fi scan; ssh latency and ControlMaster); **README** quick start for a Pi; an install guide section in ch. 25 (steps that `gogo setup` automates, done by hand) |
| 6: ESP32 i2c/spi | ch. 26 (per-board buses and pins, the ESP32-only Config fields); `platform/esp32s3/README.md` (features, pins claimed); known-issues "ESP32-S3 boards"; design.md 5.4.5 feature table |

`site/` follows the book as usual.

## 18. Phases

| Phase | Delivers | Done when |
|---|---|---|
| **1. Profiles and targets** | `boards/` format and parser (Go and C); `rpi` and `rpi-whisplay` profiles; target kinds in `target.go` (wide identity for Pi targets), `checkTarget`, `gogo env`/`help target`; `gogo-server --board/--board-file --simulate` on any OS with the derived driver set; gpio aliases in `runtime/gpio` plus StickS3 and Cardputer tables; tui aliases, fallback and one-button mode | the simulated Whisplay demo runs in CI; a `kbd` program is refused at build and at load; StickS3 examples unchanged on hardware |
| **2. Linux board mode and GPIO** | `platform/linux` (model and header detection, gpio v2 HAL, epoll wait, error messages), `--board` real mode on Linux, `ssh://` port and the foreground `gogo run` | on the Pi: button edges (debounced) and LED colours through aliases; reserved and held lines Busy |
| **3. Screen** | ST7789 spidev driver, shared init tables, render thread and pacing, LCD console, backlight; `examples/whisplay` | **the full owner acceptance** (screen, button, LED) on `pi5-whisplay` |
| **4. `gogo/i2c` and `gogo/spi`** | `runtime/bus`, server pool ops, Linux backends, libraries, simulated fakes, examples | acceptance steps 7; CI suites; VM core unchanged |
| **5. Service and tooling** | `--control`, `gogo-server attach`, frames `run`/`reset`, `boardConn` over ssh, `gogo setup` for Pi targets, systemd unit, boot image, `code.Install` mapping, custom profile install | acceptance step 8; a reboot starts the program by itself |
| **6. ESP32 i2c/spi** (separate design) | `BusHal` on IDF, Kconfig and feature rows, pin claims, I/O helper use | a StickS3 talks to a Grove I2C sensor with the same program as the Pi |

Phase 4 may run in parallel with phase 3 after phase 2. Phase 3 comes
first because it completes the acceptance.

## 19. Follow-ups (out of scope)

- **`gogo-server` as PID 1**: a buildroot image that boots straight into
  board mode (fast boot, read-only root). Profiles and the platform are
  unchanged; only init, mounts and network setup are new.
- `fbdev`/DRM screen driver for kernel-driven displays (section 10.6).
- PWM: backlight brightness and LED colour mixing (a `pwm` port, or a
  duty cycle on gpio outputs). It needs its own design for the ESP32's
  LEDC as well.
- WM8960 audio as `mic`/`speaker` through ALSA.
- A UART port; a USB keyboard as `kbd` through evdev.
- Board hardware in peer mode (bound to one domain).
- Acceptance on Pi 4 and Zero 2 W.

## 20. Open questions, with recommended answers

1. **Target naming: `rpi-whisplay` vs `target = "rpi"` with `hat =
   "whisplay"`.** Recommended: `rpi` plus `rpi-<hat>` target names for
   built-in profiles, and `board = "file"` (with `target = "rpi"`) for
   custom ones. One word on the command line, `gogo help target` lists
   every built-in HAT, and a custom HAT is still possible.
2. **How programs name the board's button and LED.** Recommended: gpio
   aliases (section 6) with logical polarity, buttons reading 0 when
   pressed and LEDs on at 1, rather than a new `buttons` or `led` port.
   This adds no new port or reserved type and reuses the debounce and
   edge code, and tui already speaks gpio.
3. **One-button key mapping.** Recommended: short press `KeyDown`, at
   least 600 ms `KeyEnter`, at least 1500 ms `KeyEsc`. Two-button boards
   are unchanged.
4. **Screen grid on the 240x280 panel.** Recommended: 40x22 with 8 px
   top and bottom margins (section 10.4). The alternative, 40x23 with no
   margin, loses parts of the corner characters.
5. **Wide or compact identity for Pi targets.** Recommended: wide.
   `gogo-server` local mode is wide-only, and it gives the Pi `gogo/peer`.
6. **Should target `host` gain simulated `i2c`/`spi`?** Recommended: no.
   Host stays this computer's runtime. Pi programs are simulated with
   `--board rpi-* --simulate`, which knows the profile's buses.
7. **Linux I2C `Hz`.** Recommended: a maximum, refused if the bus is
   faster (section 9.2). Setting the rate needs a device tree change, and
   gogo never edits the boot config.
8. **Service user.** Recommended: a dedicated `gogo` system user. The
   ssh user joins group `gogo` to attach. Hardware access is then not
   tied to a person's login.
9. **Board ports with `--peer-config` (several domains).** Recommended:
   refused until a follow-up binds the hardware to one named domain.
   Local mode's one-domain rule makes phase 2-5 simple.
10. **Kernel debounce.** Recommended: not used (section 8). A profile
    flag may enable it later for a specific HAT.
11. **`/sd` on the Pi.** Recommended: absent by default. A profile `[fs]`
    entry or `--fs ...:/sd=DIR` may map one later, which then adds `/sd`
    to the derived set.
12. **`code.Install` on the Pi.** Recommended: phase 5 maps it to
    `next.ggb` and a swap at restart (section 11.5). Before phase 5,
    `code.Install` stays as on host.
13. **Console on the LCD by default.** Recommended: yes, as on the ESP32
    boards. The ESP32 treats the screen console as basic I/O.
14. **Profile format.** Recommended: the `gogo.toml` subset (flat
    `key = "value"`, sections), parsed by Go and by a small C parser, with
    built-ins embedded in both binaries. JSON (as `gogo-driver.json`) was
    considered: it is easier to parse in C, but worse to hand-edit for
    HAT authors.
15. **Lines and backlight after the program ends.** Recommended: in
    service mode the console stays lit (board behaviour). On process stop
    the backlight goes off and the panel sleeps. Program-opened outputs
    revert to inputs at port close, as the ESP32 resets them.
16. **`gogo-sim --board rpi-whisplay`.** Recommended: not supported, with
    a message pointing at `gogo-server --board rpi-whisplay --simulate`.
    `gogo-sim` stays the compact boards' simulator.
