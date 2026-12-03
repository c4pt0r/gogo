# 25. Raspberry Pi

A Raspberry Pi with a HAT is board-shaped: it has GPIO, buses, often a
small screen and a button or two. gogo treats it as a board. A program
for the ESP32 boards that uses the button, the LED and the console runs
on the Pi unchanged where the hardware exists. But a Pi runs Linux, so
its runtime is not a firmware image. It is the server runtime of
chapter 24, `gogo-server`, run with a **board profile** that says what
the HAT has.

This chapter covers what the Pi target is, how to set up a Pi, the
development loop over ssh, the button and the LED, and the screen and
console on the HAT's LCD. The tested hardware is a Raspberry Pi 5 with a PiSugar
Whisplay HAT (a 240x280 LCD, one button and an RGB LED).

**Status: in progress.** Programs run on the Pi in the foreground over
ssh, with real GPIO, the `screen` port and the text console on the LCD.
A service that starts at boot, and `gogo monitor`, `gogo push` and
`gogo config` over ssh, come later
([known issues](../known-issues.md#raspberry-pi)).

## 25.1 What the Pi target is

The targets are `rpi` (the bare 40-pin header) and `rpi-<hat>`, one per
built-in HAT profile: `rpi-whisplay`, and `rpi-whisplay-joy` for the
Whisplay Joy variant. Their kind is `linux-board` (`gogo help target`,
chapter 12). Like `host`, they are **server targets**:

- a Pi image is built with the **wide** identity, because `gogo-server`
  runs wide images;
- `gogo/resolve` (real name lookups) and `gogo/peer` build for it, since
  they say `//gogo:targets server`;
- the program runs as **one domain** in a process of its own, as under
  `gogo run` on a computer. `gogo/peer` therefore works only between
  domains of that process: a Pi board does not join a peer cluster yet.

What a program may use comes from the profile (`boards/` in the gogo
source, [boards/README.md](../../boards/README.md)): `gpio` with the HAT's
aliases, `/flash`, TCP sockets, `gogo/resolve`, `gogo/peer` and, when the
HAT has one, `screen`. A program that needs anything else (`kbd`, `/sd`,
audio, the IMU, infrared, Bluetooth, a board's network stack) is refused
at build time with the target named, and at load time with the
requirement named.

## 25.2 Models

| Model | Header gpiochip | Status |
|---|---|---|
| Raspberry Pi 5 | `pinctrl-rp1`, 54 lines | tested |
| Raspberry Pi 4 | `pinctrl-bcm2711`, 58 lines | expected to work, untested |
| Raspberry Pi 3, Zero 2 W | `pinctrl-bcm2835`, 54 lines | expected to work, untested |

At start, `gogo-server` finds the header chip by its **label and line
count**; line names are not looked at (the Pi 4 names its lines by
function). If no chip matches, it refuses to start and lists what it
found. Only 64-bit Raspberry Pi OS (aarch64) is supported, so a Pi 3 or
Zero 2 W needs the 64-bit OS.

Pin numbers are **BCM GPIO numbers**, 0 to 27, as on the Pi's pinout,
not the header's physical pin numbers.

## 25.3 Setting up a Pi

**SPI and I2C.** The HAT's screen is on SPI0. Enable SPI (and I2C, for
later) in `/boot/firmware/config.txt` and reboot:

```text
dtparam=spi=on
dtparam=i2c_arm=on
```

gogo never edits `config.txt` and never reboots the Pi. If the screen's
SPI device is missing, `gogo-server` says so and names this line.

**Groups.** Raspberry Pi OS gives `/dev/gpiochip*`, `/dev/spidev*` and
`/dev/i2c-*` to the groups `gpio`, `spi` and `i2c`. `gogo-server` needs no
root, only these groups:

```sh
sudo usermod -aG gpio,spi,i2c "$USER"
```

A group change takes effect only in a **fresh login**: a new ssh
connection, but not an ssh `ControlMaster` connection that is already
open. Close it (`ssh -O exit HOST`) after changing groups. On missing
access, `gogo-server` names the device and the group, for example
`gpio: /dev/gpiochip0: permission denied (add the user to group gpio,
then log in again)`.

**gogo-server.** For now, install it by hand: copy the release's
`gogo-server-linux-arm64` (a required release asset) to
`~/.local/bin/gogo-server` on the Pi and make it executable, or build it
on the Pi with `make server` (`make server PEER_TLS=0` without OpenSSL's
headers). `gogo setup` for Pi targets is a later step.

**Other programs.** Only one process can hold a GPIO line or drive the
screen. If another program holds the HAT's lines (the Whisplay's own
status screen service, for example), stop it first; otherwise the
program's opens fail with `errors.Busy` and `gogo-server` names the
holder on stderr: `gpio: line 22 is held by "whisplay"`.

## 25.4 Running a program: `port = "ssh://"`

The project's `gogo.toml` names the target and the Pi:

```toml
target = "rpi-whisplay"
port   = "ssh://pi5"            # or ssh://user@host:port
```

`-port ssh://HOST` gives it for one command. gogo runs your system's
`ssh`, so the aliases, keys and options of `~/.ssh/config` apply; gogo
installs nothing on the Pi and listens on nothing. The port can only
name a host: ssh options belong in `~/.ssh/config`. A user or host
starting with `-`, or containing spaces, quotes or shell characters, is
refused, and gogo passes `--` before the host, so a `gogo.toml` from
someone else's repository cannot slip an option such as
`-oProxyCommand=...` into your ssh.

```sh
gogo run app
```

builds the image, then makes three ssh connections:

1. **It finds `gogo-server` on the Pi.** A non-interactive ssh command
   reads no login profile, so its `PATH` usually lacks `~/.local/bin`.
   gogo therefore looks, in order, at `gogo.toml`'s `server` key (a path
   on the Pi), `command -v gogo-server`, `$HOME/.local/bin/gogo-server`
   and `/usr/local/bin/gogo-server`. If none exists, the error names the
   four places.
2. **It copies the image** to `~/.cache/gogo/run.ggb` on the Pi.
3. **It runs the program in the foreground**: `gogo-server --board
   rpi-whisplay` with a terminal on the Pi. The output streams back,
   Ctrl-C ends the program, and `gogo run`'s exit status is the
   program's; a program stopped by a signal gives 128 plus the signal's
   number, as on host (130 for Ctrl-C). If the connection drops, the Pi
   side hangs up and `gogo-server` stops the program cleanly. (In board
   mode `gogo-server` exits with 128+N after a stop by signal instead of
   dying by the signal: the ssh client would report a remote death by
   signal as its own failure, 255.)

`/flash` is `~/.local/share/gogo/flash` on the Pi. There is no `/sd`.
VM flags (`-memory`, `-max-actors` and so on, or `gogo.toml`'s `[vm]`)
and the program's arguments are passed on as on host.

The terminal on the Pi (`ssh -tt`) has side effects: the program's
standard error arrives mixed into standard output, lines end with
`\r\n`, and input piped into `gogo run` goes through the Pi's terminal,
which echoes it. Run the program interactively, or redirect inside the
program's own files, when the exact bytes matter.

Each ssh connection costs about 100-300 ms. An ssh `ControlMaster` in
your ssh config removes most of it.

To try a Pi program without the Pi, add `-simulate`: it runs on this
computer in `gogo-server --board rpi-whisplay --simulate`, with the
button and LED as simulated gpio lines and the screen on the terminal
(chapter 12).

## 25.5 The button and the LED

The HAT's button and LED are gpio **aliases** (section 7.2):
`gpio.ButtonA` and `gpio.LedRed`, `gpio.LedGreen`, `gpio.LedBlue` on the
Whisplay. An alias has logical polarity: the button reads 0 while
pressed, and an LED is on at `Write{1}`, although the Whisplay's button
is active high and its LED active low. `tui.OpenKeys` opens the button
through `tui.ButtonA` and, since the Whisplay has no `ButtonB`, runs in
one-button mode (section 19.4).

Edges come from the kernel with its own timestamp, so debouncing (20 ms
by default, `DebounceMs`) does not depend on when the program reads
them. They are read even while the program keeps the runtime busy and
never waits. On the Pi 5, five level changes within 6 ms gave one
delivery, idle and busy alike.

**Lines a program cannot open** fail with `errors.Busy`:

- the lines the profile keeps: on every Pi 0-1 (the HAT ID EEPROM), 2-3
  (I2C1) and 7-11 (SPI0); on the Whisplay also 4 and 27 (the LCD's reset
  and data/command lines), 22 (its backlight) and 18-21 (the audio
  codec);
- a line another program holds (named on stderr, 25.3);
- an alias and its own pin at once (`gpio.ButtonA` and 17).

An alias the board lacks (`gpio.ButtonB` on the Whisplay) fails with
`errors.NotFound`.

**When a port closes**, the line is left safe:

- a plain output becomes an input with no bias, as on the ESP32 boards;
- an active-low LED alias becomes an input **pulled to its off level**
  (the Pi's default pull-down on these lines would light it faintly).
  The Pi 5 keeps a line's direction and bias after it is freed (checked
  with `pinctrl get`), so the LED stays dark after the program ends. A
  profile may instead say `release = "drive"` to keep it driven off.

When `gogo-server` stops, normally, on Ctrl-C, SIGTERM, SIGQUIT (Ctrl-\)
or on a dropped ssh connection (SIGHUP), it puts the panel to sleep
(DISPOFF, SLPIN) and pulls the backlight line to its off level, so a
stopped program leaves a dark panel. If it crashes (SIGSEGV, SIGBUS,
SIGILL, SIGFPE, an abort), a last-moment handler still pulls the
backlight and the LED lines to off before the process dies; the panel
is not put to sleep then. Only SIGKILL leaves them as they were. The backlight comes on with the first frame after start; it
is on or off only (GPIO22 has no hardware PWM, so there is no
brightness).

## 25.6 The screen

The `screen` port (chapter 19) works on the Pi as on the ESP32 boards,
on a bigger grid: the Whisplay's 240x280 panel holds **40 x 22 cells** of
6 x 12 pixels, with 8-pixel margins at the top and bottom, so the
panel's rounded corners clip at most about 4 pixels of the four corner
characters. `screen.Config{}` gives 40 x 22, which is also the largest
grid. Programs and `gogo/tui` already adapt to the size the port reports.

The LCD shows the text console whenever the screen port is closed. When
a program opens the port, the panel is cleared and belongs to the grid;
when the port closes (or its owner exits), the console comes back whole.
A `port.Done` still means "applied to the grid", not "on the glass": a
render thread draws the rows that changed, at most once every 20 ms, so
a stream of redraws runs at up to 50 frames a second and never makes the
program wait for the SPI bus.

`examples/whisplay` is the demo: a title, the grid size, an uptime
counter, the LED colour and the last key on the screen; a short press of
the button steps the LED, a long one switches a busy mode, a very long
one ends it.

Measured on the Pi 5 (`tools/rpi-acceptance.sh -m`):

| What | Measured |
|---|---|
| SPI clock | 100 MHz asked, and spidev reports 100 MHz set (the controller rounds down; the real clock was not read back) |
| a full-panel clear, 134400 bytes | 15.2-15.4 ms, about 70 Mbit/s effective, so the clock is at least that |
| a full 40 x 22 repaint, 126720 bytes | 17.06 ms of render-thread time |
| a one-row update | 0.80-0.84 ms |
| render-thread CPU, idle console, over 50 s | 0 ms (0%) |
| the same, a clock row redrawn once a second | 10 ms (0.02% of a core) |
| the same, a full redraw every frame | 3780 ms (7.6% of a core; the program making the frames used the rest of its core) |

## 25.7 The console on the LCD

As on the ESP32 boards, the program's output (`println`, and the
runtime's messages) appears on the HAT's screen as a text console, and
also streams back over ssh. On the Whisplay the console is 40 x 22
cells of 6 x 12 pixels, with 8-pixel margins at the top and bottom so
the panel's rounded corners do not cut the text. Standard error is red.

The same render thread draws it (section 25.6), so a stream of prints
costs few frames and never makes the program wait for the SPI bus.

## 25.8 The profiles

| Profile | Adds |
|---|---|
| `rpi` | the header only: gpio, no aliases, no screen |
| `rpi-whisplay` | the LCD (ST7789 on SPI0, 240x280), `ButtonA` (17), the RGB LED (25, 24, 23) |
| `rpi-whisplay-joy` | the same, for the Whisplay Joy variant |

The Joy's five-way switch is not a key source yet. A program opens its
lines as raw gpio inputs with `gpio.InputPullUp`; each reads 0 while
pressed: up 12, right 13, down 6, left 5, centre 26.

The profile format, and how to describe another HAT whose parts gogo
already drives, is in [boards/README.md](../../boards/README.md). Running
a custom profile on the Pi needs a later release.

## 25.9 Checking a Pi

`tools/rpi-acceptance.sh [HOST]` (in the gogo source) builds small
programs (`tools/rpi-acceptance/`) and checks, with nobody at the Pi and
reading the pins back with `pinctrl get`:

- each LED colour through the aliases, on the wire;
- the refusals: the backlight's line, a missing `ButtonB`, pin 17 beside
  `ButtonA`, a line another program holds;
- real edges of the free line 26, moved by its pull, with a burst inside
  the debounce window, with the runtime idle and busy;
- the screen port: 40 x 22 on the LCD, full redraws drawn;
- that the backlight and LED lines are pulled to off after every run.

With `-i` it then runs the console program and `examples/whisplay` at
the Pi, where a person presses the button and watches the LED, the
screen and the console. With `-m` it measures the LCD instead (the
table in section 25.6).
