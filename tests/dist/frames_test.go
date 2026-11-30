package disttest

// Frame numbering, drops, refusals and the Calls table: each a case a
// review reproduced against an earlier protocol.

import (
	"encoding/binary"
	"fmt"
	"net"
	"strings"
	"testing"
	"time"
)

// A replayed frame number is refused (no second answer) and the link
// stays; a gap in the numbers is fine.
func TestReplayRefusedGapAccepted(t *testing.T) {
	srv, port := startServer(t)
	p, err := dial(t, port, "mallory", token)
	if err != nil {
		t.Fatal(err)
	}
	echo := p.whereis("echo")
	req, _ := p.request(tStr("once"))
	f := binary.LittleEndian.AppendUint32(hdr(fSend, p.server, p.self), echo)
	f = append(f, req...)
	p.send(f)
	p.sendNum(p.tx, f) // the same number again
	if p.recv(2000) == nil {
		t.Fatal("no answer")
	}
	if r := p.recv(500); r != nil {
		t.Errorf("a replayed frame was answered: %x", r)
	}
	p.tx += 1000 // a gap: frames were lost on the way
	if got := p.call(echo, tStr("after"), 2000); string(got) != string(tStr("after")) {
		t.Errorf("after a gap: %x", got)
	}
	noCrash(t, srv)
}

// A peer that stops reading while the server answers: when the server
// cannot queue an answer it ends the link (fail closed, book 20.6) rather
// than leave a gap. Every frame that did arrive is valid, the connection
// is closed, and the peer can connect again with a new session.
func TestSlowReaderEndsLink(t *testing.T) {
	srv, port := startServer(t)
	// A small receive buffer, so the kernel cannot absorb the answers; set
	// before connecting (dialBuffer).
	p, err := dialBuffer(t, port, "slowreader", token, 4096)
	if err != nil {
		t.Fatal(err)
	}
	echo := p.whereis("echo")
	// Socket buffers differ (Linux grows them to megabytes): send until
	// the server gives up on the link, or 4000 requests (12 MB) at most.
	big := tStr(strings.Repeat("x", 3000))
	for i := 0; i < 4000 && !srv.saw("down slowreader"); i++ {
		req, _ := p.request(big)
		f := binary.LittleEndian.AppendUint32(hdr(fSend, p.server, p.self), echo)
		p.send(append(f, req...))
	}
	srv.waitLine("down slowreader")
	for p.recv(1000) != nil { // fails the test on a bad frame
	}
	p.c.SetReadDeadline(time.Now().Add(3 * time.Second))
	if _, err := p.c.Read(make([]byte, 1)); err == nil || isTimeout(err) {
		t.Errorf("connection still open after the link ended: %v", err)
	}
	q, err := dial(t, port, "slowreader", token)
	if err != nil {
		t.Fatal(err)
	}
	if got := q.call(q.whereis("echo"), tStr("after"), 3000); string(got) != string(tStr("after")) {
		t.Errorf("new session after the overflow: %x", got)
	}
	noCrash(t, srv)
}

// saw reports whether n has printed line so far, without waiting.
func (n *node) saw(line string) bool {
	for _, l := range n.output() {
		if l == line {
			return true
		}
	}
	return false
}

func isTimeout(err error) bool {
	ne, ok := err.(net.Error)
	return ok && ne.Timeout()
}

// A board's burst beyond its link actor's queue loses messages, not the
// server.
func TestBurstKeepsLink(t *testing.T) {
	srv, port := startServer(t)
	b := start(t, "burst", fmt.Sprintf("test.server=127.0.0.1:%d", port))
	b.waitLine("echo after burst true")
	b.waitLine("end")
	for _, l := range b.output() {
		if strings.HasPrefix(l, "down") {
			t.Errorf("board: %s", l)
		}
	}
	noCrash(t, srv)
}

// A MONITOR of a PID on a node the server cannot reach: the DOWN comes
// back for that node, with a valid MAC (the link's own ids).
func TestMonitorUnroutable(t *testing.T) {
	srv, port := startServer(t)
	p, err := dial(t, port, "mallory", token)
	if err != nil {
		t.Fatal(err)
	}
	f := hdr(6, 999, p.self) // MONITOR, to node 999
	f = binary.LittleEndian.AppendUint32(f, p.calledBy)
	f = binary.LittleEndian.AppendUint32(f, 0x1236)
	f = binary.LittleEndian.AppendUint64(f, 77)
	p.send(f)
	r := p.recv(2000)
	if r == nil || r[0] != 8 || binary.LittleEndian.Uint16(r[4:]) != 999 {
		t.Fatalf("want DOWN from node 999, got %x", r)
	}
	if p.whereis("echo") == 0 {
		t.Error("link unusable after the DOWN")
	}
	noCrash(t, srv)
}

// A LINK to the door is refused: dropping the connection afterwards
// leaves the node serving new boards.
func TestLinkToDoorRefused(t *testing.T) {
	srv, port := startServer(t)
	p, err := dial(t, port, "mallory", token)
	if err != nil {
		t.Fatal(err)
	}
	f := hdr(3, p.server, p.self) // LINK from our PID to the door
	f = binary.LittleEndian.AppendUint32(f, p.calledBy)
	f = binary.LittleEndian.AppendUint32(f, 0)
	p.send(f)
	if r := p.recv(2000); r == nil || r[0] != 5 {
		t.Errorf("want EXIT (refused), got %x", r)
	}
	p.c.Close()
	srv.waitLine("down mallory")
	q, err := dial(t, port, "honest", token)
	if err != nil {
		t.Fatalf("a new board cannot join: %v", err)
	}
	if q.whereis("echo") == 0 {
		t.Error("echo not found")
	}
	srv.kill()
	if strings.Contains(srv.errs, "crashed") {
		t.Errorf("server stderr:\n%s", srv.errs)
	}
}

// A named int and floats in interfaces cross both ways, from an image
// with pointers and one without. (boxer5 was a 15.5 image, its boxes
// unflagged, until gogo/node's actor.Call made every node program 15.7.)
func TestBoxesAndFloats(t *testing.T) {
	for _, prog := range []string{"boxer5", "boxer"} {
		srv, port := startServer(t)
		b := start(t, prog, fmt.Sprintf("test.server=127.0.0.1:%d", port))
		b.waitLine("dir true 3")
		b.waitLine("float true true")
		b.waitLine("struct true true true")
		b.waitLine("end")
		noCrash(t, srv)
	}
}

// More Calls than the board's table: none waits for its timeout when the
// server goes: each fails with errors.NoConnection.
func TestCallsBeyondTable(t *testing.T) {
	srv, port := startServer(t)
	b := startVM(t, "caller", []string{"--max-links", "1"}, fmt.Sprintf("test.server=127.0.0.1:%d", port))
	b.waitLine("calling")
	srv.kill()
	b.waitLine("lost 12")
}

// vm.max_actors past 61440 would put the actor table over the remote PIDs
// and turn node links off (every Connect failed with Busy): it stops at
// 61440, said, and the node connects.
func TestMaxActorsKeepsLinks(t *testing.T) {
	_, port := startServer(t)
	b := startVM(t, "caller", []string{"--max-actors", "65520"}, fmt.Sprintf("test.server=127.0.0.1:%d", port))
	b.waitLine("connect true")
}

// node.max_links past what a board can hold (2048 on gogovm_mcu: link
// tables of about 200 KB in a 160 KB arena) failed every Connect with
// Busy; it is cut to what fits (said) and the node connects.
func TestMaxLinksFitsBoard(t *testing.T) {
	_, port := startServer(t)
	b := startVM(t, "caller", []string{"--max-links", "2048"}, fmt.Sprintf("test.server=127.0.0.1:%d", port))
	b.waitLine("connect true")
}

// An exported actor's exit sends nothing; a node that later sends to it
// gets a GONE for that PID, and no other node hears of it.
func TestGoneOnUse(t *testing.T) {
	srv, port := startServer(t)
	a, err := dial(t, port, "a", token)
	if err != nil {
		t.Fatal(err)
	}
	b, err := dial(t, port, "b", token)
	if err != nil {
		t.Fatal(err)
	}
	v := a.whereis("victim3")
	send := func(body []byte) {
		f := binary.LittleEndian.AppendUint32(hdr(fSend, a.server, a.self), v)
		a.send(append(f, body...))
	}
	send(tStr("die"))
	gone := func(p *peer, ms int) bool {
		deadline := time.Now().Add(time.Duration(ms) * time.Millisecond)
		for time.Now().Before(deadline) {
			r := p.recv(int(time.Until(deadline)/time.Millisecond) + 1)
			if r == nil {
				return false
			}
			if r[0] == 10 && len(r) == 10 && binary.LittleEndian.Uint32(r[6:]) == v {
				return true
			}
		}
		return false
	}
	if gone(a, 500) {
		t.Error("GONE at the exit")
	}
	send(tStr("again"))
	if !gone(a, 2000) {
		t.Error("no GONE after a send to the dead PID")
	}
	if gone(b, 500) {
		t.Error("another node heard of it")
	}
	noCrash(t, srv)
}

// The last frame number (0xFFFFFFFF) is taken, then the link ends: it
// never stays up refusing every later frame.
func TestLastFrameNumberEndsLink(t *testing.T) {
	srv, port := startServer(t)
	p, err := dial(t, port, "spent", token)
	if err != nil {
		t.Fatal(err)
	}
	p.whereis("echo")
	body := binary.LittleEndian.AppendUint32(hdr(fSend, p.server, p.self), 0)
	p.sendNum(0xFFFFFFFF, append(body, tNil))
	srv.waitLine("down spent")
	noCrash(t, srv)
}

// A struct from another node that holds a struct of a type the receiver
// never names itself (declared in a //gogo:ondemand file, only as a field
// type): the receiver's image has a row for it, so the message decodes
// instead of being dropped as an unknown type.
func TestNestedOnDemandStruct(t *testing.T) {
	port := freePort(t)
	srv := start(t, "odrx", fmt.Sprintf("test.port=%d", port))
	srv.waitLine("listening")
	p, err := dial(t, port, "sender", token)
	if err != nil {
		t.Fatal(err)
	}
	report := own("odrx/od.Report", tStr("weekly"), own("odrx/od.Stats", tInt32(3), tInt32(4)))
	if got := p.call(p.whereis("rx"), report, 3000); string(got) != string(tStr("weekly")) {
		t.Errorf("Report with a nested Stats: got %x", got)
	}
	noCrash(t, srv)
}
