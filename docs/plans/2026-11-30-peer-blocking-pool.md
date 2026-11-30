# Bounded blocking pool (work package 10, item 2)

Status: implemented on the work branch; basic functional, sanitizer and
race evidence below. Extended fault/stability coverage stays with the 11
gates.

## Decision: host name resolution as the representative operation

The pool must carry an operation that (a) really blocks, (b) has no
nonblocking or cancellable form, (c) copies its input and output without
VM memory and (d) a gogo program on `gogoserver`/`gogopeer` can call.
`getaddrinfo` meets all four: a name in, at most eight IPv4 addresses out,
and server programs could not resolve names before (`gogo/dns` needs UDP
and DHCP, which hostnet lacks). File reads were rejected because the
server host refuses `vm.fs_root`/grants today; a generic "run a task" port
was rejected because it would invite moving existing synchronous callbacks
onto threads, which §8.5 forbids.

Program surface: `gogo/resolve` (`Lookup`, `LookupAll`), an optional
`resolve` port (`port.Host{}` cfg, `port.Post{Kind: timeoutMs, Data:
name}` command, `port.Post{Kind: code, Data: addresses}` answer). The name
is a reserved undotted runtime driver name (`port_names.h`, gogo.h and
book 18.7 lists).

## Structure

- `runtime/server/blocking.h`, `blocking_posix.c`: the pool. One mutex;
  fixed threads; a FIFO of waiting tasks; per-client outstanding and
  completed lists. A task is one allocation: header, copied input,
  reserved output. Limits are checked and charged before allocation.
- Client = one owner incarnation (domain index + boot). Completions are
  published to the client and wake its owner (the domain's control inbox);
  only the owner takes them. A new boot gets a new client.
- `runtime/server/resolve.h`, `resolve_posix.c`: the `resolve` driver and
  a VM event source (`pending`/`drain`/`next_deadline`/`any_live`). The
  command copies the name and records `(port index, full port incarnation,
  task id, deadline)`; drain verifies both incarnations before
  `embed_post_msg`/`embed_enqueue_post` (quota-checked, never fatal).
- `worker_posix.c`: one pool per runtime (`ServerRuntimeConfig.blocking`,
  `blocking_grace_ms`, optional `resolve` hook for tests and embedders);
  attach after hostnet, detach after `vm_stop` closed the ports; pool free
  after all workers are joined. `GOGO_MAX_SOURCES=5` for worker builds.
- CLI: `--blocking-threads`, `--blocking-queue`; `--stats-ms` prints a
  `server blocking` line.

## Semantics

- Bounds: threads, waiting tasks, held bytes (queued + running +
  completed-not-taken, header included), outstanding tasks per client,
  per-task input/output sizes. Refusal reasons: QUEUE, BYTES, CLIENT,
  BUDGET, STOPPED, ARGUMENT, MEMORY; programs see Busy/BadArg/Closed.
- Accounting hook: `charge(ctx, client, bytes)` before allocation (may
  refuse), `uncharge` exactly once when the memory is freed. This is the
  only place the unified `ServerBudget` needs to charge; it is not wired
  to that budget here (parallel work).
- Exactly one terminal per accepted task: taken, cancelled by the owner,
  or dropped with the owner's client.
- Cancellation frees queued/completed tasks at once; a running operation
  is flagged and its late result dropped (`late_dropped`).
- Deadline: enforced by the owner (Timeout to the Actor, task cancelled);
  the pool also expires tasks that have not started and purges them when
  the queue is full.
- Restart: domain stop closes ports (cancel) and the client (drop); the
  restarted boot has a new client, so an old completion has no path to it.
- Shutdown order: workers stop and close their clients; the pool stops,
  waits `blocking_grace_ms` (1000) and detaches threads still inside an
  operation. No `pthread_cancel`; the last thread frees the pool.

## Evidence (macOS arm64 and Linux workstation, this branch)

- `make test-server-blocking` (+ `-san`, `CC=clang ...-tsan`): 7 groups
  (9 after the review fixes below).
- `make test-server-workers` (+ `test-workers-san`, `CC=clang
  test-workers-tsan`): 11 C groups including the 4 new resolve groups
  (blocked lookup isolation across and within domains, stale completion
  across restart plus timeout, shutdown with a stuck lookup, real
  `getaddrinfo`), and the Go CLI test with a one-thread pool.
- `make test-peer-worker`: new wide-domain `resolve` group.
- `make test` passes on macOS; the VM core (`make vmsize`, 34423 bytes)
  is unchanged: only `port_names.h` macros changed under runtime/vm.
- Linux (`GOTOOLCHAIN=go1.27.1`, LSan active): the same blocking, worker
  and peer-worker targets with `-san` and `CC=clang ...-tsan`, plus
  `make test-peer-server`, all pass.

## Not done

- One request per `resolve` port; IPv4 only. A domain may hold all but
  one pool thread (`client_threads`), so its hung lookups delay, but do
  not block, other domains' lookups.
- No file or extension operations yet; each new operation must keep the
  copy-in/copy-out rule and owner-side delivery.

## Review fixes

- Budget lifetime: `server_blocking_free` returns the charges of tasks
  still stuck in detached threads on the caller's thread and forgets the
  hooks; late paths never call `uncharge`, so the unified budget may free
  its node right after the runtime. Test: the budget is freed (and
  poisoned) after free while an operation is still blocked.
- Thread share: a cancelled task that is still running keeps counting
  against its client (`client_tasks`) and its domain (`client_threads`,
  default threads - 1), across client close and restart (closed clients
  linger until their last operation returns). Test: one domain cannot take
  the last thread with running, cancelled or restarted work.
- Creation caps: `max_input`/`max_output` at most 64 KiB (no cost
  overflow); the runtime refuses caps below the resolve port's needs
  (253 / 32).
- One clock: the resolve source's drain re-reads `vm_now` like `pending`.

## Unified budget (after the budget merge)

- In the peer runtime the pool is a `blocking` child of the process
  budget node: bytes = `max_bytes` (`--blocking-bytes`, default 1 MiB),
  items = domains x `client_tasks` + threads (the most tasks that can be
  outstanding, so the node never refuses before the pool). Each task
  reserves DATA (cost, 1 item) through the `charge` hook before
  allocation; `uncharge` releases it when freed; the pool reports its own
  QUEUE/BYTES/CLIENT refusals with the new `refused` hook, so they are
  attributed to `blocking`.
- Program mapping: pool limits give `errors.Busy`; a process-cap refusal
  gives `errors.NoMemory` (`BUDGET`).
- Teardown: the pool is freed (settling charges of detached operations)
  before the `blocking` node, which is freed before the process node.
- `server_runtime_new` refuses a `max_bytes` below one maximal resolve task
  (`server_blocking_task_cost(253, 32)`).
- `gogoserver` (v1) has no budget tree; the pool runs with no node.
- Tests: the ownership test sees the `blocking` node under `process` and
  at zero after stop; `resolve_budget_test` holds exactly one task
  (Busy, attributed to `blocking`), exhausts the process node (NoMemory,
  attributed to `process`), then recovers and returns to zero.
