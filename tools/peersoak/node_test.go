package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

func testSoak(t *testing.T) (*soak, *node) {
	t.Helper()
	tl, err := os.Create(filepath.Join(t.TempDir(), "timeline.jsonl"))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { tl.Close() })
	s := &soak{cfg: config{domains: 2}, tl: tl, start: time.Now(), totals: map[string]map[string]string{},
		viol: map[string]int{}, violEx: map[string][]string{}, warn: map[string]int{}, faults: map[string]int{}}
	n := &node{idx: 1, inc: 1, alive: true, budgetPeak: map[string]uint64{}, zeroSeen: map[string]bool{},
		domains: map[uint32]*domainState{1: {ops: map[string]uint64{}}, 2: {ops: map[string]uint64{}}},
		budgets: map[string]budgetLine{}, queue: map[string]uint64{}, blocking: map[string]uint64{}}
	s.nodes = []*node{n}
	return s, n
}

func TestLineClassification(t *testing.T) {
	s, n := testSoak(t)
	s.line(n, 1, 1, "[domain 1/2] soak stat role=call0 ops=5 ok=5 maxms=3")
	if n.domains[1].boot != 2 || n.domains[1].ops["call0"] != 5 || n.domains[1].lastProgress.IsZero() {
		t.Fatalf("stat not recorded: %+v", n.domains[1])
	}
	s.line(n, 1, 1, "[domain 2/1] soak VIOLATION kind=call-replay stream=x n=3 last=4")
	s.line(n, 1, 2, "[domain 2/1] gogo: actor <pid 7> crashed: panic in main.f")
	s.line(n, 1, 2, "==1==ERROR: AddressSanitizer: heap-use-after-free")
	s.line(n, 1, 2, "server rebuild_failed domain=1 boot=3 reason=not-ready")
	s.line(n, 0, 2, "server rebuild_failed domain=1 boot=3 reason=stale") // old incarnation
	for kind, want := range map[string]int{"app:call-replay": 1, "actor-crash": 1, "sanitizer": 1, "rebuild-failed": 1} {
		if s.viol[kind] != want {
			t.Fatalf("violation %s = %d, want %d (%v)", kind, s.viol[kind], want, s.viol)
		}
	}
}

func TestIdleObservation(t *testing.T) {
	s, n := testSoak(t)
	busy := "server budget node=domain.1.rx parent=process used=4400 peak=9000 limit=2097152 control=0 items=1 peak_items=2 item_limit=256 refused_data=0 refused_control=0"
	idle := "server budget node=domain.1.rx parent=process used=0 peak=9000 limit=2097152 control=0 items=0 peak_items=2 item_limit=256 refused_data=0 refused_control=0"
	s.line(n, 1, 2, idle) // outside a check window: ignored
	if n.zeroSeen["budget:domain.1.rx"] {
		t.Fatal("idle recorded outside a check window")
	}
	s.checking = true
	s.line(n, 1, 2, busy)
	if n.zeroSeen["budget:domain.1.rx"] || n.budgetPeak["domain.1.rx"] != 9000 {
		t.Fatal("busy node recorded as idle")
	}
	s.line(n, 1, 2, idle)
	s.line(n, 1, 2, "server budget node=tls parent=process used=131072 peak=131072 limit=unlimited control=0 items=2 peak_items=2 item_limit=unlimited refused_data=0 refused_control=0")
	s.line(n, 1, 2, "server budget node=process parent=- used=131072 peak=200000 limit=unlimited control=0 items=2 peak_items=9 item_limit=unlimited refused_data=0 refused_control=0")
	s.line(n, 1, 2, "server queue_frames=0 queue_bytes=0 queue_channels=0 channel_rejected=0 queue_rejected=0 budget_rejected=0 fenced_full=0 fenced_nomem=0 credit_requests=9 credit_grants=9 credit_received=9 credit_waiting=0 credit_buffers=1")
	if !n.zeroSeen["budget:domain.1.rx"] || !n.zeroSeen["budget:process-minus-tls"] || n.zeroSeen["queues"] {
		t.Fatalf("idle observations: %v", n.zeroSeen)
	}
}

func TestFaultGuard(t *testing.T) {
	s := &soak{cfg: config{quietPeriod: 5 * time.Minute, quiet: 20 * time.Second}}
	at := func(ms int64) time.Time { return time.UnixMilli(1_000_000*300_000 + ms) }
	for ms, want := range map[int64]bool{1000: false, 10000: true, 234000: true, 236000: false, 290000: false} {
		if got := s.faultAllowed(at(ms)); got != want {
			t.Fatalf("faultAllowed(%d) = %v", ms, got)
		}
	}
}

func TestSlope(t *testing.T) {
	if got := slope([][2]float64{{0, 100}, {1, 110}, {2, 120}}); got != 10 {
		t.Fatalf("slope = %v", got)
	}
	if got := slope([][2]float64{{0, 100}, {1, 110}}); got != 0 {
		t.Fatalf("short slope = %v", got)
	}
}
