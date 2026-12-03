# platform/linux: the Linux board platform

The hardware side of `gogo-server --board PROFILE` on a Linux board, a
Raspberry Pi with a HAT (design: `docs/plans/2026-12-02-rpi-board-design.md`;
book chapter 25). It is built into `gogo-server`, not a firmware.

| File | What it is |
|---|---|
| `board_profile.h` | the `BoardProfile` C struct of a board profile (header chips, reserved lines, gpio aliases, screen, buses); built on every OS |
| `boards_gen.c` | **generated** by `go generate ./boards` from `boards/*.toml`, already resolved; a Go test fails when it is stale. Built on every OS (`--simulate` runs anywhere) |
| `linux_io.h`, `linux_io.c` | the `LinuxIo` table of system calls (`open`, `ioctl`, `read`, `write`, `epoll_*`, ...), so the tests can run the code over a fake kernel |
| `gpio_linux.h`, `gpio_linux.c` | the `GpioHal` over the gpiochip character device, uAPI v2 (no libgpiod): header detection by chip label and line count, one line request per open pin, edges read from an epoll set with the kernel's `CLOCK_MONOTONIC` timestamps, a `line_seqno` gap resynchronised, safe release of outputs, EBUSY with the holder named |
| `st7789_linux.h`, `st7789_linux.c` | the ST7789 LCD over spidev and three held lines (DC, RST, backlight): init from `runtime/screen/st7789_init.h`, the text console drawn by a render thread at most once per `frame_ms`; the panel dark at stop |
| `board_local.h`, `board_local.c` | the local domain's hooks (`ServerLocalPorts`) for a real board: the gpio driver, `poll_fd`/`readable` and the `pump` over the epoll set, the LCD console, `/flash` only |
| `font_blob.S` | the console's CJK font (`runtime/console/font/gogo12.font`) embedded with `.incbin` |
| `test/test_gpio_linux.c` | the gpio driver over a fake kernel |
| `test/test_gpio_sim.c` | the gpio driver against the kernel's gpio-sim |

## Building

The Makefile sets `LINUX_BOARD=1` when the compiler targets Linux
(`$(CC) -dumpmachine`), so `make server` on a Pi, on a Linux computer, or
cross (`make CC=aarch64-linux-gnu-gcc server`, as `tools/release.sh` builds
`gogo-server-linux-arm64`) includes this platform; `LINUX_BOARD=0` leaves
it out. A Linux build also gets `GOGO_MAX_SOURCES=10` and
`CONSOLE_ROWS=22`. It needs the kernel headers' `<linux/gpio.h>` (5.10 or
later; Ubuntu 22.04's cross headers have it) and no other library.

## Tests

- `make test-linux-board` (part of `make test` on Linux): the gpio driver
  over the fake kernel of `test/test_gpio_linux.c` (chips of the three
  Pi models, line requests and their flags, line states that outlive a
  request, event queues with overflow, epoll). CI also cross-builds it
  for arm64 and runs it under qemu (`QEMU=...`).
- `make test-gpio-sim` (root; not in `make test`): the driver against a
  54-line gpio-sim chip made by `tools/gpio-sim.sh`; it says "skipped"
  where the module is missing.
- `tools/rpi-acceptance.sh [-i] HOST`: checks on a real Pi with a
  Whisplay HAT over ssh (book 25.8).

## Facts checked on a Raspberry Pi 5 (kernel 6.18, Raspberry Pi OS)

- The header is `gpiochip0`, label `pinctrl-rp1`, 54 lines (lines 0 and 1
  are named `ID_SDA`/`ID_SCL`, 28-53 are internal); `gpiochip4` is a
  symbolic link to it, and `gpiochip10`-`13` are the SoC's brcmstb chips.
- The kernel holds lines 2 and 3 (I2C1) and 7-11 (SPI0 and its chip
  selects).
- RP1's default pulls: lines 0-8 up, 9-11 none, 12-27 down, so an
  active-low LED or backlight on a line left as a plain input glows.
- A line keeps its direction, level and bias after its request is freed
  (an output stays driven; an input stays pulled), checked with `pinctrl
  get`: the "pull" release leaves an active-low LED dark after the
  process ends.
- `spidev`'s `bufsiz` is 4096 bytes: one message carries at most that.
  spidev accepts 100 MHz as the clock (the controller rounds it down);
  a full 22-row console repaint (126720 bytes) took 16.9 ms of the
  render thread.
- The Whisplay HAT's own status service (`whisplay-status`) holds its
  lines (4, 17, 22-25, 27) and the screen: stop it before running gogo.
