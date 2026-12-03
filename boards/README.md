# Board profiles

A board profile makes a Linux board, a Raspberry Pi with a HAT, a gogo
target. It says which header chip to look for, which gpio lines the board
keeps for itself, the board's line aliases (`gpio.ButtonA`, `gpio.LedRed`
and so on), its screen, its buses and the VM's default limits. The
requirement names a program built for the target may use are **derived**
from the profile, never written in it, so they cannot disagree with what
`gogo-server --board` registers.

The built-in profiles are the `*.toml` files here:

| Profile | What it is |
|---|---|
| `rpi` | the bare 40-pin header (BCM GPIO 0-27): the base of every other profile |
| `rpi-whisplay` | a PiSugar Whisplay HAT: 240x280 ST7789 LCD, one button, an RGB LED |
| `rpi-whisplay-joy` | the Whisplay Joy variant (the Whisplay plus a five-way switch) |

`gogo` (Go, this package) reads them. `gogo-server` gets them as C tables
that Go generates: `go generate ./boards` writes
`platform/linux/boards_gen.c`, and a test fails when that file is stale.
A new HAT whose parts gogo already drives needs only a new profile file
here and a rebuild. (Reading a custom profile file at run time, with
`board =` in `gogo.toml` and `gogo-server --board-file`, is a later
phase.) A new display controller always needs code.

## Format

The `gogo.toml` subset: `key = "value"` lines, `[section]` headers and
`#` comments. Every value is one quoted string, every key belongs to its
section, and each key is given once ("one key per field": no arrays, no
inline tables). Numbers may be decimal or `0x` hex. Lists are
space-separated words inside the one string.

### Top level

| Key | Meaning |
|---|---|
| `name` | the profile's name, which is the target name; must match the file name |
| `extends` | the base profile, whose fields this one starts from |
| `describe` | one line for `gogo help target` |

### `[header]` (base profiles only)

| Key | Meaning |
|---|---|
| `lines` | how many gpio pins the port has: 0..lines-1 (28 on a Pi: BCM 0-27) |
| `chips` | the header's gpiochip per model, as `label:lines` words; the runtime picks the chip whose label and line count match (line names are not checked) |

### `[gpio]`

| Key | Meaning |
|---|---|
| `reserved` | lines the board keeps: the gpio port refuses them with Busy |

A profile only **adds** reserved lines to its base's: a HAT cannot free
a line the base reserves. The `rpi` base reserves 0-1 (the HAT ID
EEPROM), 2-3 (I2C1) and 7-11 (SPI0).

### Line aliases: `[button_a]`, `[button_b]`, `[led_red]`, `[led_green]`, `[led_blue]`, `[led]`

Each section is one alias, `gpio.ButtonA` (1000), `gpio.ButtonB` (1001),
`gpio.LedRed` (1010), `gpio.LedGreen` (1011), `gpio.LedBlue` (1012) and
`gpio.Led` (1013):

| Key | Meaning |
|---|---|
| `line` | the BCM line; it may not be reserved |
| `active` | `low` or `high`: the electrical level when the button is pressed or the LED is on |
| `bias` | buttons only: `none`, `up` or `down`, used in place of the pull the program asks for; absent: the program's |
| `release` | LEDs only: what the line becomes when the port closes: `pull` (an input pulled to the off level) or `drive` (kept driven to the off level until the server exits); absent: `pull` for an active-low LED |

A program sees logical levels through an alias, whatever the wiring: a
button reads 0 pressed, an LED is on at `Write{1}`. So `active` decides
the inversion: an active-high button and an active-low LED are inverted.

### `[screen]`

| Key | Meaning |
|---|---|
| `driver` | the display controller: `st7789` |
| `spi` | the SPI device, `bus.device` (`/dev/spidevB.D`) |
| `hz` | the SPI clock asked for (the controller rounds down) |
| `dc`, `reset`, `backlight` | the lines the screen holds; each must be reserved |
| `backlight_active` | `low` or `high` |
| `width`, `height` | the visible area in pixels |
| `offset_x`, `offset_y` | the panel RAM column and row of the visible area |
| `madctl` | the controller's memory access control byte |
| `invert` | `yes` or `no`: colour inversion |
| `init` | the named init table compiled into the driver (`st7789-whisplay`) |
| `cols`, `rows` | the text grid, in 6x12 cells (at most 40 columns and 32 rows: the ST7789 driver draws 240 px bands, so `width` must be at least `margin_x` + 240) |
| `margin_x`, `margin_y` | pixels left blank around the grid |
| `frame_ms` | at most one frame is started per this many ms |

### `[i2c]` and `[spi]`

| Key | Meaning |
|---|---|
| `[i2c] buses` | the I2C buses a program may open (`/dev/i2c-N`) |
| `[i2c] reserved` | `bus:address` words the board's own chips use |
| `[spi] devices` | the SPI devices a program may open, `bus.device` |

A HAT may only remove buses and devices its base allows, and the
screen's SPI device may not be listed. The `i2c` and `spi` ports
themselves come in a later phase; until then these entries are data only.

### `[vm]`

The VM's default limits, with the keys of `gogo.toml`'s `[vm]`
(`actor_memory`, `memory`, `max_actors`, `max_ports`, `max_links`,
`handles`). Flags still override them. Without the section the host's
defaults apply.

## The derived requirement set

`gpio`, `/flash`, `float`, `tcp`, `tcp_listen`, `peer` and `resolve`
always, and `screen` when the profile has a `[screen]`. `i2c` and `spi`
join when their ports exist. `/sd`, `kbd`, `power`, `imu`, `ir_tx`,
`ir_rx`, `mic`, `speaker`, `netif`, `udp`, `tls`, `node` and `ble` are
never provided (book chapter 25 says why).

## The Whisplay Joy's five-way switch

`rpi-whisplay-joy` documents the switch's lines, which a program opens
as raw gpio inputs with `gpio.InputPullUp` (each reads 0 pressed): up 12,
right 13, down 6, left 5, centre 26. Mapping them to `kbd` arrow keys is
a later step.
