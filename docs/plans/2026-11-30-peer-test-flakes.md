# Peer test flakes: identity diagnostics and TLS network rejection

Two intermittent failures, both on unmodified main. Both were test timing
assumptions; no runtime race was found, so only the tests changed.

## test_peer_tls_network.c (expired pending handshake, old line 183)

The rejection group connected, wrote one byte and then expected exactly two
zero-timeout `server_peer_network_step` calls to have accepted the socket
(`pending == 1`). `connect()` returning does not make the listener readable:
macOS loopback completes the passive open asynchronously. A standalone probe
(connect, then `poll(listener, 0)`) misses 8 of 20000 idle connects and
almost all of them while other processes use loopback; the unmodified test
then failed 15/20 runs at that check. The fix steps until the network's
`accepted` counter moves, before each of the six slow connects too.

A second assumption showed up under Linux `taskset -c 0,1` with 16 parallel
runs: the allowlist case ran with `handshake_ms = 100`, but it needs the TLS
handshake to complete before the allowlist refusal (ECONNRESET in
`raw_handshake`). It now keeps the normal 1 s budget; the node is restarted
with 100 ms only for the cases that never finish a handshake.

## TestPeerWorkersIdentity

- `restart`: B1 was frozen (SIGSTOP) once A's `io_probe_ack ... active=1`
  showed one connection, but that count includes a pending handshake. Frozen
  before HELLO, B1 never claims the lease; B2 then connects normally, the
  pending B1 socket times out and no rival is ever recorded (Linux TSan log:
  `pending_timeouts=1 identity_conflicts=0`). The test now waits for
  `authenticated` > 0 in A's summary before freezing B1.
- `duplicate`: after the conflict line appeared, the test took the latest
  `diag_summary`. A conflict line is printed before its block's summary, and
  that summary's counters are sampled before the diagnostic snapshot, so the
  latest complete summary can still show `concurrent=0`. The test now waits
  for a summary whose counter is non-zero (the counters are monotonic).

## Evidence

- TLS network, macOS, under loopback load: old 15/20 failed, fixed 0/60;
  idle 0/60. Linux `taskset -c 0,1`, 16-way plus loopback load: fixed 0/240.
- Identity under TSan: Linux `taskset -c 0,1`: old 1/30 failed (3-way);
  fixed 0/60 (4-way) and 0/72 (6-way on two cores). macOS: fixed 0/30
  sequential and 44/45 3-way parallel; the one failure was a startup
  `runtime setup failed (8)` (listen EADDRINUSE): `freePort` only avoids
  reuse within one test process, so concurrent test processes on one host
  can still collide. The old test did not fail in 70 macOS runs here.
- `make test-peer-tls-network[-san|-tsan]` and
  `make test-peer-server test-peer-server-tls[-san|-tsan]` pass on both.
