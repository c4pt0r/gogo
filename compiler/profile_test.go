package compiler

import (
	"bytes"
	"slices"
	"strings"
	"testing"

	"gogotools/lib"
)

func TestIdentityProfileBranches(t *testing.T) {
	sys, err := lib.StubFS.ReadFile("sys/sys.gg")
	if err != nil {
		t.Fatal(err)
	}
	libs := fakeLibs(t, map[string]string{
		"sys/sys.gg": string(sys),
		"branch/branch.gg": `//gogo:ondemand
package branch
func Wide() int { return 1 }
func Compact() int { return 2 }
func Init() int { return 3 }
func NegWide() int { return 4 }
func NegCompact() int { return 5 }
`,
	})
	p, err := LoadWith(writeProg(t, `package main
import ("gogo/branch"; "gogo/sys")
func main() {
	if init := branch.Init(); sys.WideIdentity() {
		println(init, branch.Wide())
	} else {
		println(init, branch.Compact())
	}
	if !sys.WideIdentity() { println(branch.NegCompact()) } else { println(branch.NegWide()) }
	println(sys.WideIdentity())
}
`), libs)
	if err != nil {
		t.Fatal(err)
	}
	var compact []byte
	for _, wide := range []bool{false, true, false} {
		img, err := CompileWithOptions(p, CompileOptions{WideIdentity: wide})
		if err != nil {
			t.Fatal(err)
		}
		dis, err := Disassemble(img)
		if err != nil {
			t.Fatal(err)
		}
		for _, name := range []string{"Init", "Wide", "Compact", "NegWide", "NegCompact"} {
			want := name == "Init" || (strings.HasSuffix(name, "Wide") == wide)
			if strings.Contains(dis, "func branch."+name+" (") != want {
				t.Fatalf("wide=%v, wrong reachability for %s:\n%s", wide, name, dis)
			}
		}
		if !wide {
			if compact != nil && !bytes.Equal(compact, img) {
				t.Fatal("compiling wide mutated the shared program")
			}
			compact = img
		}
	}
}

func TestIdentityProfileRequirements(t *testing.T) {
	p, err := Load(writeProg(t, `package main
import ("gogo/sys"; "gogo/port")
func main() {
	if sys.WideIdentity() { port.Open("wide-driver", port.Host{}) } else { port.Open("compact-driver", port.Host{}) }
}`))
	if err != nil {
		t.Fatal(err)
	}
	for _, wide := range []bool{false, true} {
		options := CompileOptions{WideIdentity: wide}
		img, err := CompileWithOptions(p, options)
		if err != nil {
			t.Fatal(err)
		}
		want := "compact-driver"
		if wide {
			want = "wide-driver"
		}
		req, warnings := RequiresWithOptions(p, options)
		if !slices.Equal(req, []string{want}) || len(warnings) != 0 {
			t.Fatalf("wide=%v requirements %v, warnings %v", wide, req, warnings)
		}
		imageReq, err := ImageRequires(img)
		imageWant := []string{want}
		if wide {
			imageWant = append(imageWant, WideIdentityRequirement)
		}
		if err != nil || !slices.Equal(imageReq, imageWant) {
			t.Fatalf("wide=%v image requirements %v: %v", wide, imageReq, err)
		}
	}
}

func TestNodeIdentityProfiles(t *testing.T) {
	p, err := Load(writeProg(t, `package main
import ("gogo/node"; "gogo/actor")
func main() {
	register := node.Register
	println(register("echo", actor.Self()) == nil)
	node.Unregister("echo")
	p, e := node.Whereis("worker/2", "echo", 1000)
	println(p, e == nil, node.Self(), len(node.Nodes()))
	node.Subscribe()
	println(node.Listen(4370, "worker") == nil)
	println(node.ListenOpt(4370, node.Options{}) == nil)
	println(node.Connect("127.0.0.1", "worker") == nil)
	println(node.ConnectOpt("127.0.0.1", node.Options{}) == nil)
}`))
	if err != nil {
		t.Fatal(err)
	}
	for _, wide := range []bool{false, true} {
		img, err := CompileWithOptions(p, CompileOptions{WideIdentity: wide})
		if err != nil {
			t.Fatal(err)
		}
		dis, err := Disassemble(img)
		if err != nil {
			t.Fatal(err)
		}
		for _, name := range []string{"node.agent", "node.serverHandshake", "node.clientLink"} {
			if strings.Contains(dis, "func "+name+" (") == wide {
				t.Fatalf("wide=%v wrong legacy inclusion %s", wide, name)
			}
		}
		if strings.Contains(dis, "func peer.") != wide {
			t.Fatalf("wide=%v wrong peer inclusion", wide)
		}
		req, _ := ImageRequires(img)
		if slices.Contains(req, "node") || slices.Contains(req, "peer") || slices.Contains(req, WideIdentityRequirement) != wide {
			t.Fatalf("wide=%v driver requirements %v", wide, req)
		}
	}
}

func TestNodePeerUnsupportedOperations(t *testing.T) {
	for _, name := range []string{"Disconnect"} {
		for _, body := range []string{"node." + name + "()", "f := node." + name + "; f()"} {
			p, err := Load(writeProg(t, "package main\nimport \"gogo/node\"\nfunc main() { "+body+" }"))
			if err != nil {
				t.Fatal(err)
			}
			if _, err = Compile(p); err != nil {
				t.Fatal(err)
			}
			if img, err := CompileWithOptions(p, CompileOptions{WideIdentity: true}); img != nil || err == nil || !strings.Contains(err.Error(), "node."+name) {
				t.Fatalf("unsupported %s: %v", name, err)
			}
		}
	}
	p, err := Load(writeProg(t, `package main
import ("gogo/sys"; "gogo/node")
func main() { if !sys.WideIdentity() { node.Subscribe(); node.Disconnect() } }`))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := CompileWithOptions(p, CompileOptions{WideIdentity: true}); err != nil {
		t.Fatalf("unused legacy branch: %v", err)
	}
}

// A compact image carries nothing of the wide profile's code paths: no type
// rows for types only an unused on-demand function or a pruned wide branch
// names (gogo/node's peer adapter imports all of gogo/peer), and no dead
// "return nil" tail after a profile if whose selected branch returns. So a
// v1 program's image does not grow because the libraries gained a wide path.
func TestIdentityProfileCompactImage(t *testing.T) {
	sys, err := lib.StubFS.ReadFile("sys/sys.gg")
	if err != nil {
		t.Fatal(err)
	}
	libs := fakeLibs(t, map[string]string{
		"sys/sys.gg": string(sys),
		"branch/branch.gg": `//gogo:ondemand
package branch
import "gogo/sys"
type WideOnly struct{ A int }
type Compact struct{ A int }
type Unused struct{ A int }
func Make() any {
	if sys.WideIdentity() {
		return mkWide()
	} else {
		return Compact{A: 1}
	}
}
func mkWide() any { return WideOnly{A: 2} }
func unused() any { return Unused{A: 3} }
`,
	})
	p, err := LoadWith(writeProg(t, `package main
import "gogo/branch"
func main() { println(branch.Make() != nil) }
`), libs)
	if err != nil {
		t.Fatal(err)
	}
	for _, wide := range []bool{false, true} {
		img, err := CompileWithOptions(p, CompileOptions{WideIdentity: wide})
		if err != nil {
			t.Fatal(err)
		}
		if bytes.Contains(img, []byte("branch.Compact")) == wide {
			t.Errorf("wide=%v: row for branch.Compact present=%v", wide, wide)
		}
		if bytes.Contains(img, []byte("branch.WideOnly")) != wide {
			t.Errorf("wide=%v: row for branch.WideOnly present=%v", wide, !wide)
		}
		if bytes.Contains(img, []byte("branch.Unused")) {
			t.Errorf("wide=%v: row for a type only an unused on-demand function names", wide)
		}
		dis, err := Disassemble(img)
		if err != nil {
			t.Fatal(err)
		}
		_, body, _ := strings.Cut(dis, "func branch.Make (")
		body, _, _ = strings.Cut(body, "\nfunc ")
		if n := strings.Count(body, " RET "); !wide && n != 1 {
			t.Errorf("compact branch.Make has %d RETs (a dead tail after the profile if):\n%s", n, body)
		}
	}

	p, err = Load(writeProg(t, `package main
import "gogo/node"
func main() { println(node.Connect("10.0.0.1:4369", "b") == nil) }
`))
	if err != nil {
		t.Fatal(err)
	}
	img, err := Compile(p)
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"peer.DomainStatus", "peer.Event", "peer.FactoryOptions", "node.EventsLost"} {
		if bytes.Contains(img, []byte(name)) {
			t.Errorf("compact gogo/node image has a row for %s, which only the wide adapter uses", name)
		}
	}
}
