package main

import (
	"runtime"
	"strconv"
	"strings"
	"testing"
)

func layoutFor(t *testing.T, c Case) []*proc {
	t.Helper()
	h := &Host{Name: "local", IP: "127.0.0.1"}
	procs, err := layout(c, h, nil, func(_ *Host, name string) string { return "/run/" + name })
	if err != nil {
		t.Fatal(err)
	}
	return procs
}

// 48 CPU domains split over two processes; "cpu" pins the n-th domain of
// the case to CPU n-1 across both processes.
func TestLayoutProcsAndCPUPlacement(t *testing.T) {
	c := Case{Name: "cpu-w48-cpu", Topo: "cpu", Workers: 48, Procs: 2, Place: "cpu"}
	procs := layoutFor(t, c)
	if len(procs) != 2 || len(procs[0].domains) != 24 || len(procs[1].domains) != 24 || procs[0].id == procs[1].id {
		t.Fatalf("procs %d", len(procs))
	}
	last := procs[1].domains[23]
	if last.id != 24 || strings.Join(last.place, " ") != "--cpu 24:47" {
		t.Fatalf("last domain %d %v", last.id, last.place)
	}
	if strings.Join(procs[0].domains[0].place, " ") != "--cpu 1:0" {
		t.Fatalf("first domain %v", procs[0].domains[0].place)
	}
	if _, err := layout(Case{Topo: "cpu", Workers: 5, Procs: 2}, &Host{}, nil, func(*Host, string) string { return "" }); err == nil {
		t.Fatal("uneven split accepted")
	}
	plain := layoutFor(t, Case{Topo: "self", Workers: 4})
	if len(plain) != 1 || plain[0].domains[3].place != nil {
		t.Fatalf("OS placement pinned: %v", plain[0].domains[3].place)
	}
}

// numa-split: client domains on node 0, server domains on node 1, in both
// the same-process and the two-process topology.
func TestLayoutNUMASplit(t *testing.T) {
	if runtime.GOOS != "linux" {
		t.Skip("NUMA placement reads Linux sysfs")
	}
	nodes, err := nodeCPUs()
	if err != nil || len(nodes) < 2 {
		t.Skip("needs two NUMA nodes")
	}
	local := layoutFor(t, Case{Topo: "local", Workers: 4, Place: "numa-split"})[0]
	want := []string{"--numa 1:0", "--numa 2:0", "--numa 3:1", "--numa 4:1"}
	for i, d := range local.domains {
		if strings.Join(d.place, " ") != want[i] {
			t.Fatalf("domain %d: %v", d.id, d.place)
		}
	}
	split := layoutFor(t, Case{Topo: "loopback", Workers: 2, Place: "cpu-split"})
	if got := strings.Join(split[0].domains[1].place, " "); got != "--cpu 2:"+strconv.Itoa(nodes[1][1]) {
		t.Fatalf("server domain 2: %s", got)
	}
	same := layoutFor(t, Case{Topo: "local", Workers: 4, Place: "cpu-same"})[0]
	if got := strings.Join(same.domains[2].place, " "); got != "--cpu 3:"+strconv.Itoa(nodes[0][2]) {
		t.Fatalf("server domain 3: %s", got)
	}
}

// fanin: one server process holds every server domain; client domains are
// spread over Procs client processes that know only the server.
func TestLayoutFanin(t *testing.T) {
	procs := layoutFor(t, Case{Name: "fanin", Topo: "fanin", Workers: 4, Procs: 2})
	if len(procs) != 3 || procs[0].name != "server" || len(procs[0].domains) != 4 {
		t.Fatalf("procs %d", len(procs))
	}
	if procs[1].name != "client" || procs[2].name != "client2" || len(procs[1].domains) != 2 || len(procs[2].domains) != 2 {
		t.Fatalf("clients %s %s", procs[1].name, procs[2].name)
	}
	ids := map[string]bool{}
	for _, p := range procs {
		if ids[p.id] {
			t.Fatalf("duplicate peer id %s", p.id)
		}
		ids[p.id] = true
	}
	// client2's first domain (its id 1) calls server domain 2.
	found := false
	for _, s := range procs[2].domains[0].settings {
		found = found || s == "bench.domains=2"
	}
	if procs[2].domains[0].id != 1 || !found {
		t.Fatalf("client2 domain %d %v", procs[2].domains[0].id, procs[2].domains[0].settings)
	}
	if _, err := layout(Case{Topo: "fanin", Workers: 3, Procs: 2}, &Host{}, nil, func(*Host, string) string { return "" }); err == nil {
		t.Fatal("uneven fan-in accepted")
	}
}

func TestCPUListAndPorts(t *testing.T) {
	old := optCPUs
	defer func() { optCPUs = old }()
	optCPUs = map[string]string{"server": "2-9", "client": "10-15", "all": "0-31"}
	if cpuList("server") != "2-9" || cpuList("client3") != "10-15" || cpuList("a") != "0-31" {
		t.Fatal(cpuList("server"), cpuList("client3"), cpuList("a"))
	}
	if p1, p2 := freePort(), freePort(); p1 == p2 {
		t.Fatal("freePort repeated", p1)
	}
}
