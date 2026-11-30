// Package runtimebench supplies bounded measurements shared by the baseline
// runner and the real-socket reference-client workload. It is not runtime code.
package runtimebench

import (
	"math/bits"
	"time"
)

// Histogram uses 32 subdivisions per power of two. Quantiles are upper
// bounds with <=3.125% bucket width (one nanosecond at the low end).
type Histogram struct {
	bins [64 * 32]uint64
	N    uint64
	Max  uint64
}

func (h *Histogram) Add(ns uint64) {
	if ns == 0 {
		ns = 1
	}
	e := bits.Len64(ns) - 1
	base := uint64(1) << e
	var part uint64
	if e >= 5 {
		part = (ns - base) >> (e - 5)
	} else {
		part = (ns - base) << (5 - e)
	}
	h.bins[e*32+int(part)]++
	h.N++
	h.Max = max(h.Max, ns)
}

func (h *Histogram) Quantile(thousandths uint64) uint64 {
	if h.N == 0 {
		return 0
	}
	rank := (h.N*thousandths + 999) / 1000
	var n uint64
	for i, count := range h.bins {
		n += count
		if n < rank {
			continue
		}
		e, p := i/32, uint64(i%32)
		upper := uint64(1) << e
		if e >= 5 {
			width := uint64(1) << (e - 5)
			if e == 63 && p == 31 {
				return h.Max
			}
			upper += (p+1)*width - 1
		} else {
			upper += p >> (5 - e)
		}
		return min(upper, h.Max)
	}
	return h.Max
}

func (h *Histogram) Summary() map[string]uint64 {
	return map[string]uint64{"p50": h.Quantile(500), "p99": h.Quantile(990), "p999": h.Quantile(999), "max": h.Max}
}

type Measurements struct {
	Latency                      Histogram
	Attempted, Completed, Failed uint64
	Timeouts                     uint64
}

// Include failed requests in latency as well as throughput denominators.
// Timeouts are a subset of Failed, not an additional attempted request.
func (m *Measurements) Add(elapsed time.Duration, success, timeout bool) {
	m.Attempted++
	m.Latency.Add(uint64(max(elapsed, 0)))
	if success {
		m.Completed++
	} else {
		m.Failed++
		if timeout {
			m.Timeouts++
		}
	}
}

func (m *Measurements) Result(name string, elapsed, warmup time.Duration) map[string]any {
	return map[string]any{
		"type": "result", "case": name, "unit": "call_round_trip", "load_model": "closed_loop",
		"elapsed_ns": elapsed.Nanoseconds(), "warmup_ns": warmup.Nanoseconds(),
		"attempted": m.Attempted, "completed": m.Completed, "failed": m.Failed, "timeouts": m.Timeouts,
		"offered_per_second":   float64(m.Attempted) / elapsed.Seconds(),
		"completed_per_second": float64(m.Completed) / elapsed.Seconds(),
		"latency_ns":           m.Latency.Summary(),
		"transport_drops":      nil, // timeout cannot distinguish a drop from a delayed/lost reply
	}
}
