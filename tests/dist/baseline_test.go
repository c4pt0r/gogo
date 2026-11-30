package disttest

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"strconv"
	"strings"
	"testing"
	"time"

	"gogotools/internal/runtimebench"
)

// Unlike the adversarial test client's convenience helpers, these calls
// propagate read/write/timeout errors so unsuccessful operations remain in
// the performance report. This is a Go reference client driving real gogo
// Request/Reply, codec and Actor execution, not a Go echo server.
func baselineRead(p *peer) ([]byte, error) {
	for {
		if len(p.buf) >= 2 {
			n := int(binary.LittleEndian.Uint16(p.buf))
			if n+2 > 4096 {
				return nil, fmt.Errorf("frame too large: %d", n)
			}
			if len(p.buf) >= n+2 {
				frame := append([]byte(nil), p.buf[2:n+2]...)
				p.buf = p.buf[n+2:]
				body, ok := p.check(frame)
				if !ok || len(body) < 6 {
					return nil, fmt.Errorf("invalid frame")
				}
				return body, nil
			}
		}
		buf := make([]byte, 4096)
		n, err := p.c.Read(buf)
		p.buf = append(p.buf, buf[:n]...)
		if n == 0 && err != nil {
			return nil, err
		}
	}
}

func baselineCall(p *peer, target uint16, pid uint32, body []byte) ([]byte, error) {
	if err := p.c.SetDeadline(time.Now().Add(time.Second)); err != nil {
		return nil, err
	}
	request, serial := p.request(body)
	frame := binary.LittleEndian.AppendUint32(hdr(fSend, target, p.self), pid)
	frame = append(frame, request...)
	p.tx++
	num := binary.LittleEndian.AppendUint32(nil, p.tx)
	tag := mac(p.key, num, le16(int(p.self)), frame)[:tagLen]
	wire := append(le16(len(num)+len(frame)+len(tag)), num...)
	wire = append(append(wire, frame...), tag...)
	for len(wire) > 0 {
		n, err := p.c.Write(wire)
		if err != nil {
			return nil, err
		}
		if n == 0 {
			return nil, io.ErrNoProgress
		}
		wire = wire[n:]
	}
	for {
		r, err := baselineRead(p)
		if err != nil {
			return nil, err
		}
		if r[0] == fReply && len(r) >= 18 && binary.LittleEndian.Uint16(r[2:]) == p.self &&
			binary.LittleEndian.Uint16(r[4:]) == target && binary.LittleEndian.Uint32(r[6:]) == p.calledBy &&
			binary.LittleEndian.Uint64(r[10:]) == serial {
			return r[18:], nil
		}
	}
}

func baselineWhereis(t *testing.T, p *peer, target uint16) uint32 {
	t.Helper()
	r, err := baselineCall(p, target, 0, own("node.whereisReq", tStr("echo")))
	if err != nil || len(r) < 6 || r[0] != tPID {
		t.Fatalf("echo lookup: %x, %v", r, err)
	}
	node, n := binary.Uvarint(r[1:])
	if n <= 0 || node != uint64(target) || len(r) != 1+n+4 {
		t.Fatalf("invalid echo PID: %x", r)
	}
	return binary.LittleEndian.Uint32(r[1+n:])
}

func TestRuntimeBaseline(t *testing.T) {
	path := os.Getenv("GOGO_BASELINE_OUT")
	if path == "" {
		t.Skip("opt-in performance baseline: make bench-runtime")
	}
	ms := func(key string, min int) time.Duration {
		n, err := strconv.Atoi(os.Getenv(key))
		if err != nil || n < min || n > 3600000 {
			t.Fatalf("invalid %s", key)
		}
		return time.Duration(n) * time.Millisecond
	}
	duration, warmup := ms("GOGO_BASELINE_MS", 1), ms("GOGO_BASELINE_WARMUP_MS", 0)
	file, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	encoder := json.NewEncoder(file)
	server, port := startServer(t)
	p, err := dial(t, port, "bench-client", token)
	if err != nil {
		t.Fatal(err)
	}
	defer p.c.Close()
	payload := tStr(strings.Repeat("x", 64))
	measure := func(name string, target uint16, processes map[string]int) {
		t.Helper()
		pid := baselineWhereis(t, p, target)
		for until := time.Now().Add(warmup); time.Now().Before(until); {
			value, err := baselineCall(p, target, pid, payload)
			if err != nil || !bytes.Equal(value, payload) {
				t.Fatalf("%s warmup: %v, reply %x", name, err, value)
			}
		}
		before := map[string]runtimebench.ProcessSnapshot{}
		for name, pid := range processes {
			before[name] = runtimebench.Snapshot(pid)
		}
		var m runtimebench.Measurements
		start := time.Now()
		for time.Since(start) < duration {
			at := time.Now()
			value, err := baselineCall(p, target, pid, payload)
			var networkErr net.Error
			timeout := errors.As(err, &networkErr) && networkErr.Timeout()
			m.Add(time.Since(at), err == nil && bytes.Equal(value, payload), timeout)
		}
		elapsed := time.Since(start)
		result := m.Result(name, elapsed, warmup)
		resources := map[string]any{}
		for name, pid := range processes {
			resources[name] = runtimebench.ProcessDelta(before[name], runtimebench.Snapshot(pid))
		}
		result["processes"] = resources
		result["payload_bytes"] = 64
		result["client"] = "Go wire reference client; one outstanding Request/Reply; includes client HMAC/codec"
		result["transport"] = "v1 authenticated TCP on loopback; no TLS"
		result["carrier"] = "owner-thread hostnet"
		if os.Getenv("GOGO_DIST_REACTOR") == "1" {
			result["carrier"] = "separate reactor thread"
		}
		if err := encoder.Encode(result); err != nil {
			t.Fatal(err)
		}
		if m.Completed == 0 || m.Failed != 0 {
			t.Errorf("%s: %d completed, %d failed (retained in report)", name, m.Completed, m.Failed)
		}
	}
	measure("remote_call", p.server, map[string]int{"server": server.cmd.Process.Pid, "client": os.Getpid()})
	leaf := start(t, "bench_leaf", fmt.Sprintf("test.server=127.0.0.1:%d", port))
	leaf.waitLine("ready")
	if err := p.c.SetDeadline(time.Now().Add(5 * time.Second)); err != nil {
		t.Fatal(err)
	}
	var leafID uint16
	for leafID == 0 {
		body, err := baselineRead(p)
		if err != nil {
			t.Fatal(err)
		}
		if body[0] == 12 && len(body) >= 8 && string(body[8:]) == "bench-leaf" {
			leafID = binary.LittleEndian.Uint16(body[6:])
		}
	}
	measure("star_relay_call", leafID, map[string]int{
		"relay": server.cmd.Process.Pid, "leaf": leaf.cmd.Process.Pid, "client": os.Getpid(),
	})
}
