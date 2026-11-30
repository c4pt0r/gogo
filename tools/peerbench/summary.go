package main

import (
	"bufio"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"sort"
	"strings"
)

// summarize prints one markdown row per case of JSONL results: medians
// over repetitions (with the min..max range of the throughput), failures
// summed, and the load average reported before each repetition.
func summarize(paths []string, w io.Writer) error {
	type row struct {
		c                            Case
		tput, cpuOps, p50, p99, p999 []float64
		cpuPerOp                     []float64
		failed, attempted            float64
		loads                        []string
		errors                       int
	}
	rows := map[string]*row{}
	var order []string
	for _, path := range paths {
		f, err := os.Open(path)
		if err != nil {
			return err
		}
		sc := bufio.NewScanner(f)
		sc.Buffer(make([]byte, 1<<20), 1<<26)
		for sc.Scan() {
			var rec struct {
				Type       string             `json:"type"`
				Case       Case               `json:"case"`
				Completed  float64            `json:"completed_per_second"`
				CPUOps     float64            `json:"cpu_ops_per_second"`
				Latency    map[string]float64 `json:"latency_us"`
				CPUPerOp   *float64           `json:"cpu_us_per_completed"`
				Failed     float64            `json:"failed"`
				Attempted  float64            `json:"attempted"`
				LoadBefore map[string]string  `json:"load_before"`
			}
			if json.Unmarshal(sc.Bytes(), &rec) != nil || (rec.Type != "result" && rec.Type != "error") {
				continue
			}
			r := rows[rec.Case.Name]
			if r == nil {
				r = &row{c: rec.Case}
				rows[rec.Case.Name] = r
				order = append(order, rec.Case.Name)
			}
			if rec.Type == "error" {
				r.errors++
				continue
			}
			r.tput = append(r.tput, rec.Completed)
			r.cpuOps = append(r.cpuOps, rec.CPUOps)
			r.p50 = append(r.p50, rec.Latency["p50"])
			r.p99 = append(r.p99, rec.Latency["p99"])
			r.p999 = append(r.p999, rec.Latency["p999"])
			if rec.CPUPerOp != nil {
				r.cpuPerOp = append(r.cpuPerOp, *rec.CPUPerOp)
			}
			r.failed += rec.Failed
			r.attempted += rec.Attempted
			var hosts []string
			for h := range rec.LoadBefore {
				hosts = append(hosts, h)
			}
			sort.Strings(hosts)
			for _, h := range hosts {
				l := rec.LoadBefore[h]
				if i := strings.Index(l, "load average"); i >= 0 {
					l = strings.Fields(strings.ReplaceAll(l[i:], ",", ""))[2]
				}
				r.loads = append(r.loads, l)
			}
		}
		f.Close()
		if err := sc.Err(); err != nil {
			return err
		}
	}
	med := func(v []float64) float64 {
		if len(v) == 0 {
			return 0
		}
		s := append([]float64(nil), v...)
		sort.Float64s(s)
		return s[len(s)/2]
	}
	span := func(v []float64) string {
		if len(v) < 2 {
			return ""
		}
		s := append([]float64(nil), v...)
		sort.Float64s(s)
		return fmt.Sprintf(" (%.0f..%.0f)", s[0], s[len(s)-1])
	}
	fmt.Fprintln(w, "| case | topology | sec | W | load | ops/s (range) | p50 us | p99 us | p99.9 us | failed/attempted | CPU us/op | load avg |")
	fmt.Fprintln(w, "|---|---|---|--:|---|--:|--:|--:|--:|--:|--:|---|")
	for _, name := range order {
		r := rows[name]
		load := fmt.Sprintf("closed c%d", r.c.Conc)
		if r.c.Mode == "open" {
			load = fmt.Sprintf("open %d/s cap %d work %d", r.c.Rate, r.c.Conc, r.c.Work)
		}
		ops := med(r.tput)
		rng := span(r.tput)
		if r.c.Topo == "cpu" {
			ops = med(r.cpuOps)
			rng = span(r.cpuOps)
			load = "CPU loop"
		}
		if r.errors > 0 && len(r.tput) == 0 {
			fmt.Fprintf(w, "| %s | %s | %s | %d | %s | ERROR x%d | | | | | | |\n", name, r.c.Topo, r.c.Security, r.c.Workers, load, r.errors)
			continue
		}
		cpu := "-"
		if len(r.cpuPerOp) > 0 && r.c.Topo != "cpu" {
			cpu = fmt.Sprintf("%.1f", med(r.cpuPerOp))
		}
		lat := func(v []float64) string {
			if r.c.Topo == "cpu" {
				return "-"
			}
			return fmt.Sprintf("%.0f", med(v))
		}
		fmt.Fprintf(w, "| %s | %s | %s | %d | %s | %.0f%s | %s | %s | %s | %.0f/%.0f | %s | %s |\n",
			name, r.c.Topo, r.c.Security, r.c.Workers, load, ops, rng, lat(r.p50), lat(r.p99), lat(r.p999),
			r.failed, r.attempted, cpu, strings.Join(r.loads, " "))
	}
	return nil
}
