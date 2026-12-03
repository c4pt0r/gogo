package compiler

import (
	"sort"
	"strings"
	"testing"
	"testing/fstest"
)

// imgTrailer decodes the trailer of an image: the requirement names and
// the export names (name -> function index).
func imgTrailer(t *testing.T, raw []byte) ([]string, map[string]uint32) {
	t.Helper()
	w := words(raw)
	nf, nt, nc, ncode := w[2], w[3], w[4], w[5]
	consts := w[8+3*nf+2*nt:][:nc]
	str := func(off uint32) string {
		n := consts[off+1]
		var b []byte
		for k := uint32(0); k < n; k++ {
			b = append(b, byte(consts[off+2+k/4]>>(8*(k%4))))
		}
		return string(b)
	}
	tr := w[8+3*nf+2*nt+nc+ncode+(nc+31)/32:]
	if len(tr) < 1 || uint32(len(tr)) < 2+tr[0] {
		t.Fatalf("trailer is %d words", len(tr))
	}
	var req []string
	for _, off := range tr[1 : 1+tr[0]] {
		req = append(req, str(off))
	}
	tr = tr[1+tr[0]:]
	if uint32(len(tr)) != 1+2*tr[0] {
		t.Fatalf("exports are %d words, n_exports %d", len(tr), tr[0])
	}
	out := map[string]uint32{}
	for i := uint32(0); i < tr[0]; i++ {
		out[str(tr[1+2*i])] = tr[2+2*i]
	}
	return req, out
}

func exportNames(m map[string]uint32) []string {
	var s []string
	for k := range m {
		s = append(s, k)
	}
	sort.Strings(s)
	return s
}

func TestExports(t *testing.T) {
	src := `package main
import "gogo/actor"
func main() {}
func Main(arg any) { _ = arg }
func Tick() {}
func helper() {}
func Bad(x int) { _ = x }
func Res() int { return 1 }
func Two(a, b any) { _, _ = a, b }
func init0() { actor.Spawn(Tick) }
`
	_, ex := imgTrailer(t, compileImage(t, src))
	if got := strings.Join(exportNames(ex), ","); got != "Main,Tick,main" {
		t.Errorf("exports %s, want Main,Tick,main", got)
	}
	// Each export names its function in the image.
	img := compileImage(t, src)
	w := words(img)
	_, ex = imgTrailer(t, img)
	if ex["main"] != w[6] {
		t.Errorf("main exported as func %d, entry %d", ex["main"], w[6])
	}

	// Without main the package still builds.
	_, ex = imgTrailer(t, compileImage(t, "package main\nfunc Main(arg any) { _ = arg }\nfunc Tick() {}\nfunc helper() {}\n"))
	if got := strings.Join(exportNames(ex), ","); got != "Main,Tick" {
		t.Errorf("exports without main %s, want Main,Tick", got)
	}
}

func TestRequiresInference(t *testing.T) {
	tests := []struct {
		name, src string
		want      string // the names, space-separated
		warnings  int
	}{
		// An import alone requires nothing: only the ports it opens.
		{"net import", "package main\nimport \"gogo/net\"\nfunc main() { _ = net.Up{} }\n", "", 0},
		{"kbd import", "package main\nimport \"gogo/kbd\"\nfunc main() { _ = kbd.Config{} }\n", "", 0},
		{"kbd driver", "package main\nimport (\n\"gogo/port\"\n\"gogo/kbd\"\n)\nfunc main() { _, _ = port.Open(\"kbd\", kbd.Config{}) }\n", "kbd", 0},
		{"kbd driver no import", "package main\nimport \"gogo/port\"\nfunc main() { _, _ = port.Open(\"kbd\", 1) }\n", "kbd", 0},
		{"power driver", "package main\nimport \"gogo/port\"\nfunc main() { _, _ = port.Open(\"power\", 1) }\n", "power", 0},
		{"tls driver", "package main\nimport \"gogo/port\"\nfunc main() { _, _ = port.Open(\"tls\", 1) }\n", "tls", 0},
		{"screen driver", "package main\nimport (\n\"gogo/port\"\n\"gogo/screen\"\n)\nfunc main() { _, _ = port.Open(\"screen\", screen.Config{}) }\n", "screen", 0},
		// Any name: a host port's, or one no board has (the load then fails).
		{"host port", "package main\nimport \"gogo/port\"\nfunc main() { _, _ = port.Open(\"ui\", port.Host{}) }\n", "ui", 0},
		{"two and a repeat", "package main\nimport \"gogo/port\"\nfunc main() {\n\t_, _ = port.Open(\"spk\", 1)\n\t_, _ = port.Open(\"gpio\", 1)\n\t_, _ = port.Open(\"spk\", 2)\n}\n", "gpio spk", 0},
		// gogo/http opens "tls" only for an https URL, and fails that
		// request cleanly without it: it declares //gogo:optional tls, so
		// importing it does not require tls; main's own open still does.
		{"http import", "package main\nimport \"gogo/http\"\nfunc main() { _, _ = http.Get(\"http://x/\", 0) }\n", "tcp tcp_listen udp", 0},
		{"http and own tls", "package main\nimport (\n\"gogo/http\"\n\"gogo/port\"\n)\nfunc main() {\n\t_, _ = http.Get(\"https://x/\", 0)\n\t_, _ = port.Open(\"tls\", 1)\n}\n", "tcp tcp_listen tls udp", 0},
		// gogo/sound declares //gogo:optional mic spk likewise.
		{"sound import", "package main\nimport \"gogo/sound\"\nfunc main() { _, _ = sound.Play(\"/flash/a.wav\") }\n", "", 0},
		{"sys import alone", "package main\nimport \"gogo/sys\"\nfunc main() { _ = sys.Time() }\n", "", 0},
		{"sd path", "package main\nimport \"gogo/fs\"\nfunc main() { _, _ = fs.ReadFile(\"/sd/a\", 10) }\n", "/sd", 0},
		{"sd exact", "package main\nimport \"gogo/fs\"\nfunc main() { _, _ = fs.ReadFile(\"/sd\", 10) }\n", "/sd", 0},
		{"sdx is not sd", "package main\nimport \"gogo/fs\"\nfunc main() { _, _ = fs.ReadFile(\"/sdx/a\", 10) }\n", "", 0},
		{"flash path", "package main\nimport \"gogo/fs\"\nfunc main() { _, _ = fs.ReadFile(\"/flash/a\", 10) }\n", "", 0},
		{"variable driver", "package main\nimport \"gogo/port\"\nfunc main() {\n\td := \"x\"\n\tif len(d) > 5 { d = \"y\" }\n\t_, _ = port.Open(d, 1)\n}\n", "", 1},
		{"plain gpio", "package main\nimport (\n\t\"gogo/gpio\"\n\t\"gogo/port\"\n)\nfunc main() { _, _ = port.Open(\"gpio\", gpio.Config{Pin: 1}) }\n", "gpio", 0},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			prog, err := Load(writeProg(t, tc.src))
			if err != nil {
				t.Fatalf("Load: %v", err)
			}
			names, warns := Requires(prog)
			if strings.Join(names, " ") != tc.want || len(warns) != tc.warnings {
				t.Errorf("Requires = %q, %v; want %q, %d warnings", names, warns, tc.want, tc.warnings)
			}
			for _, w := range warns {
				if !strings.HasSuffix(w, "main.gg:6:9: "+anyPortWarning) || !strings.Contains(w, "//gogo:optional") {
					t.Errorf("warning %q", w)
				}
			}
			img, err := Compile(prog)
			if err != nil {
				t.Fatalf("Compile: %v", err)
			}
			if got, _ := imgTrailer(t, img); strings.Join(got, " ") != tc.want {
				t.Errorf("image requires %q, want %q", got, tc.want)
			}
			if got, err := ImageRequires(img); err != nil || strings.Join(got, " ") != tc.want {
				t.Errorf("ImageRequires = %q, %v; want %q", got, err, tc.want)
			}
		})
	}
}

// TestOptionalDirective covers //gogo:optional: a library's own constant
// port.Open of a named driver (any name) adds no requirement; the same
// call in package main or in another library (an importer included) still
// does.
func TestOptionalDirective(t *testing.T) {
	const opt = "// Package a opens mic only when asked.\n//\n//gogo:optional mic spk ui\npackage a\nimport \"gogo/port\"\nfunc Rec() bool { _, err := port.Open(\"mic\", 1); return err == nil }\nfunc Play() bool { _, err := port.Open(\"spk\", 1); return err == nil }\nfunc UI() bool { _, err := port.Open(\"ui\", port.Host{}); return err == nil }\nfunc IR() bool { _, err := port.Open(\"ir_tx\", 1); return err == nil }\n"
	const user = "package b\nimport (\n\"gogo/a\"\n\"gogo/port\"\n)\nfunc Rec() bool { _, err := port.Open(\"mic\", 1); return err == nil && a.Rec() }\n"
	libs := fakeLibs(t, map[string]string{"a/a.gg": opt, "b/b.gg": user})
	tests := []struct {
		name, src string
		want      string
	}{
		{"optional drivers", "package main\nimport \"gogo/a\"\nfunc main() { println(a.Rec(), a.Play(), a.UI()) }\n", ""},
		{"main opens it itself", "package main\nimport (\n\"gogo/a\"\n\"gogo/port\"\n)\nfunc main() {\n\tprintln(a.Rec())\n\t_, _ = port.Open(\"mic\", 1)\n}\n", "mic"},
		{"importer opens it itself", "package main\nimport \"gogo/b\"\nfunc main() { println(b.Rec()) }\n", "mic"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			prog, err := LoadWith(writeProg(t, tc.src), libs)
			if err != nil {
				t.Fatalf("Load: %v", err)
			}
			// a.IR's ir_tx, not in the directive, always counts (Requires
			// reads every call of a compiled package, reachable or not).
			want := strings.TrimSpace("ir_tx " + tc.want)
			if names, _ := Requires(prog); strings.Join(names, " ") != want {
				t.Errorf("Requires = %q, want %q", names, want)
			}
		})
	}
}

// TestOptionalDirectiveMain: package main may mark its own constant
// port.Open drivers soft too; a library's open of the same name still
// counts, and the names it does not list count.
func TestOptionalDirectiveMain(t *testing.T) {
	const lib = "package a\nimport \"gogo/port\"\nfunc Ui() bool { _, err := port.Open(\"ui\", port.Host{}); return err == nil }\n"
	libs := fakeLibs(t, map[string]string{"a/a.gg": lib})
	tests := []struct{ name, src, want string }{
		{"main soft", "// Program p.\n//\n//gogo:optional nosuch ui\npackage main\nimport \"gogo/port\"\nfunc main() {\n\t_, _ = port.Open(\"nosuch\", 1)\n\t_, _ = port.Open(\"ui\", port.Host{})\n\t_, _ = port.Open(\"gpio\", 1)\n}\n", "gpio"},
		{"library still counts", "//gogo:optional ui\npackage main\nimport (\n\"gogo/a\"\n\"gogo/port\"\n)\nfunc main() {\n\t_, _ = port.Open(\"ui\", port.Host{})\n\tprintln(a.Ui())\n}\n", "ui"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			prog, err := LoadWith(writeProg(t, tc.src), libs)
			if err != nil {
				t.Fatalf("Load: %v", err)
			}
			names, warns := Requires(prog)
			if strings.Join(names, " ") != tc.want || len(warns) != 0 {
				t.Errorf("Requires = %q, %v; want %q", names, warns, tc.want)
			}
		})
	}
}

func TestOptionalDirectiveErrors(t *testing.T) {
	const useLib = "package main\nimport \"gogo/a\"\nfunc main() { a.F() }\n"
	lib := func(directive string) fstest.MapFS {
		return fakeLibs(t, map[string]string{"a/a.gg": "package a\n\n" + directive + "\n\nfunc F() {}\n"})
	}
	tests := []struct{ name, src, directive, want string }{
		{"no driver", useLib, "//gogo:optional", `a/a.gg:3:1: gogo: //gogo:optional names no driver`},
		{"unknown directive", useLib, "//gogo:optinal tls", `a/a.gg:3:1: gogo: unknown directive //gogo:optinal (want //gogo:optional, //gogo:targets, //gogo:ondemand, //gogo:builtin or //gogo:reserved)`},
		{"glued name", useLib, "//gogo:optionaltls", `unknown directive //gogo:optionaltls`},
		{"empty in main", "package main\n\n//gogo:optional\n\nfunc main() {}\n", "", `main.gg:3:1: gogo: //gogo:optional names no driver`},
		{"builtin apart", useLib, "//gogo:builtin", `a/a.gg:3:1: gogo: //gogo:builtin must be the last line of a declaration's doc comment`},
		{"builtin in main", "package main\n\n//gogo:builtin\nfunc main() {}\n", "", `main.gg:3:1: gogo: //gogo:builtin is for the gogo/ libraries only`},
		{"reserved on a func", useLib, "//gogo:reserved 3\nfunc G() {}", `a/a.gg:3:1: gogo: bad directive //gogo:reserved 3`},
		{"reserved without index", useLib, "//gogo:reserved\ntype T struct{}", `a/a.gg:3:1: gogo: bad directive //gogo:reserved`},
		{"builtin with argument", useLib, "//gogo:builtin B_X\nfunc G() {}", `a/a.gg:3:1: gogo: bad directive //gogo:builtin B_X`},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			_, err := LoadWith(writeProg(t, tc.src), lib(tc.directive))
			if err == nil || !strings.Contains(err.Error(), tc.want) {
				t.Errorf("Load error %v, want %q", err, tc.want)
			}
		})
	}
}

// TestReservedMarkMismatch: a //gogo:reserved index the compiler does not
// know for that type fails the compilation.
func TestReservedMarkMismatch(t *testing.T) {
	libs := fakeLibs(t, map[string]string{"a/a.gg": "package a\n\n//gogo:reserved 3\ntype T struct{ X int }\n"})
	prog, err := LoadWith(writeProg(t, "package main\nimport \"gogo/a\"\nfunc main() { println(a.T{}.X) }\n"), libs)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := Compile(prog); err == nil || !strings.Contains(err.Error(), "gogo/a.T is //gogo:reserved 3, which the compiler does not know as that") {
		t.Fatalf("Compile error %v", err)
	}
}

// TestSystemPackageCode: a system package (one with //gogo: marks) may
// hold library code, compiled only where the program uses it.
func TestSystemPackageCode(t *testing.T) {
	libs := fakeLibs(t, map[string]string{"a/a.gg": `package a

// B is a VM object.
//
//gogo:builtin
type B struct{ _ int32 }

// Used is compiled: the program calls it.
func Used() int { return helper() + 1 }

func helper() int { return 41 }

// Unused is not.
func Unused() int { return 2 }
`})
	prog, err := LoadWith(writeProg(t, "package main\nimport \"gogo/a\"\nfunc main() { println(a.Used()) }\n"), libs)
	if err != nil {
		t.Fatal(err)
	}
	img, err := Compile(prog)
	if err != nil {
		t.Fatal(err)
	}
	dis, err := Disassemble(img)
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"a.Used", "a.helper"} {
		if !strings.Contains(dis, "func "+name) {
			t.Errorf("%s missing:\n%s", name, dis)
		}
	}
	if strings.Contains(dis, "a.Unused") {
		t.Errorf("a.Unused compiled:\n%s", dis)
	}
}

// RequirementSources names the package (and the call) each requirement
// comes from, once per package: a library's own opens under its import
// path, package main's under "main".
func TestRequirementSources(t *testing.T) {
	src := "package main\nimport (\n\t\"gogo/http\"\n\t\"gogo/port\"\n)\nfunc main() {\n\t_, _ = http.Get(\"http://x/\", 0)\n\t_, _ = port.Open(\"kbd\", 1)\n\t_, _ = port.Open(\"kbd\", 2)\n}\n"
	prog, err := Load(writeProg(t, src))
	if err != nil {
		t.Fatal(err)
	}
	srcs, _ := RequirementSources(prog, CompileOptions{})
	var got []string
	for _, s := range srcs {
		got = append(got, s.Pkg+":"+s.Name)
		if s.Pkg == "main" && (s.Pos.Line != 8 || !strings.HasSuffix(s.Pos.Filename, "main.gg")) {
			t.Errorf("main's kbd at %v, want main.gg:8", s.Pos)
		}
		if s.Name == "tcp" && !strings.HasPrefix(s.Pkg, "gogo/") {
			t.Errorf("tcp from %q, want a gogo library", s.Pkg)
		}
	}
	if strings.Count(strings.Join(got, " "), "main:kbd") != 1 {
		t.Errorf("sources %v: want main:kbd once", got)
	}
}

// //gogo:targets is recorded on the package: gogo/peer and gogo/resolve
// say server (every target whose runtime is gogo-server); a package
// without it supports every target.
func TestTargetsDirective(t *testing.T) {
	src := "package main\nimport (\n\t\"gogo/peer\"\n\t\"gogo/resolve\"\n\t\"gogo/fmt\"\n)\nfunc main() { _, _ = peer.Door(\"p\", 1, 1); _, _ = resolve.LookupAll(\"x\", 1); fmt.Println() }\n"
	prog, err := Load(writeProg(t, src))
	if err != nil {
		t.Fatal(err)
	}
	got := map[string]string{}
	for _, l := range prog.Libs {
		got[l.Pkg.Path()] = strings.Join(l.Targets, " ")
	}
	if got["gogo/peer"] != "server" || got["gogo/resolve"] != "server" || got["gogo/fmt"] != "" {
		t.Errorf("targets %v", got)
	}
	if used := UsedPackages(prog, CompileOptions{}); !used["gogo/peer"] || !used["gogo/resolve"] {
		t.Errorf("used %v", used)
	}
	// gogo/node imports gogo/peer for its wide facade only: a compact
	// image does not use it, a wide one does.
	prog, err = Load(writeProg(t, "package main\nimport \"gogo/node\"\nfunc main() { _, _ = node.Whereis(\"n\", \"x\", 1) }\n"))
	if err != nil {
		t.Fatal(err)
	}
	if UsedPackages(prog, CompileOptions{})["gogo/peer"] || !UsedPackages(prog, CompileOptions{WideIdentity: true})["gogo/peer"] {
		t.Error("gogo/peer: want unused compact, used wide")
	}
}
