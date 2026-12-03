# whisplay: the Raspberry Pi board demo

A Raspberry Pi with a PiSugar Whisplay HAT (240x280 LCD, one button, an
RGB LED) as a gogo board. The program uses only board-neutral names:
`tui.Open` for the screen, `tui.OpenKeys` with `tui.ButtonA` and
`tui.ButtonB` for the button, and `gpio.LedRed`, `gpio.LedGreen` and
`gpio.LedBlue` for the LED. So the same source also builds for the
StickS3, where it runs with two buttons and no LED.

What it does:

- shows a title, the grid size, an uptime counter, the LED colour, the
  last key and the mode on the screen (40x22 cells on the Whisplay), and
  prints the grid size and every key on the console;
- with the Whisplay's one button (tui's one-button mode, decided when
  the button is released): a **short** press (Down) steps the LED
  through red, green, blue, white and off; a **long** press (Enter,
  0.6 s) switches busy mode on and off, in which a worker actor computes
  without pause so the runtime never idles, and the button must still
  work; a **very long** press (Esc, 1.5 s) ends the program with the LED
  off;
- shows the board refusing lines: the backlight's line (BCM 22) is
  `Busy`, `gpio.ButtonB` (the Whisplay has none) is `NotFound`.

On the StickS3: A is Enter, B is Down, B held is Esc.

## Run it

On the Pi (the target and its ssh port are in `gogo.toml`; book chapter
25):

```
gogo run examples/whisplay
```

On this computer, with the Pi simulated:

```
gogo run -simulate examples/whisplay
```

In the simulation the button is line 17, active high, so a script line
`17 1` presses it and `17 0` releases it (`sleep 700` between them makes
a long press); the LED's lines 25, 24 and 23 are active low and show as
`gpio: pin N = V` on standard error (0 is on). The screen goes to the
terminal at 40x22.

The demo needs a board with a screen (gogo/tui requires the `screen`
driver), so it builds for rpi-whisplay and the StickS3 but not for the
bare `rpi` target. If the screen is taken when it starts, it runs on
the console alone.
