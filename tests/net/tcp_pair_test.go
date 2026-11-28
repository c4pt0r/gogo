package nettest

import (
	"io"
	"strings"
	"testing"

	"gogotools/tests/net/sim"
)

// pairMAC is the address each of two linked VMs sees for the other (both
// VMs have sim.VMMAC).
var pairMAC = sim.MAC{2, 0, 0, 0, 0, 0x77}

// pairRelay links two VMs: it answers their ARP requests for each other
// and passes every IP frame to the other VM, until both are idle. A VM
// that has exited is skipped.
func pairRelay(t *testing.T, vms [2]*sim.VM, out [2][][]byte) {
	t.Helper()
	for len(out[0])+len(out[1]) > 0 {
		var next [2][][]byte
		for from := 0; from < 2; from++ {
			for _, f := range out[from] {
				p, err := sim.Decode(f)
				if err != nil {
					t.Fatalf("frame from VM %d: %v", from, err)
				}
				to, frame := 1-from, f
				if p.ARP != nil {
					if p.ARP.Op != sim.ARPRequest {
						continue
					}
					to = from
					frame = sim.ARPFrame(sim.ARP{Op: sim.ARPReply, SHA: pairMAC, SPA: p.ARP.TPA, THA: p.ARP.SHA, TPA: p.ARP.SPA})
				} else {
					frame = append([]byte(nil), f...)
					copy(frame[0:6], sim.VMMAC[:])
					copy(frame[6:12], pairMAC[:])
				}
				if vms[to].Closed() {
					continue
				}
				fs, err := vms[to].Exchange(frame)
				if err != nil && err != io.EOF {
					t.Fatalf("VM %d: %v", to, err)
				}
				next[to] = append(next[to], fs...)
			}
		}
		out = next
	}
}

// Two gogo stacks against each other: the reader stops reading for 110 s
// while the sender has 17 KB left to send. The reader's stack closes its
// window instead of refusing segments silently, the sender's stack
// probes the closed window for as long as the reader's answers (it does
// not give up after its 6 retransmissions, 39 s), and the window update
// when the reader drains restarts the transfer at once: every byte
// arrives, in order, and both ends close normally.
func TestTCPPairStalledReader(t *testing.T) {
	vms := [2]*sim.VM{start(t, "tcp_pair_sender"), start(t, "tcp_pair_reader")}
	for ms := uint32(0); ms < 400000 && !(vms[0].Closed() && vms[1].Closed()); ms += 10 {
		var out [2][][]byte
		for i, v := range vms {
			if v.Closed() {
				continue
			}
			fs, err := v.Advance(10)
			if err != nil && err != io.EOF {
				t.Fatalf("VM %d: %v", i, err)
			}
			out[i] = fs
		}
		pairRelay(t, vms, out)
	}
	for i, v := range vms {
		if !v.Closed() {
			t.Fatalf("VM %d still running at 400 s", i)
		}
	}
	send, read := vms[0].Stdout.String(), vms[1].Stdout.String()
	if !strings.HasPrefix(send, "listen true\nsent 20000 closed 0 ") {
		t.Errorf("sender:\n%s", send)
	}
	if !strings.HasPrefix(read, "dial true\nconnected\nawake ") || !strings.Contains(read, "\ngot 20000 bad 0 closed 0 ") ||
		!strings.HasSuffix(read, "\ndone\n") {
		t.Errorf("reader:\n%s", read)
	}
	t.Logf("sender:\n%sreader:\n%s", send, read)
}
