// Package boards reads gogo's board profiles: the data that makes a
// Linux board (a Raspberry Pi with a HAT) a target. A profile names the
// header chip, the gpio lines the board keeps for itself, its line
// aliases (gpio.ButtonA, gpio.LedRed, ...), its screen, its buses and the
// VM's default limits; the requirement names the target provides are
// derived from it (Provides), never written in it. The format is the
// gogo.toml subset with one key per field (boards/README.md).
//
// The built-in profiles are the *.toml files of this directory, embedded.
// gogo-server gets them as C tables generated from these (GenerateC, run
// by 'go generate ./boards'), so it needs no profile parser; a test keeps
// the generated file fresh.
package boards

//go:generate go run ./gen

import (
	"bufio"
	"bytes"
	"embed"
	"fmt"
	"os"
	"sort"
	"strconv"
	"strings"
)

//go:embed *.toml
var files embed.FS

// Alias numbers of gogo/gpio (lib/gpio/gpio.gg, runtime/gpio/gpio.h).
var aliasNumbers = map[string]int{
	"button_a": 1000, "button_b": 1001,
	"led_red": 1010, "led_green": 1011, "led_blue": 1012, "led": 1013,
}

// Bias and release values of an alias (GpioAlias in runtime/gpio/gpio.h).
const (
	BiasAsked = -1 // the mode the program asked for
	BiasNone  = 0
	BiasUp    = 1
	BiasDown  = 2

	ReleaseDefault = 0
	ReleasePull    = 1
	ReleaseDrive   = 2
)

// Alias is one board line alias.
type Alias struct {
	Section string // button_a, led_red, ...
	Number  int    // gpio.ButtonA, ...
	Line    int
	Invert  bool // the logical level is the electrical one inverted
	Bias    int
	Release int
}

// IsButton reports whether a is a button (an input) rather than an LED.
func (a Alias) IsButton() bool { return a.Number < 1010 }

// Chip is a header gpiochip a model may have: its label and line count.
type Chip struct {
	Label string
	Lines int
}

// Screen is a profile's [screen] section.
type Screen struct {
	Driver                    string
	SPIBus, SPIDevice         int
	Hz                        int
	DC, Reset, Backlight      int
	BacklightActiveLow        bool
	Width, Height             int
	OffsetX, OffsetY          int
	Madctl                    int
	Invert                    bool
	Init                      string
	Cols, Rows                int
	MarginX, MarginY, FrameMs int
}

// Profile is a resolved profile: its base applied.
type Profile struct {
	Name, Extends, Describe string
	Lines                   int    // gpio pins 0..Lines-1
	Chips                   []Chip // the header chip, per model
	Reserved                []int  // sorted
	Aliases                 []Alias
	Screen                  *Screen
	I2CBuses                []int
	I2CReserved             []string // "bus:0xaddr"
	SPIDevices              []string // "bus.device" a program may open
	VM                      map[string]string
}

// VMKeys are the keys of a profile's [vm] section, as gogo.toml's.
var VMKeys = []string{"actor_memory", "memory", "max_actors", "max_ports", "max_links", "handles"}

// Names lists the built-in profiles, sorted.
func Names() []string {
	ents, _ := files.ReadDir(".")
	var out []string
	for _, e := range ents {
		out = append(out, strings.TrimSuffix(e.Name(), ".toml"))
	}
	sort.Strings(out)
	return out
}

// Builtin reports whether name is a built-in profile.
func Builtin(name string) bool {
	for _, n := range Names() {
		if n == name {
			return true
		}
	}
	return false
}

// Load returns the built-in profile name, resolved.
func Load(name string) (*Profile, error) {
	return load(name, map[string]bool{})
}

func load(name string, seen map[string]bool) (*Profile, error) {
	if seen[name] {
		return nil, fmt.Errorf("board profile %s extends itself", name)
	}
	seen[name] = true
	data, err := files.ReadFile(name + ".toml")
	if err != nil {
		return nil, fmt.Errorf("no built-in board profile %q (have %s)", name, strings.Join(Names(), ", "))
	}
	f, err := Parse(name+".toml", data)
	if err != nil {
		return nil, err
	}
	if f.get("", "name") != name {
		return nil, fmt.Errorf("%s.toml: name must be %q", name, name)
	}
	var base *Profile
	if ext := f.get("", "extends"); ext != "" {
		if base, err = load(ext, seen); err != nil {
			return nil, err
		}
	}
	return resolve(f, base)
}

// LoadFile reads a custom profile file (a HAT of one's own), which must
// extend a built-in profile, and resolves it.
func LoadFile(path string) (*Profile, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	f, err := Parse(path, data)
	if err != nil {
		return nil, err
	}
	ext := f.get("", "extends")
	if ext == "" {
		return nil, fmt.Errorf("%s: a custom profile extends a built-in one (extends = \"rpi\")", path)
	}
	base, err := Load(ext)
	if err != nil {
		return nil, fmt.Errorf("%s: %v", path, err)
	}
	return resolve(f, base)
}

// File is a parsed profile file: sections of keys, before resolution.
type File struct {
	path     string
	sections map[string]map[string]string
	lines    map[string]int // "section.key" -> line, for errors
}

func (f *File) get(section, key string) string { return f.sections[section][key] }

func (f *File) has(section string) bool { _, ok := f.sections[section]; return ok }

func (f *File) errf(section, key, format string, a ...any) error {
	return fmt.Errorf("%s:%d: %s", f.path, f.lines[section+"."+key], fmt.Sprintf(format, a...))
}

// The sections and keys a profile may have ("" is the top level).
var schema = map[string][]string{
	"":       {"name", "extends", "describe"},
	"header": {"lines", "chips"},
	"gpio":   {"reserved"},
	"screen": {"driver", "spi", "hz", "dc", "reset", "backlight", "backlight_active", "width", "height",
		"offset_x", "offset_y", "madctl", "invert", "init", "cols", "rows", "margin_x", "margin_y", "frame_ms"},
	"i2c": {"buses", "reserved"},
	"spi": {"devices"},
	"vm":  VMKeys,
}

var aliasKeys = []string{"line", "active", "bias", "release"}

func keysOf(section string) []string {
	if _, ok := aliasNumbers[section]; ok {
		return aliasKeys
	}
	return schema[section]
}

// Parse reads a profile file: key = "value" lines, [section] headers and
// # comments; every value is quoted, every key known and given once.
func Parse(path string, data []byte) (*File, error) {
	f := &File{path: path, sections: map[string]map[string]string{"": {}}, lines: map[string]int{}}
	section := ""
	sc := bufio.NewScanner(bytes.NewReader(data))
	for n := 1; sc.Scan(); n++ {
		line := sc.Text()
		quoted := false
		for i, c := range line {
			if c == '"' {
				quoted = !quoted
			} else if c == '#' && !quoted {
				line = line[:i]
				break
			}
		}
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		bad := func(format string, a ...any) error {
			return fmt.Errorf("%s:%d: %s", path, n, fmt.Sprintf(format, a...))
		}
		if strings.HasPrefix(line, "[") {
			if !strings.HasSuffix(line, "]") {
				return nil, bad("want [section]")
			}
			section = strings.TrimSpace(line[1 : len(line)-1])
			if keysOf(section) == nil {
				return nil, bad("unknown section [%s]", section)
			}
			if f.has(section) {
				return nil, bad("section [%s] given twice", section)
			}
			f.sections[section] = map[string]string{}
			f.lines[section+"."] = n
			continue
		}
		key, val, ok := strings.Cut(line, "=")
		if !ok {
			return nil, bad(`want key = "value"`)
		}
		key, val = strings.TrimSpace(key), strings.TrimSpace(val)
		if len(val) < 2 || val[0] != '"' || val[len(val)-1] != '"' || strings.Count(val, `"`) != 2 {
			return nil, bad(`the value of %s must be one quoted string: %s = "..."`, key, key)
		}
		val = val[1 : len(val)-1]
		known := false
		for _, k := range keysOf(section) {
			known = known || k == key
		}
		if !known {
			where := "at the top"
			if section != "" {
				where = "in [" + section + "]"
			}
			return nil, bad("unknown key %s %s (want one of %s)", key, where, strings.Join(keysOf(section), ", "))
		}
		if _, dup := f.sections[section][key]; dup {
			return nil, bad("%s given twice", key)
		}
		f.sections[section][key] = val
		f.lines[section+"."+key] = n
	}
	if err := sc.Err(); err != nil {
		return nil, err
	}
	if f.get("", "name") == "" {
		return nil, fmt.Errorf("%s: no name", path)
	}
	return f, nil
}

func (f *File) num(section, key string, min, max int) (int, bool, error) {
	s, ok := f.sections[section][key]
	if !ok {
		return 0, false, nil
	}
	v, err := strconv.ParseInt(s, 0, 64)
	if err != nil || v < int64(min) || v > int64(max) {
		return 0, true, f.errf(section, key, "%s = %q: want a number %d..%d", key, s, min, max)
	}
	return int(v), true, nil
}

func (f *File) nums(section, key string, min, max int) ([]int, error) {
	var out []int
	for _, w := range strings.Fields(f.get(section, key)) {
		v, err := strconv.ParseInt(w, 0, 64)
		if err != nil || v < int64(min) || v > int64(max) {
			return nil, f.errf(section, key, "%s: %q is not a number %d..%d", key, w, min, max)
		}
		out = append(out, int(v))
	}
	return out, nil
}

func contains(list []int, v int) bool {
	for _, x := range list {
		if x == v {
			return true
		}
	}
	return false
}

func containsStr(list []string, v string) bool {
	for _, x := range list {
		if x == v {
			return true
		}
	}
	return false
}

// resolve applies f over base (nil for a root profile) and checks it.
func resolve(f *File, base *Profile) (*Profile, error) {
	p := &Profile{Name: f.get("", "name"), Extends: f.get("", "extends"), Describe: f.get("", "describe"),
		VM: map[string]string{}}
	if base != nil {
		p.Lines, p.Chips = base.Lines, base.Chips
		p.Reserved = append([]int(nil), base.Reserved...)
		p.Aliases = append([]Alias(nil), base.Aliases...)
		p.Screen = base.Screen
		p.I2CBuses = base.I2CBuses
		p.I2CReserved = append([]string(nil), base.I2CReserved...)
		p.SPIDevices = base.SPIDevices
		for k, v := range base.VM {
			p.VM[k] = v
		}
	}
	if f.has("header") {
		if base != nil {
			return nil, f.errf("header", "", "[header] belongs to the base profile %s", base.Name)
		}
		n, _, err := f.num("header", "lines", 1, 64)
		if err != nil {
			return nil, err
		}
		p.Lines = n
		for _, w := range strings.Fields(f.get("header", "chips")) {
			label, count, ok := strings.Cut(w, ":")
			c, err := strconv.Atoi(count)
			if !ok || label == "" || err != nil || c < p.Lines {
				return nil, f.errf("header", "chips", "chips: %q: want label:lines, at least %d lines", w, p.Lines)
			}
			p.Chips = append(p.Chips, Chip{label, c})
		}
	}
	if p.Lines == 0 || len(p.Chips) == 0 {
		return nil, fmt.Errorf("%s: no [header] lines and chips (here or in a base profile)", f.path)
	}
	res, err := f.nums("gpio", "reserved", 0, p.Lines-1)
	if err != nil {
		return nil, err
	}
	for _, r := range res {
		if !contains(p.Reserved, r) {
			p.Reserved = append(p.Reserved, r) // a HAT only adds: it cannot free a base's line
		}
	}
	sort.Ints(p.Reserved)
	var sections []string
	for s := range f.sections {
		if _, ok := aliasNumbers[s]; ok {
			sections = append(sections, s)
		}
	}
	sort.Slice(sections, func(i, j int) bool { return aliasNumbers[sections[i]] < aliasNumbers[sections[j]] })
	for _, s := range sections {
		a, err := f.alias(s, p)
		if err != nil {
			return nil, err
		}
		kept := p.Aliases[:0]
		for _, o := range p.Aliases {
			if o.Section != s {
				kept = append(kept, o)
			}
		}
		p.Aliases = append(kept, a)
	}
	sort.Slice(p.Aliases, func(i, j int) bool { return p.Aliases[i].Number < p.Aliases[j].Number })
	if f.has("screen") {
		if p.Screen, err = f.screen(p); err != nil {
			return nil, err
		}
	}
	if _, ok := f.sections["i2c"]["buses"]; ok {
		buses, err := f.nums("i2c", "buses", 0, 255)
		if err != nil {
			return nil, err
		}
		for _, b := range buses {
			if base != nil && !contains(base.I2CBuses, b) {
				return nil, f.errf("i2c", "buses", "bus %d is not one of the base profile's (%v): a HAT can only remove buses", b, base.I2CBuses)
			}
		}
		p.I2CBuses = buses
	}
	for _, w := range strings.Fields(f.get("i2c", "reserved")) {
		bus, addr, ok := strings.Cut(w, ":")
		b, err1 := strconv.Atoi(bus)
		a, err2 := strconv.ParseInt(addr, 0, 64)
		if !ok || err1 != nil || err2 != nil || a < 0 || a > 0x3FF || !contains(p.I2CBuses, b) {
			return nil, f.errf("i2c", "reserved", "reserved: %q: want bus:address on an allowed bus", w)
		}
		w = fmt.Sprintf("%d:0x%02x", b, a)
		if !containsStr(p.I2CReserved, w) {
			p.I2CReserved = append(p.I2CReserved, w)
		}
	}
	if _, ok := f.sections["spi"]["devices"]; ok {
		devs := strings.Fields(f.get("spi", "devices"))
		for _, d := range devs {
			var bus, dev int
			if n, err := fmt.Sscanf(d, "%d.%d", &bus, &dev); n != 2 || err != nil || fmt.Sprintf("%d.%d", bus, dev) != d {
				return nil, f.errf("spi", "devices", "devices: %q: want bus.device", d)
			}
			if base != nil && !containsStr(base.SPIDevices, d) {
				return nil, f.errf("spi", "devices", "device %s is not one of the base profile's (%v): a HAT can only remove devices", d, base.SPIDevices)
			}
		}
		p.SPIDevices = devs
	}
	if p.Screen != nil {
		d := fmt.Sprintf("%d.%d", p.Screen.SPIBus, p.Screen.SPIDevice)
		if containsStr(p.SPIDevices, d) {
			return nil, f.errf("spi", "devices", "device %s is the screen's: leave it out of [spi] devices", d)
		}
	}
	for _, k := range VMKeys {
		if v, ok := f.sections["vm"][k]; ok {
			p.VM[k] = v
		}
	}
	return p, nil
}

func (f *File) alias(s string, p *Profile) (Alias, error) {
	a := Alias{Section: s, Number: aliasNumbers[s], Bias: BiasAsked, Release: ReleaseDefault}
	line, ok, err := f.num(s, "line", 0, p.Lines-1)
	if err != nil {
		return a, err
	}
	if !ok {
		return a, f.errf(s, "", "[%s] needs a line", s)
	}
	if contains(p.Reserved, line) {
		return a, f.errf(s, "line", "line %d is reserved: a program could not open [%s]", line, s)
	}
	a.Line = line
	switch f.get(s, "active") {
	case "low":
		a.Invert = !a.IsButton() // a button reads 0 pressed; an LED is on at 1
	case "high":
		a.Invert = a.IsButton()
	default:
		return a, f.errf(s, "active", "[%s] active must be \"low\" or \"high\"", s)
	}
	switch b := f.get(s, "bias"); b {
	case "":
	case "none":
		a.Bias = BiasNone
	case "up":
		a.Bias = BiasUp
	case "down":
		a.Bias = BiasDown
	default:
		return a, f.errf(s, "bias", "bias %q: want none, up or down", b)
	}
	if a.Bias != BiasAsked && !a.IsButton() {
		return a, f.errf(s, "bias", "[%s] is an output: bias is for buttons", s)
	}
	switch r := f.get(s, "release"); r {
	case "":
	case "pull":
		a.Release = ReleasePull
	case "drive":
		a.Release = ReleaseDrive
	default:
		return a, f.errf(s, "release", "release %q: want pull or drive", r)
	}
	if a.Release != ReleaseDefault && a.IsButton() {
		return a, f.errf(s, "release", "[%s] is an input: release is for LEDs", s)
	}
	return a, nil
}

func (f *File) screen(p *Profile) (*Screen, error) {
	sc := &Screen{Driver: f.get("screen", "driver"), Init: f.get("screen", "init")}
	if sc.Driver != "st7789" {
		return nil, f.errf("screen", "driver", "screen driver %q: the drivers are st7789", sc.Driver)
	}
	if n, err := fmt.Sscanf(f.get("screen", "spi"), "%d.%d", &sc.SPIBus, &sc.SPIDevice); n != 2 || err != nil {
		return nil, f.errf("screen", "spi", "spi: want bus.device")
	}
	if !containsStr(p.SPIDevices, fmt.Sprintf("%d.%d", sc.SPIBus, sc.SPIDevice)) {
		return nil, f.errf("screen", "spi", "spi %d.%d is not a device of the base profile", sc.SPIBus, sc.SPIDevice)
	}
	type field struct {
		key      string
		to       *int
		min, max int
	}
	for _, fl := range []field{
		{"hz", &sc.Hz, 1, 1000000000}, {"dc", &sc.DC, 0, p.Lines - 1}, {"reset", &sc.Reset, 0, p.Lines - 1},
		{"backlight", &sc.Backlight, 0, p.Lines - 1}, {"width", &sc.Width, 1, 4096}, {"height", &sc.Height, 1, 4096},
		{"offset_x", &sc.OffsetX, 0, 4096}, {"offset_y", &sc.OffsetY, 0, 4096}, {"madctl", &sc.Madctl, 0, 255},
		{"cols", &sc.Cols, 1, 255}, {"rows", &sc.Rows, 1, 32}, {"margin_x", &sc.MarginX, 0, 4096},
		{"margin_y", &sc.MarginY, 0, 4096}, {"frame_ms", &sc.FrameMs, 1, 1000},
	} {
		v, ok, err := f.num("screen", fl.key, fl.min, fl.max)
		if err != nil {
			return nil, err
		}
		if !ok {
			return nil, f.errf("screen", "", "[screen] needs %s", fl.key)
		}
		*fl.to = v
	}
	for _, l := range []int{sc.DC, sc.Reset, sc.Backlight} {
		if !contains(p.Reserved, l) {
			return nil, f.errf("screen", "", "screen line %d must be in [gpio] reserved (the screen holds it)", l)
		}
	}
	switch f.get("screen", "backlight_active") {
	case "low":
		sc.BacklightActiveLow = true
	case "high":
	default:
		return nil, f.errf("screen", "backlight_active", "backlight_active must be \"low\" or \"high\"")
	}
	switch f.get("screen", "invert") {
	case "yes":
		sc.Invert = true
	case "no", "":
	default:
		return nil, f.errf("screen", "invert", "invert must be \"yes\" or \"no\"")
	}
	// The driver draws the grid in bands of 240 px (40 cells of the 6x12
	// font) from margin_x: at most 40 columns, and the band must fit.
	if sc.Cols > 40 {
		return nil, f.errf("screen", "cols", "cols = %d: at most 40 (240 px bands of 6 px cells)", sc.Cols)
	}
	if sc.MarginX+240 > sc.Width {
		return nil, f.errf("screen", "width", "width %d with margin_x %d: the driver draws 240 px bands, so width must be at least margin_x + 240", sc.Width, sc.MarginX)
	}
	if sc.Cols*6+2*sc.MarginX > sc.Width || sc.Rows*12+2*sc.MarginY > sc.Height {
		return nil, f.errf("screen", "cols", "a %dx%d grid of 6x12 cells with margins %d, %d does not fit %dx%d",
			sc.Cols, sc.Rows, sc.MarginX, sc.MarginY, sc.Width, sc.Height)
	}
	if sc.Init == "" {
		return nil, f.errf("screen", "", "[screen] needs init (a named init table)")
	}
	return sc, nil
}

// Provides is the requirement names a program built for the profile may
// use, derived from the profile: gpio, /flash, float, the host's TCP
// sockets, gogo/peer (within the process) and gogo/resolve always, and
// screen when the profile has one. The buses (i2c, spi) join when their
// drivers exist (design phase 4); /sd never.
func (p *Profile) Provides() []string {
	out := []string{"/flash", "float", "gpio", "peer", "resolve", "tcp", "tcp_listen"}
	if p.Screen != nil {
		out = append(out, "screen")
	}
	sort.Strings(out)
	return out
}

// Alias returns the alias of number n, if the profile has it.
func (p *Profile) Alias(n int) (Alias, bool) {
	for _, a := range p.Aliases {
		if a.Number == n {
			return a, true
		}
	}
	return Alias{}, false
}
