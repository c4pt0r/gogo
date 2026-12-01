//go:build gogohost

// Host tests of frame.gg, run by tests/lib_test.go (TestLibHost) on a copy
// of lib/ as Go module gogo; the build tag keeps them out of the
// repository's module, where frame.gg is not Go source. The frames
// themselves are written and read on the VM (tests/golden/journal_*).

package journal

import (
	"encoding/binary"
	"hash/crc32"
	"math/rand"
	"testing"
)

// frameCRC is the CRC a frame header carries for payload p, from the
// split-table code of frame.gg.
func frameCRC(p []byte) uint32 {
	lo, hi := crcLen(len(p))
	for _, b := range p {
		lo, hi = crcByte(lo, hi, int(b))
	}
	return uint32(lo^0xffff) | uint32(hi^0xffff)<<16
}

func TestFrameCRC(t *testing.T) {
	r := rand.New(rand.NewSource(1))
	for n := 0; n < 300; n++ {
		p := make([]byte, n)
		r.Read(p)
		hdr := binary.LittleEndian.AppendUint32(nil, uint32(n))
		want := crc32.ChecksumIEEE(append(hdr, p...))
		if got := frameCRC(p); got != want {
			t.Fatalf("len %d: crc %08x, want %08x", n, got, want)
		}
	}
	// Every intermediate value stays below 2^30 (no boxed ints on the VM).
	lo, hi := 0xffff, 0xffff
	for i := 0; i < 1<<16; i++ {
		lo, hi = crcByte(lo, hi, i&0xff)
		if lo < 0 || lo > 0xffff || hi < 0 || hi > 0xffff {
			t.Fatalf("step %d: lo %x hi %x out of 16 bits", i, lo, hi)
		}
	}
}
