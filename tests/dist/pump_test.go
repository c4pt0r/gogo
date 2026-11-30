package disttest

import (
	"context"
	_ "embed"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"gogotools/compiler"
)

//go:embed hardware/pump/main.gg
var pumpSource string

// Exercise the actual non-carrier pump used by ESP32. A fake TCP actor
// never acknowledges Outs, or explicitly refuses one. No real socket is
// needed to hit the otherwise timing-dependent backpressure paths.
func TestPumpTransportFailure(t *testing.T) {
	dir := t.TempDir()
	files, err := filepath.Glob("../../lib/node/*.gg")
	if err != nil {
		t.Fatal(err)
	}
	for _, file := range files {
		b, err := os.ReadFile(file)
		if err != nil {
			t.Fatal(err)
		}
		b = []byte(strings.Replace(string(b), "package node", "package main", 1))
		if err := os.WriteFile(filepath.Join(dir, filepath.Base(file)), b, 0600); err != nil {
			t.Fatal(err)
		}
	}

	if err := os.WriteFile(filepath.Join(dir, "testmain.gg"), []byte(pumpSource), 0600); err != nil {
		t.Fatal(err)
	}
	p, err := compiler.Load(dir)
	if err != nil {
		t.Fatal(err)
	}
	b, err := compiler.Compile(p)
	if err != nil {
		t.Fatal(err)
	}
	img := filepath.Join(dir, "pump.ggb")
	if err := os.WriteFile(img, b, 0600); err != nil {
		t.Fatal(err)
	}
	for _, env := range []string{"GOGO_VM", "GOGO_VM_MCU"} {
		t.Run(env, func(t *testing.T) {
			vm := os.Getenv(env)
			if vm == "" {
				t.Skip(env + " not set")
			}
			ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
			defer cancel()
			cmd := exec.CommandContext(ctx, vm, img)
			out, err := cmd.Output()
			if err != nil {
				if exit, ok := err.(*exec.ExitError); ok {
					t.Logf("pump stderr: %s", exit.Stderr)
				}
				t.Fatalf("pump: %v: %s", err, out)
			}
			if string(out) != "pump failed explicitly\npump failed explicitly\n" {
				t.Fatalf("output: %s", out)
			}
		})
	}
}
