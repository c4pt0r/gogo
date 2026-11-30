package compiler

import (
	"bytes"
	"slices"
	"strings"
	"testing"
)

func TestWideIdentityContract(t *testing.T) {
	for _, src := range []string{
		"package main\nfunc main() {}\n",
		"package main\ntype Packet struct { Value int }\nfunc main() { println(Packet{42}) }\n",
		"package main\nfunc main() { println(1.25) }\n",
	} {
		p, err := Load(writeProg(t, src))
		if err != nil {
			t.Fatal(err)
		}
		compact, err := Compile(p)
		if err != nil {
			t.Fatal(err)
		}
		plain, err := CompileWithOptions(p, CompileOptions{})
		if err != nil || !bytes.Equal(compact, plain) {
			t.Fatalf("default changed: %v", err)
		}
		wide, err := CompileWithOptions(p, CompileOptions{WideIdentity: true})
		if err != nil {
			t.Fatal(err)
		}
		req, _ := imgTrailer(t, wide)
		if words(wide)[1] != 15<<16|9 || slices.Index(req, WideIdentityRequirement) < 0 {
			t.Fatalf("wide format/requirements: %s %v", VersionString(words(wide)[1]), req)
		}
		oldReq, _ := imgTrailer(t, compact)
		for _, name := range oldReq {
			if !slices.Contains(req, name) {
				t.Errorf("lost requirement %q", name)
			}
		}
		if strings.Contains(src, "Packet") {
			for _, img := range [][]byte{compact, wide} {
				w := words(img)
				row := w[8+3*w[2]+2*w[7]:]
				c := w[8+3*w[2]+2*w[3]+row[1]:]
				shapeWords := uint32(0)
				if bytes.Equal(img, wide) {
					shapeWords = 1
				}
				if c[0]>>6 != 2+(c[1]+3)/4+shapeWords {
					t.Fatalf("own struct shape missing/wrong: %v", c[:2])
				}
			}
		}
	}
	p, err := Load(writeProg(t, "package main\nimport \"gogo/node\"\nfunc main() { println(node.Self()) }\n"))
	if err != nil {
		t.Fatal(err)
	}
	if img, err := CompileWithOptions(p, CompileOptions{WideIdentity: true}); img != nil || err == nil || !strings.Contains(err.Error(), "v1 gogo/node") {
		t.Fatalf("v1 accepted: %v", err)
	}
}

func TestWideRequirementMinor(t *testing.T) {
	for _, required := range []bool{false, true} {
		b := NewImageBuilder()
		f := b.AddFunc("main", 0, 1)
		b.SetFuncCode(f, []uint32{makeWord(OpRet, 0, 0, 0)})
		b.AddString(WideIdentityRequirement) // a string alone is not a requirement
		if required {
			b.SetRequires([]string{WideIdentityRequirement})
		}
		img, err := b.Bytes()
		if err != nil {
			t.Fatal(err)
		}
		want := uint32(15 << 16)
		if required {
			want |= 9
		}
		if words(img)[1] != want {
			t.Fatalf("format %x, want %x", words(img)[1], want)
		}
	}
}
