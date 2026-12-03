package boards

import (
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
)

func TestBuiltins(t *testing.T) {
	if got := Names(); !reflect.DeepEqual(got, []string{"rpi", "rpi-whisplay", "rpi-whisplay-joy"}) {
		t.Fatalf("Names() = %v", got)
	}
	for _, n := range Names() {
		if _, err := Load(n); err != nil {
			t.Errorf("%s: %v", n, err)
		}
	}
	if _, err := Load("rpi-nosuch"); err == nil || !strings.Contains(err.Error(), "have rpi, rpi-whisplay") {
		t.Errorf("unknown profile: %v", err)
	}
}

func TestWhisplayResolved(t *testing.T) {
	p, err := Load("rpi-whisplay")
	if err != nil {
		t.Fatal(err)
	}
	if p.Lines != 28 || len(p.Chips) != 3 || p.Chips[0] != (Chip{"pinctrl-rp1", 54}) {
		t.Errorf("header from the base: %d lines, chips %v", p.Lines, p.Chips)
	}
	// The base's reserved lines plus the HAT's.
	if want := []int{0, 1, 2, 3, 4, 7, 8, 9, 10, 11, 18, 19, 20, 21, 22, 27}; !reflect.DeepEqual(p.Reserved, want) {
		t.Errorf("reserved %v, want %v", p.Reserved, want)
	}
	want := []Alias{
		{Section: "button_a", Number: 1000, Line: 17, Invert: true, Bias: BiasNone},
		{Section: "led_red", Number: 1010, Line: 25, Invert: true, Bias: BiasAsked, Release: ReleasePull},
		{Section: "led_green", Number: 1011, Line: 24, Invert: true, Bias: BiasAsked, Release: ReleasePull},
		{Section: "led_blue", Number: 1012, Line: 23, Invert: true, Bias: BiasAsked, Release: ReleasePull},
	}
	if !reflect.DeepEqual(p.Aliases, want) {
		t.Errorf("aliases %+v", p.Aliases)
	}
	s := p.Screen
	if s == nil || s.SPIBus != 0 || s.SPIDevice != 0 || s.DC != 27 || s.Reset != 4 || s.Backlight != 22 ||
		!s.BacklightActiveLow || s.OffsetY != 20 || s.Madctl != 0xC0 || !s.Invert || s.Cols != 40 || s.Rows != 22 ||
		s.MarginY != 8 || s.FrameMs != 20 {
		t.Errorf("screen %+v", s)
	}
	if !reflect.DeepEqual(p.I2CBuses, []int{1}) || !reflect.DeepEqual(p.I2CReserved, []string{"1:0x1a"}) ||
		!reflect.DeepEqual(p.SPIDevices, []string{"0.1"}) {
		t.Errorf("buses %v %v %v", p.I2CBuses, p.I2CReserved, p.SPIDevices)
	}
	if got := strings.Join(p.Provides(), " "); got != "/flash float gpio peer resolve screen tcp tcp_listen" {
		t.Errorf("provides %s", got)
	}
	joy, err := Load("rpi-whisplay-joy")
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(joy.Aliases, p.Aliases) || !reflect.DeepEqual(joy.Reserved, p.Reserved) || joy.Screen == nil {
		t.Errorf("the Joy variant does not inherit the Whisplay")
	}
	bare, _ := Load("rpi")
	if got := strings.Join(bare.Provides(), " "); got != "/flash float gpio peer resolve tcp tcp_listen" {
		t.Errorf("rpi provides %s", got)
	}
}

// resolveText parses text and resolves it over the built-in base named in
// its extends.
func resolveText(t *testing.T, text string) (*Profile, error) {
	t.Helper()
	f, err := Parse("x.toml", []byte(text))
	if err != nil {
		return nil, err
	}
	var base *Profile
	if ext := f.get("", "extends"); ext != "" {
		if base, err = Load(ext); err != nil {
			t.Fatal(err)
		}
	}
	return resolve(f, base)
}

func TestProfileErrors(t *testing.T) {
	cases := []struct{ text, want string }{
		{"name = \"x\"\nextends = \"rpi\"\nwhat = \"1\"\n", "unknown key what at the top"},
		{"name = \"x\"\nextends = \"rpi\"\n[gpio]\nreserved = \"4\"\nreserved = \"5\"\n", "reserved given twice"},
		{"name = \"x\"\nextends = \"rpi\"\n[gpio]\nreserved = 4\n", "must be one quoted string"},
		{"name = \"x\"\nextends = \"rpi\"\n[gpio]\n[gpio]\n", "section [gpio] given twice"},
		{"name = \"x\"\nextends = \"rpi\"\n[joystick]\n", "unknown section [joystick]"},
		{"name = \"x\"\nextends = \"rpi\"\n[header]\nlines = \"28\"\n", "[header] belongs to the base profile rpi"},
		{"name = \"x\"\nextends = \"rpi\"\n[gpio]\nreserved = \"28\"\n", "not a number 0..27"},
		{"name = \"x\"\nextends = \"rpi\"\n[button_a]\nline = \"2\"\nactive = \"low\"\n", "line 2 is reserved"},
		{"name = \"x\"\nextends = \"rpi\"\n[button_a]\nline = \"5\"\nactive = \"sideways\"\n", "active must be"},
		{"name = \"x\"\nextends = \"rpi\"\n[led]\nline = \"5\"\nactive = \"low\"\nbias = \"up\"\n", "bias is for buttons"},
		{"name = \"x\"\nextends = \"rpi\"\n[button_a]\nline = \"5\"\nactive = \"low\"\nrelease = \"pull\"\n", "release is for LEDs"},
		{"name = \"x\"\nextends = \"rpi\"\n[i2c]\nbuses = \"1 3\"\n", "a HAT can only remove buses"},
		{"name = \"x\"\nextends = \"rpi\"\n[spi]\ndevices = \"1.0\"\n", "a HAT can only remove devices"},
		{"name = \"x\"\nextends = \"rpi\"\n[i2c]\nreserved = \"3:0x10\"\n", "on an allowed bus"},
		{"name = \"x\"\n", "no [header]"},
	}
	for _, c := range cases {
		_, err := resolveText(t, c.text)
		if err == nil || !strings.Contains(err.Error(), c.want) {
			t.Errorf("%q: got %v, want %q", c.text, err, c.want)
		}
	}
}

// A HAT cannot free what its base reserves: its own reserved list only
// adds lines (here none of the base's are listed, and all stay reserved).
func TestHatCannotUnreserve(t *testing.T) {
	p, err := resolveText(t, "name = \"x\"\nextends = \"rpi\"\n[gpio]\nreserved = \"5\"\n")
	if err != nil {
		t.Fatal(err)
	}
	if want := []int{0, 1, 2, 3, 5, 7, 8, 9, 10, 11}; !reflect.DeepEqual(p.Reserved, want) {
		t.Errorf("reserved %v, want %v", p.Reserved, want)
	}
}

func TestScreenChecks(t *testing.T) {
	base := "name = \"x\"\nextends = \"rpi\"\n[gpio]\nreserved = \"4 22 27\"\n[spi]\ndevices = \"0.1\"\n[screen]\ndriver = \"st7789\"\nspi = \"0.0\"\nhz = \"1000\"\n" +
		"dc = \"27\"\nreset = \"4\"\nbacklight = \"22\"\nbacklight_active = \"low\"\nwidth = \"240\"\nheight = \"280\"\noffset_x = \"0\"\n" +
		"offset_y = \"20\"\nmadctl = \"0xC0\"\ninit = \"st7789-whisplay\"\ncols = \"40\"\nmargin_x = \"0\"\nmargin_y = \"8\"\nframe_ms = \"20\"\n"
	if _, err := resolveText(t, base+"rows = \"22\"\n"); err != nil {
		t.Fatalf("a valid screen: %v", err)
	}
	narrow := strings.Replace(base, "width = \"240\"", "width = \"200\"", 1)
	if _, err := resolveText(t, narrow+"rows = \"22\"\n"); err == nil || !strings.Contains(err.Error(), "at least margin_x + 240") {
		t.Errorf("a 200 px panel: %v", err)
	}
	wide := strings.Replace(strings.Replace(base, "width = \"240\"", "width = \"320\"", 1), "cols = \"40\"", "cols = \"53\"", 1)
	if _, err := resolveText(t, wide+"rows = \"22\"\n"); err == nil || !strings.Contains(err.Error(), "at most 40") {
		t.Errorf("53 columns: %v", err)
	}
	if _, err := resolveText(t, base+"rows = \"23\"\n"); err == nil || !strings.Contains(err.Error(), "does not fit") {
		t.Errorf("23 rows with 8 px margins: %v", err)
	}
	if _, err := resolveText(t, base); err == nil || !strings.Contains(err.Error(), "needs rows") {
		t.Errorf("no rows: %v", err)
	}
	noRes := strings.Replace(base, "reserved = \"4 22 27\"", "reserved = \"4 22\"", 1)
	if _, err := resolveText(t, noRes+"rows = \"22\"\n"); err == nil || !strings.Contains(err.Error(), "must be in [gpio] reserved") {
		t.Errorf("an unreserved screen line: %v", err)
	}
	both := strings.Replace(base, "devices = \"0.1\"", "devices = \"0.0 0.1\"", 1)
	if _, err := resolveText(t, both+"rows = \"22\"\n"); err == nil || !strings.Contains(err.Error(), "is the screen's") {
		t.Errorf("the screen's device left open to programs: %v", err)
	}
}

// platform/linux/boards_gen.c is what 'go generate ./boards' writes now.
func TestGeneratedTablesFresh(t *testing.T) {
	want, err := GenerateC()
	if err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(filepath.Join("..", GeneratedPath))
	if err != nil {
		t.Fatal(err)
	}
	if string(got) != string(want) {
		t.Errorf("%s is stale: run 'go generate ./boards'", GeneratedPath)
	}
}
