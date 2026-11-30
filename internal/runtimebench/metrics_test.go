package runtimebench

import (
	"testing"
	"time"
)

func TestFailureAccounting(t *testing.T) {
	var m Measurements
	m.Add(time.Millisecond, true, false)
	m.Add(2*time.Millisecond, false, false)
	m.Add(time.Second, false, true)
	if m.Attempted != 3 || m.Completed != 1 || m.Failed != 2 || m.Timeouts != 1 || m.Latency.N != 3 {
		t.Fatalf("outcomes lost: %+v", m)
	}
	if m.Latency.Quantile(999) != uint64(time.Second) {
		t.Fatal("slow failed requests disappeared from tail latency")
	}
}

func TestHistogramBounds(t *testing.T) {
	for e := 0; e < 64; e++ {
		value := uint64(1) << e
		if e > 1 {
			value += value / 3
		}
		var h Histogram
		for i := 0; i < 1000; i++ {
			h.Add(value)
		}
		h.Add(^uint64(0))
		got := h.Quantile(500)
		if got < value || got-value > max(uint64(1), value/32) {
			t.Fatalf("bucket %d: got %d for %d", e, got, value)
		}
	}
	var empty Histogram
	if empty.Quantile(999) != 0 {
		t.Fatal("empty histogram has a sample")
	}
}
