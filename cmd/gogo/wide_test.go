package main

import (
	"bytes"
	"encoding/binary"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// The target decides the identity: host builds wide, a board compact.
// The old -actor-identity is accepted when it says the same, and an
// error when it contradicts the target.
func TestBuildIdentityFollowsTarget(t *testing.T) {
	dir := t.TempDir()
	src, out := filepath.Join(dir, "main.gg"), filepath.Join(dir, "out.ggb")
	if err := os.WriteFile(src, []byte("package main\nfunc main() {}\n"), 0600); err != nil {
		t.Fatal(err)
	}
	read := func(args ...string) []byte {
		t.Helper()
		if err := build(append([]string{src, "-o", out}, args...)); err != nil {
			t.Fatal(err)
		}
		img, err := os.ReadFile(out)
		if err != nil {
			t.Fatal(err)
		}
		return img
	}
	wide := read()
	if binary.LittleEndian.Uint32(wide[4:]) != 15<<16|9 || !bytes.Contains(wide, []byte("wide_identity")) || !imageIsWide(wide) {
		t.Fatal("host image is not wide")
	}
	if !bytes.Equal(read("--target", "host", "-actor-identity", "wide"), wide) {
		t.Error("-actor-identity wide on host changed the image")
	}
	compact := read("--target", "sticks3")
	if imageIsWide(compact) || bytes.Contains(compact, []byte("wide_identity")) {
		t.Fatal("sticks3 image is wide")
	}
	if !bytes.Equal(read("--target", "cardputer", "-actor-identity", "compact"), compact) {
		t.Error("-actor-identity compact on a board changed the image")
	}
	// compact on host: a host runtime with the compact identity (the
	// transition), checked as host (gogo/peer allowed).
	if hc := read("-actor-identity", "compact"); !bytes.Equal(hc, compact) {
		t.Error("-actor-identity compact on host differs from the board's compact image")
	}
	before, _ := os.ReadFile(out)
	for _, c := range []struct{ args []string }{
		{[]string{"-actor-identity", "p2p"}},
		{[]string{"--target", "sticks3", "-actor-identity", "wide"}},
	} {
		err := build(append([]string{src, "-o", out}, c.args...))
		if err == nil || !strings.Contains(err.Error(), "compact or wide") && !strings.Contains(err.Error(), "contradicts target") {
			t.Errorf("gogo build %v: %v", c.args, err)
		}
	}
	if after, _ := os.ReadFile(out); !bytes.Equal(before, after) {
		t.Fatal("a refused build overwrote the output")
	}
}
