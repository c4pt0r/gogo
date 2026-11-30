// runtimebench builds one bytecode fixture and records separated workloads
// as JSONL. Run from the repository root (make bench-runtime).
package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"time"

	"gogotools/compiler"
)

func command(name string, args ...string) string {
	b, err := exec.Command(name, args...).Output()
	if err != nil {
		return "unavailable: " + err.Error()
	}
	return strings.TrimSpace(string(b))
}

func fileText(path string) string {
	b, err := os.ReadFile(path)
	if err != nil {
		return "unavailable"
	}
	return strings.TrimSpace(string(b))
}

func hash(path string) string {
	b, err := os.ReadFile(path)
	if err != nil {
		return "unavailable"
	}
	h := sha256.Sum256(b)
	return hex.EncodeToString(h[:])
}

func run() error {
	core := flag.String("core", "build/bench_vm", "C baseline executable")
	out := flag.String("out", "build/runtime-baseline.jsonl", "JSONL result file (replaced)")
	duration := flag.Duration("duration", 3*time.Second, "measurement time per case")
	warmup := flag.Duration("warmup", 500*time.Millisecond, "warmup time per case")
	actors := flag.Int("actors", 32, "scheduler actors (2..4096)")
	network := flag.Bool("network", true, "also measure TCP remote Call and star relay")
	flag.Parse()
	if *duration < time.Millisecond || *duration > time.Hour || *warmup < 0 || *warmup > time.Hour || *actors < 2 || *actors > 4096 {
		return fmt.Errorf("invalid duration, warmup, or actor count")
	}
	if err := os.MkdirAll(filepath.Dir(*out), 0o755); err != nil {
		return err
	}
	file, err := os.Create(*out)
	if err != nil {
		return err
	}
	defer file.Close()
	encoder := json.NewEncoder(file)
	write := func(v any) error { return encoder.Encode(v) }
	vm := os.Getenv("GOGO_VM")
	cpu := "unavailable"
	for _, line := range strings.Split(fileText("/proc/cpuinfo"), "\n") {
		if strings.HasPrefix(line, "model name") {
			cpu = strings.TrimSpace(strings.SplitN(line, ":", 2)[1])
			break
		}
	}
	if err := write(map[string]any{
		"type": "environment", "schema": 1, "utc": time.Now().UTC().Format(time.RFC3339),
		"git_head": command("git", "rev-parse", "HEAD"), "worktree": command("git", "status", "--short"),
		"go": runtime.Version(), "os": runtime.GOOS, "arch": runtime.GOARCH,
		"kernel": command("uname", "-sr"), "cpu": cpu, "logical_cpus": runtime.NumCPU(),
		"clock_ticks_per_second": command("getconf", "CLK_TCK"),
		"cgroup_cpu_max":         fileText("/sys/fs/cgroup/cpu.max"),
		"cgroup_cpuset":          fileText("/sys/fs/cgroup/cpuset.cpus.effective"),
		"c_flags":                fileText(filepath.Join(filepath.Dir(*core), ".cflags")),
		"core_sha256":            hash(*core), "vm_sha256": hash(vm),
		"host_reactor": os.Getenv("GOGO_DIST_REACTOR") == "1",
		"duration_ms":  duration.Milliseconds(), "warmup_ms": warmup.Milliseconds(), "actors": *actors,
		"quantiles": "log histogram upper bounds; 32 buckets/power of two; <=3.125% bucket width",
		"load_note": "closed-loop service baseline; not an open-loop saturation/SLO test; no CPU affinity forced",
	}); err != nil {
		return err
	}
	tmp, err := os.MkdirTemp("", "gogo-runtimebench-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(tmp)
	program, err := compiler.Load("runtime/server/bench/prog")
	if err != nil {
		return err
	}
	image, err := compiler.Compile(program)
	if err != nil {
		return err
	}
	imagePath := filepath.Join(tmp, "bench.ggb")
	if err := os.WriteFile(imagePath, image, 0o600); err != nil {
		return err
	}
	if err := write(map[string]any{"type": "fixture", "image_sha256": hash(imagePath)}); err != nil {
		return err
	}
	for _, name := range []string{"clock_overhead", "scheduler_uniform", "scheduler_hot", "scheduler_sleepers", "local_send", "codec_encode", "codec_decode"} {
		ctx, cancel := context.WithTimeout(context.Background(), *duration+*warmup+30*time.Second)
		cmd := exec.CommandContext(ctx, *core, imagePath, name, fmt.Sprint(*actors), fmt.Sprint(duration.Milliseconds()), fmt.Sprint(warmup.Milliseconds()))
		var stderr bytes.Buffer
		cmd.Stderr = &stderr
		data, runErr := cmd.Output()
		cancel()
		if len(data) > 0 {
			var result map[string]any
			if err := json.Unmarshal(data, &result); err != nil {
				return fmt.Errorf("%s invalid result: %w", name, err)
			}
			if err := write(result); err != nil {
				return err
			}
		}
		if runErr != nil {
			_ = write(map[string]any{"type": "error", "case": name, "error": runErr.Error(), "stderr": stderr.String()})
			return fmt.Errorf("%s: %w: %s", name, runErr, stderr.String())
		}
		fmt.Fprintln(os.Stderr, "baseline:", name, "recorded")
	}
	if *network {
		if vm == "" {
			return fmt.Errorf("GOGO_VM is required for network baselines")
		}
		rpcOut := filepath.Join(tmp, "rpc.jsonl")
		ctx, cancel := context.WithTimeout(context.Background(), 2*(*duration+*warmup)+90*time.Second)
		defer cancel()
		cmd := exec.CommandContext(ctx, "go", "test", "-count=1", "-run", "^TestRuntimeBaseline$", "./tests/dist/")
		cmd.Env = append(os.Environ(), "GOGO_BASELINE_OUT="+rpcOut,
			"GOGO_BASELINE_MS="+fmt.Sprint(duration.Milliseconds()), "GOGO_BASELINE_WARMUP_MS="+fmt.Sprint(warmup.Milliseconds()))
		data, runErr := cmd.CombinedOutput()
		results, readErr := os.ReadFile(rpcOut)
		if readErr == nil {
			if _, err := file.Write(results); err != nil {
				return err
			}
		}
		if runErr != nil {
			_ = write(map[string]any{"type": "error", "case": "network", "error": runErr.Error(), "output": string(data)})
			return fmt.Errorf("network: %w: %s", runErr, data)
		}
		if readErr != nil {
			return fmt.Errorf("network finished without results: %w", readErr)
		}
		if len(bytes.Split(bytes.TrimSpace(results), []byte{'\n'})) != 2 {
			return fmt.Errorf("network must record both direct and relay cases")
		}
		fmt.Fprintln(os.Stderr, "baseline: remote Call and star relay recorded")
	}
	fmt.Fprintln(os.Stderr, "baseline results:", *out)
	return file.Sync()
}

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
