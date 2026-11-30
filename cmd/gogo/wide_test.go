package main

import (
	"bytes"
	"encoding/binary"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestBuildActorIdentity(t *testing.T) {
	dir := t.TempDir()
	src, out := filepath.Join(dir, "main.gg"), filepath.Join(dir, "out.ggb")
	if err := os.WriteFile(src, []byte("package main\nfunc main() {}\n"), 0600); err != nil {
		t.Fatal(err)
	}
	var compact []byte
	for _, mode := range []string{"", "compact", "wide"} {
		args := []string{src, "-o", out}
		if mode != "" {
			args = append(args, "-actor-identity", mode)
		}
		if err := build(args); err != nil {
			t.Fatal(err)
		}
		img, err := os.ReadFile(out)
		if err != nil {
			t.Fatal(err)
		}
		switch mode {
		case "":
			compact = img
		case "compact":
			if !bytes.Equal(compact, img) {
				t.Fatal("compact changed")
			}
		case "wide":
			if binary.LittleEndian.Uint32(img[4:]) != 15<<16|9 || !bytes.Contains(img, []byte("wide_identity")) {
				t.Fatal("wide image missing format/capability")
			}
		}
	}
	before, err := os.ReadFile(out)
	if err != nil {
		t.Fatal(err)
	}
	if err := build([]string{src, "-o", out, "-actor-identity", "p2p"}); err == nil || !strings.Contains(err.Error(), "compact or wide") {
		t.Fatalf("invalid mode accepted: %v", err)
	}
	after, err := os.ReadFile(out)
	if err != nil || !bytes.Equal(before, after) {
		t.Fatal("invalid mode overwrote output")
	}
}
