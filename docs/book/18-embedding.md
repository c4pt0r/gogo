# 18. Embedding gogo

So far a gogo program has run on a board or on your computer (`gogo run`, `gogo-sim`). **Embed mode**
puts the same VM inside a program of your own, the way Lua is embedded: a
desktop or server program, a phone app, a test tool. The program (the
**host**) loads an image that `gogo build` made, runs it, sends its actors
messages, and gives it ports of its own. Any number of VMs can live in one
process, on any threads; they share nothing.

The API is one C header, [`runtime/include/gogo.h`](../../runtime/include/gogo.h)
(C99, no threads), with
[`gogo_posix.h`](../../runtime/include/gogo_posix.h) for the POSIX host
and a VM on a thread of its own, and one library, `libgogo.a`. This
chapter walks through it with the
programs in [`examples/embed-c/`](../../examples/embed-c/); Go programs
use the binding `gogotools/embed` (section 18.12), and a host can
compile source itself (section 18.13). Every C and Go snippet
here is cut from the examples, and `make example-embed` builds them and checks
their output.

What an embedded VM does not have in this version: the board peripherals
(GPIO, keyboard, power, IMU, IR, audio), the
network and TLS. It has actors, timers, `Bytes`, host ports, posts,
`/flash` on a host directory, and hot loading if the host allows it.

## 18.1 Building

```sh
make lib                  # build/libgogo.a
make example-embed        # builds and tests examples/embed-c
```

`libgogo.a` is the VM core, the file system layer, streams and the
embedding layer, compiled as strict C99. Link it with `-pthread`:

```sh
cc -std=c99 -Iruntime/include -o host host.c build/libgogo.a -pthread
```

The examples include `gogo_posix.h`, which includes `gogo.h`; a host
with a table of its own needs only `gogo.h`. That split is in the headers
only: `libgogo.a` is one prelinked object, and it needs
POSIX threads (`pthread_create`, `pthread_join`, mutexes and condition
variables), `getentropy`, `clock_gettime`, the `*at` file calls with
`open`, `fdopendir`, `readdir`, `fstatvfs` and `fsync` (for `/flash` on a
host directory), and the C library (`malloc`, `snprintf`, string
functions), whichever header the host includes. A library build for an
RTOS without POSIX is still to come. The library exports only the `gogo_*` functions: everything
else in it is local, so your program may use any other names. `make lib` also builds
`build/libgogo-debug.a`, the same code as separate objects, for debugging
on a machine other than the one that built it
([`runtime/include/README.md`](../../runtime/include/README.md) explains
the difference).

## 18.2 The smallest host

`examples/embed-c/main.c` runs one image. It reads the file, makes a VM on
the POSIX host and loads the image:

```c
    gogo_vm *vm;
    int rc = h ? gogo_new(h, ctx, cfg, &vm) : gogo_new_posix(cfg, &vm);
    if (rc != GOGO_OK) { fprintf(stderr, "gogo_new: %s\n", gogo_strerror(rc)); free(img); return NULL; }
    rc = gogo_load(vm, img, len, GOGO_LOAD_COPY);   /* copied: img can go */
    free(img);
    if (rc != GOGO_OK) {
        fprintf(stderr, "gogo_load %s: %s (%d)\n", path, gogo_strerror(rc), rc);
        gogo_free(vm);
        return NULL;
    }
    return vm;
```

then runs it to the end:

```c
static int run_one(const char *path, const gogo_config *cfg) {
    gogo_vm *vm = load_vm(NULL, NULL, cfg, path);
    if (!vm) return 1;
    int rc = gogo_run(vm);   /* starts main, runs until every actor is done */
    gogo_free(vm);
    return rc == GOGO_OK ? 0 : 1;
}
```

The life of a VM is always the same four steps:

1. **`gogo_new`** (or `gogo_new_posix`) makes it, from a host table and a
   configuration;
2. **`gogo_load`** gives it its image, once. With `GOGO_LOAD_COPY` the VM
   copies the image; without it the image is borrowed and must stay valid,
   unchanged and 4-byte aligned until `gogo_free`;
3. **`gogo_start`** starts the image's `main`, and the host runs the VM:
   with `gogo_run` as here (it starts `main` itself if needed), or by
   stepping it (section 18.5);
4. **`gogo_free`** closes its ports and gives back every byte it took.

```sh
gogo build examples/many_idle -o many_idle.ggb   # its gogo.toml names a board: a compact image
build/embed-c/main many_idle.ggb
```

```
spawned 1000
idle memory total: 148000 B
```

The program is done when every actor has exited or is blocked for good,
as on a board: `many_idle`'s 1000 actors wait in `Receive` forever, so the
run ends when `main` returns. Every call returns a negative `GOGO_E*` on
error, and `gogo_strerror` describes one; `gogo_load`'s reasons (a bad
image, an unsupported image format, a missing driver) are also written to
the host's error stream, with the names involved.

The error codes are the shared codes of gogo programs (`gogo/errors`,
appendix C; `GOGO_E_*` in `gogo_errors.h`, which `gogo.h` includes),
negated: `GOGO_EINVAL` is `-GOGO_E_BADARG`, `GOGO_ENOMEM` is
`-GOGO_E_NOMEMORY`, `GOGO_EREQUIRES` is `-GOGO_E_UNSUPPORTED`, as
`code.Load` says for the same refusal. One table of meanings covers both
sides, so `gogo_strerror` also describes a code a program hands the host
(a `port.Closed` reason, say), negated: `gogo_strerror(-reason)`.
`gogo_step`'s `GOGO_IDLE` and `GOGO_DONE` are not errors, and it says so. Only `GOGO_ESTATE`, a call
out of order, is the API's own (-36; 36 to 99 are never shared codes).

| result | | from |
|---|---|---|
| `GOGO_EINVAL` | a bad argument, table or configuration | every call |
| `GOGO_ENOMEM` | out of memory, or over `mem_limit` | every call that allocates |
| `GOGO_ESTATE` | out of order: no image, loaded twice, started twice | `gogo_load`, `gogo_start`, `gogo_step`, ... |
| `GOGO_EBUSY` | called from a hook while the VM steps | `gogo_step`, `gogo_run`, `gogo_load`, `gogo_start`, ... |
| `GOGO_EIMAGE` | not an image | `gogo_load` |
| `GOGO_EVERSION` | an image format this library does not run | `gogo_load` |
| `GOGO_EREQUIRES` | the image requires a driver or mount the VM lacks | `gogo_load` |
| `GOGO_ENOTFOUND` | the image has no `main` | `gogo_start` |
| `GOGO_EFULL`, `GOGO_E2BIG` | a queue or table is full; a name or data is too long | posts, host ports |
| `GOGO_ECLOSED`, `GOGO_EEXIST` | posts are closed or the VM is gone; a name is taken | posts, host ports |

**Versions.** `gogo_version()` is the library's version,
`(major << 16) | (minor << 8) | patch`, and `GOGO_VERSION` the header's
(0.2.0 here). A host checks at start that it runs on a library at least
as new as the header it was compiled with, of the same major (during
0.x, the same minor). `gogo_image_format()` says which images the
library loads, `(major << 16) | newest minor`.

`gogo_new_posix` is the ready-made host for POSIX systems: `malloc`,
`CLOCK_MONOTONIC`, the system's wall clock (which the program may not
set), `getentropy`, stdout and stderr, and a latched wait. The VM owns
that host's state and frees it with the VM.

Functions that make something return a result code and hand the new
object back through their last argument: `gogo_new(h, ctx, cfg, &vm)`
is `GOGO_OK`, or an error with `vm` set to `NULL`, so a host can say why
it failed.

## 18.3 The configuration

The third argument of `gogo_new` (or the first of `gogo_new_posix`) is a
`gogo_config`. Start it from `GOGO_CONFIG_INIT`: that is a VM that
grants every name it has, with no memory cap, no storage and no hot
loading (a `NULL` config is the same). `main.c` fills in three fields
from its options:

```c
        if (strcmp(argv[i], "--flash") == 0 && i + 1 < argc - 1) cfg.fs_root = argv[++i];
        else if (strcmp(argv[i], "--quota") == 0 && i + 1 < argc - 1) cfg.fs_quota = strtoll(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--allow-load") == 0) cfg.flags |= GOGO_CONFIG_CODE_LOAD;
```

| field | meaning |
|---|---|
| `size` | the struct's size, set by `GOGO_CONFIG_INIT` (section 18.4 explains why) |
| `flags` | `GOGO_CONFIG_CODE_LOAD` lets `code.Load` load modules (section 18.10) |
| `mem_limit` | bytes the whole VM may allocate, on top of each actor's own limit; 0 = no cap (the parameter `vm.memory`) |
| `max_actors` | live actors at once; 0 = the build's default (16384), at most 65520 (`vm.max_actors`; gogo-sim and boards stop at 61440, below the remote PIDs of node links, which an embedded VM does not have) |
| `grant` | the requirement names the VM may serve, a `NULL`-terminated list; `NULL` = all it has (section 18.9) |
| `fs_root` | a host directory served as `/flash`, or `NULL` for no storage (section 18.8) |
| `fs_quota` | bytes the files under `fs_root` may hold; 0 = no quota |
| `max_ports` | ports open at once (the table grows as they open); 0 = 1024, or fewer when `max_actors` leaves less room (actor and port PIDs share 65536 slots); at most 2048 |
| `max_links` | node links at once (chapter 20; an embedded VM has no node port yet); 0 = 8; at most 2048 |
| `actor_memory` | an actor's default memory limit in bytes, unless `SpawnOpt` sets one; 0 = 1 MB; at least 1 KB, at most 1 GB (`vm.actor_memory`) |
| `bytes_handles` | off-heap `Bytes` handles in the whole VM; 0 = 4096; at most 65535 (`vm.handles`) |
| `bytes_per_actor` | of those, how many one actor may hold; 0 = 256, at most `bytes_handles` |

These are the VM's parameters, the same on every platform (chapter 6.2,
the keys in 11.3, `gogo run`'s flags in 12): a field set here beats the host's
config key of the same parameter (read through its `config_get`, when it
has one), which beats the library's default, and a value past the most is
cut to it with one line on stream 2. `code.mem` has no field: its key or
16 MB. The VM's `config_get` answers the fields that are set before
asking the host's store, so `sys.Config("vm.actor_memory")` in a program
sees them. So whoever can edit the host's config store can raise any
parameter the configuration leaves 0: a host that serves `sys.Config`
from settings its users or tenants edit sets these fields, or filters
the keys of this section (`vm.*`, `node.max_links`, `code.mem`) out of
its `config_get`. The last three fields were appended after v0.2.0 (the struct is
size-first: a host compiled against an older header passes a smaller
`size`, and they read as 0).

**Changed after v0.2.0** for a host that sets none of these: an actor's
default limit is 1 MB (was 256 KB), the off-heap `Bytes` caps 4096 / 256
(were 64 / 16; the table and the lists grow as they are used), and with
`GOGO_CONFIG_CODE_LOAD` module code may take 16 MB (was 64 KB); and
`gogo_new` asks the host's `config_get`, if it has one, for the `vm.*`,
`node.max_links` and `code.mem` keys.

Over `mem_limit`, the VM's allocations fail and the actor that asked is
stopped with `oom`, as when an actor goes over its own limit
(chapter 6). `gogo_new` returns `GOGO_EINVAL` for a configuration it
cannot honour: no size, a flag it does not know, too many actors, a
negative quota, an `fs_root` that is not a directory.

## 18.4 The host table and the latched wake

`gogo_new` takes a `gogo_host`: the hooks through which the VM reaches the
outside world, and a `ctx` pointer that every hook gets back. `main.c`'s
`--two` mode has a table of its own:

```c
/* No wait hook: this loop sleeps in poll() itself. */
static const gogo_host pipe_host = {
    .size = sizeof(gogo_host),
    .write = w_write,
    .alloc = w_alloc,
    .free = w_free,
    .now_ms = w_now,
    .wake = w_wake,
};
```

The table, like the configuration, begins with its own size; name the
hooks you set, and leave the rest out (they are `NULL`). A table filled
at run time starts from `GOGO_HOST_INIT`:

```
gogo_host h = GOGO_HOST_INIT;
h.write = my_write;
...
```

The size is what lets the library grow without breaking a host built
against an older header. Fields are only ever added at the end. A newer
library reads a smaller table's missing hooks as `NULL` (and a smaller
configuration's missing fields as 0); an older library ignores the
fields it does not know. `gogo_new` copies the table, so it may live on
the stack; the `ctx` must stay valid until the VM is gone. The structs
the library fills in (`gogo_stats`, `gogo_image_info`) work the other way
round: the caller sets `size`, and the library writes back how much of
it it filled, so a host built against a newer header can tell a field
this library lacks from one that is 0. A size smaller than the v0.2
struct's (no host has an older one), in or out, or a reserved word that
is not 0, is refused with `GOGO_EINVAL`, so both can be given a meaning later.

| hook | |
|---|---|
| `write(ctx, stream, s, n)` | output: stream 1 is `println`, stream 2 crash reports and refusals. Required |
| `alloc(ctx, n)`, `free(ctx, p, n)` | raw memory; `NULL` from `alloc` is out of memory. Required, and thread-safe if other threads post |
| `now_ms(ctx)` | a monotonic clock in milliseconds, any epoch. Required |
| `wake(ctx)` | wakes the host's wait, from any thread |
| `wait(ctx, timeout_ms)` | the idle wait `gogo_run` uses; `NULL` if the host steps the VM itself |
| `unix_time_ms`, `set_unix_time_ms` | a wall clock (an RTC); `NULL`: the VM keeps its own, unknown until a program sets it |
| `random(ctx)` | 32 random bits; `NULL`: the VM's own clock-seeded mixer (not for secrets) |
| `config_get` | the values `sys.Config` reads; `NULL`: nothing is set |
| `config_get` (key `"\0args"`) | also how `sys.Args` gets the program's arguments: answer the 5-byte key `\0args` with every argument followed by a NUL byte (so `a`, empty, `b` is `a\0\0b\0`); unset: no arguments; the value is split at NUL bytes, so an argument that holds one would become two |
| `code_alloc`, `code_free` | special memory for hot-loaded code; `NULL`: ordinary memory |
| `destroy(ctx)` | called once when the VM is gone, to free the host's context; `NULL`: nothing |

A hook that can fail returns 0 for success and a negative `GOGO_E*` for
failure (`set_unix_time_ms` refusing a time, a host port's `open`
refusing it); hooks that return a value, a length or a time, say what
they return. `destroy` runs after the VM's last reference is dropped
(`gogo_free`, or the last posting thread's), on that thread, and never
if `gogo_new` failed.

The hooks run on the VM's thread, inside `gogo_step`, except `wake` (and
`alloc`/`free` for posts). `gogo_new` runs some before it returns, on
its caller's thread: `alloc` and `free`, `config_get` for the VM's
parameters (the keys of section 18.3 the configuration leaves unset),
and `write` for a line about one it clamped; so the `ctx` must be ready
when `gogo_new` is called. A hook must not call `gogo_step`, `gogo_run`,
`gogo_load` or `gogo_start` (they return `GOGO_EBUSY`), nor `gogo_free`.

The one rule that matters is **the latched wake**. A VM that has nothing
to do returns `GOGO_IDLE`, and the host sleeps until the next timer or
until something wakes it: a post from another thread, an event from a
host port. Such a wake can come at any moment, including just after the
step returned `GOGO_IDLE` and just before the host goes to sleep. If the
host's sleep missed it, the VM would sleep through work that is already
there. So:

- `wake` must **latch**: a wake while the host is not waiting makes the
  next wait return at once;
- the host consumes the latch **before** it steps, never between an idle
  step and its wait.

`main.c`'s latch is a byte in a pipe. `wake` writes one; the loop drains
the pipe before it steps the VMs and then sleeps in `poll()`, which returns
at once if a byte arrived after the drain:

```c
static void w_wake(void *c) {
    char b = 1;
    ssize_t r = write(((Ctx *)c)->wake_fd, &b, 1);   /* full pipe: already latched */
    (void)r;
}
```

A condition variable with a flag works the same way, which is what
`gogo_host_posix` does: `wake` sets the flag and signals, `wait` returns
at once while the flag is set and clears it on the way out.

`wake` is required with `wait`, and whenever the host sleeps between steps
in a wait of its own. It may be `NULL` only for a host that never sleeps
(it steps the VM in a busy loop), or one where nothing can make work while
it sleeps (no posts, no host ports, no other threads).

## 18.5 Stepping the VM yourself

`gogo_run` is the simple way: it steps the VM, waits in the host's `wait`
while the VM is idle, and returns when the program is done.
`gogo_run_thread` does the same on a new thread; the VM then belongs to
that thread, the host only posts to it (through posters, section 18.6),
and `gogo_join` returns the result (`gogo_free` stops the thread and
joins it first).

A host with its own event loop (a GUI, a game, a server) steps the VM
itself:

- `gogo_step(vm, budget)` runs at most `budget` scheduler passes (0: until
  idle or done) and returns `GOGO_RUNNABLE` (work remains), `GOGO_IDLE`
  (nothing to do until a deadline or a wake) or `GOGO_DONE`;
- `gogo_next_deadline(vm)` says when the next timer is due, as a `now_ms`
  value, or `GOGO_NEVER`.

`main.c --two` steps two VMs from one loop on one thread, a slice of each
in turn, and sleeps when both are idle:

```c
    while (live) {
        /* Consume the latch before stepping, never between an idle
         * result and the poll below. */
        char buf[64];
        while (read(fds[0], buf, sizeof buf) > 0) {}
        int busy = 0;
        int64_t next = GOGO_NEVER;
        for (int i = 0; i < 2; i++) {
            if (!(live & 1 << i)) continue;
            int r = gogo_step(vm[i], 64);   /* a slice of work, then the other VM */
            if (r == GOGO_DONE || r < 0) { live &= ~(1 << i); if (r < 0) rc = 1; continue; }
            if (r == GOGO_RUNNABLE) { busy = 1; continue; }
            int64_t d = gogo_next_deadline(vm[i]);   /* GOGO_IDLE */
            if (d != GOGO_NEVER && (next == GOGO_NEVER || d < next)) next = d;
        }
        if (busy || !live) continue;
        int timeout = -1;   /* no deadline: only a wake ends the wait */
        if (next != GOGO_NEVER) {
            int64_t now = (int64_t)w_now(NULL);
            timeout = next <= now ? 0 : next - now > 60000 ? 60000 : (int)(next - now);
        }
        struct pollfd p = { fds[0], POLLIN, 0 };
        if (poll(&p, 1, timeout) < 0 && errno != EINTR) { rc = 1; break; }
    }
```

```sh
build/embed-c/main --two httpparse.ggb many_idle.ggb
```

```
a| GET /index.html
a|   Host = [example.org]
...
a| malformed request, 40 bytes
b| spawned 1000
b| idle memory total: 148000 B
```

A VM is single-threaded: every call that takes a `gogo_vm` happens on the
thread that owns it. Other threads get a `gogo_poster` (section 18.6),
whose calls any thread may make: the type says which is which. Different VMs
may run on different threads at once; the embed tests run 8 VMs on 4
threads, each thread stepping two of them as above
(`runtime/embed/test/test_multi.c`). In `--two` nothing wakes the loop
from another thread; the embed tests do (`runtime/embed/test/test_embed.c`
posts from other threads at the worst moment, just before the wait, many
thousands of times), and so does `post.c` in the next section.

## 18.6 Posts: messages from the host

The host sends an actor a message with `gogo_post(vm, name, name_len,
kind, data, len)`. The actor must have registered `name`
(`actor.Register`, chapter 4), and gets a `port.Post{From, Kind, Data}`
(`From` is the zero PID; a host port's events carry the port's PID there
instead). Like every name the API takes, `name` is a pointer and a
length, and need not end in a NUL:

```go
func main() {
	actor.Register("greeter", actor.Self())
	println("greeter ready")
	for {
		switch p := actor.Receive().(type) {
		case port.Post:
			println("hello,", p.Data.String(), "( kind", p.Kind, ")")
		}
	}
}
```

`examples/embed-c/post.c` starts this program, steps it until it is idle
(by then it has registered its name), and posts three names:

```c
    while (gogo_step(vm, 0) == GOGO_RUNNABLE) {}
    greet(vm, "Ada");
    greet(vm, "Grace");
    gogo_post(vm, "greeter", 7, 2, "Alan", 4);
```

`gogo_post` belongs to the VM's own thread, like every call on a
`gogo_vm`. Another thread posts through a **poster**: a handle made on the
owner's thread with `gogo_poster_new` and handed over. Here a second
thread posts two more names and **closes posts**, while the main thread
runs the VM with `gogo_run`:

```c
    gogo_poster *p = gogo_poster_new(vm);   /* made here, used and freed there */
    int started = p && pthread_create(&t, NULL, poster, p) == 0;
```

```c
static void *poster(void *arg) {
    gogo_poster *p = arg;
    gogo_poster_post(p, "greeter", 7, 1, "Edsger", 6);
    gogo_poster_post(p, "greeter", 7, 1, "Barbara", 7);
    gogo_poster_close_posts(p);   /* no more posts: the VM ends when its actors do */
    gogo_poster_free(p);
    return NULL;
}
```

```
greeter ready
hello, Ada ( kind 1 )
hello, Grace ( kind 1 )
hello, Alan ( kind 2 )
hello, Edsger ( kind 1 )
hello, Barbara ( kind 1 )
posts delivered: 5, dropped: 0
```

The rules:

- **Posts are queued**, in a lock-free inbox, and delivered at the VM's
  next step, in order per posting thread. A post copies the data and
  wakes the host. At most `GOGO_POST_MAX` (256) wait at once
  (`GOGO_EFULL` beyond).
- **A post to a name nobody holds is dropped** when it is delivered, and
  counted (`gogo_get_stats`). That includes posts sent before the program
  registered the name, which is why `post.c` steps the program first. A
  post over the receiver's mailbox quota is dropped too.
- **Posts keep the VM alive.** While posts are open and an actor holds a
  registered name, the VM is not done: it can still get posts, so
  `gogo_run` waits. `gogo_close_posts` ends that: later posts return
  `GOGO_ECLOSED`, and the VM is done once its actors are, as on a board.
  Without the close, `post.c`'s `gogo_run` would never return.
- **A poster is a small object of its own.** `gogo_poster_new` can fail
  (`NULL`: out of memory), and each poster is freed exactly once. Using
  one after its free, a second free included, is undefined behaviour,
  which a debug build (`GOGO_DEBUG`) often catches.
- **A poster outlives the free.** It holds a reference to the VM, so a
  thread may post while (or after) the owner calls `gogo_free`: its posts
  then return `GOGO_ECLOSED` instead of touching freed memory. The VM's
  last bytes go back, and the host's `destroy` runs, at the last of
  `gogo_free` and the `gogo_poster_free`s. In Rust terms, a `gogo_vm` is
  `Send` but not `Sync`, and a `gogo_poster` is both.

## 18.7 Host ports

A host can define ports of its own, which Go code opens by name like any
port (chapter 7). This is gogo's one driver API: the same
`gogo_port_driver` table, compiled into a firmware or `gogo-sim` and
registered with `GOGO_BOARD_PORT` instead of `gogo_register_port`, is a
driver of a board (chapter 22, which builds one driver all three ways).
`examples/embed-c/port.c` defines one called `"echo"`:

```c
/* port.Open("echo", port.Host{Arg, Data}). Events emitted here reach the
 * owner once the open succeeds. */
static int echo_open(void *ctx, gogo_vm *vm, gogo_port p, int32_t arg, const uint8_t *data, size_t len) {
    (void)ctx;
    if (arg < 0) return GOGO_EINVAL;   /* refused: port.Open fails with errors.BadArg */
    gogo_port_emit(vm, p, arg, data, len);
    return 0;
}

/* actor.Send(p, port.Post{Kind, Data}) */
static void echo_command(void *ctx, gogo_vm *vm, gogo_port p, int32_t kind, const uint8_t *data, size_t len) {
    int *commands = ctx;
    ++*commands;
    if (kind == 100) {
        gogo_port_close(vm, p, GOGO_E_IO);   /* the owner gets port.Closed{p, errors.IO} */
        return;
    }
    gogo_port_emit(vm, p, kind + 1, data, len);
}

static const gogo_port_driver echo_driver = {
    .size = sizeof(gogo_port_driver),
    .open = echo_open,
    .command = echo_command,
};
```

and registers it before the program starts:

```c
    if (rc == GOGO_OK && requires(img, len, "echo"))
        rc = gogo_register_port(vm, "echo", 4, &echo_driver, &commands);   /* before load */
```

(`requires` reads the image's requirements, section 18.9.)

The gogo side ([`examples/hostecho`](../../examples/hostecho/main.gg)) opens
it with a `port.Host` config, sends it `port.Post` commands and receives
`port.Post` events:

```go
	p, err := port.Open("echo", port.Host{Arg: 7, Data: bytes.FromString("config")})
	println("open:", err == nil)
	e := event()
	println("hello", e.Kind, e.Data.String())
```

```
open with Arg -1: false
open an unknown port: false
open: true
hello 7 config
echo 2 4 true
echo -4 0 true
echo 2000000001 12 true
echo 4 300 true
closed
ended by the host: true true
```

A driver, like the host table, begins with its size; it has three
callbacks, each optional: `open` (0 accepts, nonzero refuses; `NULL`
accepts all), `command` (a `port.Post` sent to the port)
and `close` (the port closed, for any reason: the owner exited,
`port.Close`, `actor.Kill`, `gogo_port_close`, `gogo_free`). They run on
the VM's thread inside `gogo_step`, and get the port as a `gogo_port`: a
nonzero 32-bit value that names that one open port, and no later one in
its slot until 4096 more closes there. The host sends the port's owner
an event with `gogo_port_emit` from a callback or between steps, or with
`gogo_poster_port_post` from any thread (queued like a post). A VM takes
a few host ports (4 in this version; `GOGO_EFULL` beyond), registered
before `gogo_load`: an image that opens a host port by a constant name
requires it (section 18.9), and a registration after the load returns
`GOGO_ESTATE`.

**Refusing an open.** What `open` returns is what the program sees. A
negative `GOGO_E*` that is a shared code negated (`gogo_errors.h`: from
`GOGO_ENOTFOUND`, -1, to `-GOGO_E_SHARED_LAST`) is the error
`port.Open` returns: `GOGO_EINVAL` is `errors.BadArg`, `GOGO_ENOMEM`
`errors.NoMemory`, `GOGO_EBUSY` `errors.Busy`, `-GOGO_E_UNSUPPORTED`
`errors.Unsupported`. Any other nonzero value (`GOGO_ESTATE`, a positive
number) refuses as `errors.Busy`. So `echo` above refuses a negative
`Arg` with `bad argument`. Mind that -1 is `GOGO_ENOTFOUND`, "not
found": a driver that means "taken" returns `GOGO_EBUSY`. The Go
binding's `Open` does the same with an `Errno` (section 18.12).

**A port can end on the host's side**, when the device behind it goes
away, say. `gogo_port_close(vm, port, reason)` sends the owner
`port.Closed{From, Reason}` (chapter 7's stream event: the port does
nothing more), with a shared code as the reason (`GOGO_E_IO` is
`errors.IO`; it must be positive, as 0 is a stream's Normal half-close),
and closes the port: the driver's `close` runs, and the program's own
`port.Close` of it later finds a stale PID and does nothing. Every post
already queued is delivered first (the whole inbox, as the next step
would, so the port's own events come before the end), and the
`Closed` is never dropped, not even over the owner's mailbox quota: it
is made when the port opens, as a stream port keeps room for its own. `port.c` ends its port when it gets a command of Kind 100, and
`hostecho` waits for the `Closed`:

```go
	actor.Send(q, port.Post{Kind: 100}) // the host ends the port
	for ended := false; !ended; {
		switch c := actor.Receive().(type) {
		case port.Closed:
			println("ended by the host:", c.From == q, c.Reason == int(errors.IO))
			ended = true
		}
	}
```

What a host port may do is the host's business. They keep the usual port rules: one owner, closed when the
owner exits, `port.Handoff` gives one away, a stale PID is ignored. While
posts are open an open host port keeps the VM alive, since it can still
get events; `gogo_close_posts` ends that too.

**Names.** gogo's own port drivers have names without a `.`, and they
are reserved on every board and host, whether or not it has the driver:
`gogo_register_port` refuses them with `GOGO_EEXIST`, as it does a
driver of the board's. In this version the reserved names are:

<!-- reserved-port-names: kept equal to runtime/vm/port_names.h by tests/portnames_test.go -->
`gpio`, `netif`, `udp`, `tcp`, `tcp_listen`, `tls`, `kbd`, `power`,
`imu`, `ir_tx`, `ir_rx`, `mic`, `speaker`, `screen`, `node`, `peer`, `ble`,
`resolve` (the server runtime's host name resolution), `file` (gogo/fs's
open files), `float` and `wide_identity` (runtime requirements, not
drivers).

A new driver may add a name to this list in any minor release (`ble`
came in v0.3). A dotted name with a prefix of your own (`acme.ui`) is
never reserved, so a host port that must keep working on later releases
takes one; a board port must (chapter 22). An undotted name such as this
section's `echo` keeps working until a release reserves it: from then
`gogo_register_port` returns `GOGO_EEXIST` for it, so the host finds out
when it starts, never by its program opening gogo's driver instead of
its own.

## 18.8 Storage: `/flash` on a host directory

`fs_root` names an existing host directory, which the program sees as
`/flash` (chapter 9). `/sd` is never mounted. Without `fs_root`, every
`gogo/fs` call returns `NotMounted`.

The program is **confined to the directory**. Paths are walked from it one
name at a time without following symlinks: a symlink, FIFO or device
inside it is `BadPath`, and so is opening a file that has other hard links
for writing. A `.` or `..` in a path is `BadPath`, as on a board. On a host file
system that ignores case (macOS by default), `/flash` ignores case too.
Two rules are the host's to keep: the directory must not be writable by
other users (they could link their files in), and VMs running at the same
time must not have nested roots.

`fs_quota` caps the bytes that the regular files under `fs_root` may hold.
The VM counts what is there when it is made, then tracks how much each
write grows a file and what truncation, removal and replacement give back.
A write past the quota stores what fits and returns `NoSpace`, and
`fs.Usage` reports `(used, fs_quota)`. Two things it does not see:

- **only file bytes count.** Empty files and directories cost nothing, so
  a program can create any number of them;
- **only the VM's own changes count.** Files the host or another VM adds
  to the same directory meanwhile make the count approximate.

With `fs_quota` 0 there is no quota (the host file system's own limits
apply). The quota belongs to the VM: two VMs on two directories each have
their own.

## 18.9 Requirements and `grant`

An image records, by name, what it needs (`gogo build` infers it; chapter
13 lists the names): the driver of every constant `port.Open` and `/sd`
for constant `/sd` paths. On an embedded VM the drivers are the host ports
registered before `gogo_load`, and the one mount is `/flash` when
`fs_root` serves it. `gogo_load` refuses an image that requires anything
else with `GOGO_EREQUIRES` (-10) and names the first missing name on the
error stream. Basic I/O (`println`, actors, timers, posts) needs nothing.

This version's library has no board peripherals, so an image that uses
the network, say, is refused. The first missing name in sorted order is
reported, here `gpio` (netdemo opens buttons too) rather than a network
driver:

```sh
build/embed-c/main netdemo.ggb
```

```
gogo: image requires gpio, which this VM lacks
gogo_load netdemo.ggb: unsupported: a driver or mount is missing (-10)
```

A host can read an image's requirements before it loads it, without a
VM: `gogo_image_info_get` gives the image's format and the number of its
requirements and exports, and `gogo_image_requires` their names, as
`gogo_name` pairs (pointer and length).
`port.c` registers its port only for an image that needs it:

```c
static int requires(const void *img, size_t len, const char *want) {
    gogo_name names[16];
    uint32_t n;
    int found = 0;
    if (gogo_image_requires(img, len, names, 16, &n) != GOGO_OK) return 0;
    for (uint32_t i = 0; i < n && i < 16; i++) {
        fprintf(stderr, "requires %.*s\n", (int)names[i].len, names[i].ptr);
        if (names[i].len == strlen(want) && memcmp(names[i].ptr, want, names[i].len) == 0) found = 1;
    }
    return found;
}
```

The names point into the image and are not NUL-terminated. Each call
validates the whole image once, as `gogo_load` does, and returns its
errors (`GOGO_EIMAGE`, `GOGO_EVERSION`, with the format still filled
in), so they also tell a host whether an image will load at all.

`grant` narrows what the VM has: a `NULL`-terminated list of names, and
whatever is not listed is absent for this VM (an image requiring it is
refused, `port.Open` of it fails, and `/flash` is not mounted unless
`"/flash"` is listed). `NULL` grants everything. The list and its strings
must stay valid while the VM exists.

```
static const char *const grant[] = { "acme.ui", "/flash", NULL };
gogo_config cfg = GOGO_CONFIG_INIT;
cfg.grant = grant;     /* a host port "acme.sensor" registered later stays hidden */
```

An image whose format is another major, or a newer minor than this
library's, is refused with `GOGO_EVERSION` (-27), and both formats are
named (`gogo: unsupported image format 15.5 (this VM runs 15.0 to
15.4)`).

## 18.10 Hot loading: `GOGO_CONFIG_CODE_LOAD`

`code.Load` (chapter 14) turns bytes into running code, so whether a
program may use it is the host's decision. Without the flag, the
default, `code.Load` refuses every module, and **the refusal reads as
`NoMemory`** (3): the program cannot tell it from running out of code
memory. Bundled code (the image itself) is unaffected.

`examples/hotload` loads its worker from `/flash`, so it needs both
`fs_root` and `GOGO_CONFIG_CODE_LOAD`:

```sh
build/embed-c/main --flash dir --allow-load hotload.ggb   # runs as under gogo-sim
build/embed-c/main --flash dir hotload.ggb
```

```
load /flash/worker_v1.ggb 3
loaded v1: false
```

## 18.11 Many VMs

Everything a VM has is its own: its memory and memory cap, actors,
timers and clock, `Bytes` handles, ports, posts, `/flash` and quota. The
library has no global state (`make lib` checks its objects with
`tools/globals.sh --objects`), so VMs can run side by side on one thread,
as in `main.c --two`, or on many threads, as in the stress test.

## 18.12 Hosts in Go: `gogotools/embed`

A Go program embeds gogo through the package `gogotools/embed`, a cgo
binding over `libgogo.a`. It is built with the build tag `libgogo`:

```sh
make lib
CGO_LDFLAGS="-L$PWD/build" go run -tags libgogo ./examples/embed-go
```

`CGO_LDFLAGS` names the directory of `libgogo.a`. go does not notice when
`make lib` rebuilds the archive, so after that build with `-a` (`make
example-embed` and `make test-gobind` relink by themselves). Without the
tag, or without cgo, the package holds only the compiler (section 18.13),
so a plain `go build ./...` needs neither a C compiler nor the library.

The binding maps the C API one to one: `embed.New` (with a `Config` whose
`Host` holds Go functions for the output, the clocks, random numbers and
`sys.Config`; zero fields take the OS's), `Load`, `Start`, `Step`,
`NextDeadline`, `Post`, `ClosePosts`, `Stats`, `Close`, and the
image inspection functions `GetImageInfo` and `ImageRequires`. Errors are
`embed.Errno` values, gogo.h's codes with `gogo_strerror`'s messages,
wrapped with the call that failed: `errors.Is(err, embed.ErrRequires)`.
Messages are `embed.Message{Kind, Data}`, a `port.Post` on the gogo side.

`embed.Config` holds `gogo_config`'s fields under Go names; every zero
field takes the default of section 18.3:

| `embed.Config` | `gogo_config` | meaning |
|---|---|---|
| `Host` | (the `gogo_host`) | output, clocks, random numbers, `sys.Config` |
| `MemLimit` | `mem_limit` | bytes the whole VM may allocate; 0 = no cap |
| `MaxActors` | `max_actors` | live actors at once; 0 = 16384 |
| `MaxPorts` | `max_ports` | ports open at once; 0 = 1024, or what `MaxActors` leaves; at most 2048 |
| `MaxLinks` | `max_links` | node links at once; 0 = 8; at most 2048 |
| `ActorMemory` | `actor_memory` | an actor's default memory limit in bytes; 0 = 1 MB; 1 KB to 1 GB |
| `BytesHandles` | `bytes_handles` | off-heap `Bytes` handles in the VM; 0 = 4096; at most 65535 |
| `BytesPerActor` | `bytes_per_actor` | of those, how many one actor may hold; 0 = 256; at most `BytesHandles` |
| `Grant` | `grant` | the requirement names the VM may serve; `nil` = all it has, an empty slice none |
| `FSRoot`, `FSQuota` | `fs_root`, `fs_quota` | a host directory served as `/flash`, and its quota |
| `CodeLoad` | `GOGO_CONFIG_CODE_LOAD` | `code.Load` may load modules |

As in C, a field that is set beats the `Host.Config` key of its
parameter (`vm.actor_memory`, `vm.max_ports`, ...). `ActorMemory`,
`BytesHandles` and `BytesPerActor` past their range are clamped to the
nearer end, with one line on the host's `Stderr` (`gogo: vm.actor_memory
100 is under 1K; using 1K`); `MaxActors`, `MaxPorts` and `MaxLinks` past
theirs, or `MaxActors + MaxPorts` over 65536, make `New` fail with
`embed.ErrInval`. The library does not report the values a VM ends up
with: a program sees the fields that are set, as given, through
`sys.Config` under their keys, and its own limit through `actor.Limit`.

`examples/embed-go/main.go` compiles its program, defines a host port in
Go and runs the VM. A host port is a `PortDriver`, or a `PortFuncs` of
the methods it needs; its `Port` emits events to the port's owner:

```go
	upper := embed.PortFuncs{
		OpenFunc: func(p embed.Port, arg int32, data []byte) error {
			close(ready) // the program has registered "words"
			return nil
		},
		CommandFunc: func(p embed.Port, m embed.Message) {
			p.Emit(embed.Message{Kind: m.Kind, Data: bytes.ToUpper(m.Data)})
		},
	}
```

`OpenFunc` refuses an open by returning an error: an `embed.Errno` of
a shared code (`embed.ErrInval`, `embed.ErrNoMem`, also wrapped) is the
error `port.Open` gets (`errors.BadArg`, `errors.NoMemory`), any other
error `errors.Busy`, as in C (section 18.7).

A VM is single-threaded, as in C: its methods are not safe for
concurrent use, and its hooks and drivers run inside `Step` on the
goroutine that calls it (which may move between OS threads: the library
only needs calls not to overlap). Hooks and drivers must not block: a
driver with slow work (a network request, a device read) does it on a
goroutine of its own and delivers the result with `Poster.PortPost`.
`Run` checks its context between steps, so a blocked driver delays its
return. `Run(ctx)` is the loop of section 18.5
in Go: it steps the VM, waits on its `Wake` channel (the latch) or its
next deadline while it is idle, and returns when the program has finished
or the context ends. Other goroutines post through a `Poster`, which is
safe for concurrent use. The example runs the VM on a goroutine of its
own and posts from five more:

```go
	// Posters are made on the VM's goroutine, before Run takes it over.
	posters := make([]*embed.Poster, 5)
	for i := range posters {
		if posters[i], err = vm.NewPoster(); err != nil {
			log.Fatal(err)
		}
	}
	done := make(chan error, 1)
	go func() { done <- vm.Run(context.Background()) }()
```

The Go values the C hooks reach cross as `cgo.Handle` numbers, so no Go
pointer is kept by C; memory comes from C's `malloc`, counted, and the
binding's tests check that every byte comes back when a VM is closed. A
panic in a hook or driver is caught at the C boundary and raised again
when the call that ran it (`Step`, `Load`, ...) returns; `New` too runs
`Host.Config` and `Host.Stderr`, and a panic there comes out of `New`,
which leaves no VM behind. `make
test-gobind` runs the binding's tests, also under the race detector.

## 18.13 Compiling in process

A host can also compile source at run time, without the `gogo` command.
In Go, `embed.Compile` takes the source files (a map of paths to
contents; `CompileFS` takes an `fs.FS`, `CompileDir` a path) and
returns the image `gogo build` would make:

```go
	img, err := embed.Compile(map[string][]byte{"main.gg": program}, nil)
	if err != nil {
		log.Fatal(err)
	}
```

Files at the top level are package main; a subdirectory is a user
package, imported under `CompileOptions.Root` (`"app"` serves `import
"app/util"`). Errors name the files by their keys (`main.gg:3:5: ...`).
The search path is empty unless `CompileOptions.Path` gives one, so a
build reads only its sources and the gogo libraries. `Compile` writes the
files into a temporary directory, which the compiler reads, and removes
it; calls may run on many goroutines at once.

A C host links `libgogoc.a` (`make libgogoc`), the same compiler built
as a Go c-archive, with the header
[`embed/gogoc/gogoc.h`](../../embed/gogoc/gogoc.h). `gogoc_compile`
takes a path (a directory or a `.gg` file) or, with `GOGOC_SOURCE`, the
text of one file; `examples/embed-c/compile.c` compiles and runs:

```c
    if (gogoc_compile(in, strlen(in), source ? GOGOC_SOURCE : 0, &img, &len, &msg) != 0) {
        fprintf(stderr, "%s\n", msg);   /* "main.gg:3:5: ..." */
        gogoc_free(msg);
        return 1;
    }
```

```sh
cc -std=c99 -Iembed/gogoc -Iruntime/include -o compile compile.c build/libgogoc.a build/libgogo.a -pthread
./compile -e 'package main

func main() { println("hi", 1+2) }'
```

On success the image comes with the warnings in `msg` (or `NULL`); both
are freed with `gogoc_free`. The call is thread-safe.

`libgogoc.a` carries the Go runtime: a 6 MB archive that adds about
5 MB to a program, and a few threads that start with the
program. A process can hold only one Go runtime, so it links at most one
Go c-archive, and a Go program does not link `libgogoc.a` at all: it
calls `embed.Compile`. As with `libgogo.a`, the archive's objects are
prelinked so that only the `gogoc_*` functions are global; the Go
runtime's C symbols (`crosscall2`, `x_cgo_init`, ...) are local, and
`make test-gogoc` links a host that defines functions of those names. A
host that only runs precompiled images needs none of this.

## 18.14 What is stable

From v0.2 the API has a compatibility promise: within a major version
(during 0.x, within a minor) functions keep their signatures and
meaning, and the size-first structs only grow at the end. From v0.3 the
driver API is part of it: host ports here and board ports (chapter 22)
lost their `GOGO_EXPERIMENTAL` mark, so a driver built against the 0.3
header runs on every 0.3.x. A minor release may still reserve a new
port name (section 18.7); a dotted name is never taken. A part still
taking shape is marked `GOGO_EXPERIMENTAL` in the headers and may change
in any minor release:

| stable | experimental |
|---|---|
| `gogo_new`, `gogo_load`, `gogo_start`, `gogo_step`, `gogo_next_deadline`, `gogo_run`, `gogo_free` | the flag `GOGO_CONFIG_CODE_LOAD`; the configuration's `grant`, `fs_root`, `fs_quota`, `max_ports`, `max_links`, `actor_memory`, `bytes_handles` and `bytes_per_actor` |
| the host table, `gogo_host_posix`, `gogo_new_posix` | `gogo_get_stats` and its fields |
| the configuration's `size`, `flags`, `mem_limit`, `max_actors` | `gogo_image_info_get`, `gogo_image_requires` |
| the error codes, `gogo_strerror`, `gogo_version`, `gogo_image_format` | `gogo_run_thread`, `gogo_join` |
| `gogo_post`, `gogo_close_posts` and the poster (`gogo_poster_new`, `_post`, `_close_posts`, `_free`) | |
| host ports: `gogo_register_port`, `gogo_port_emit`, `gogo_port_close`, `gogo_poster_port_post`, `gogo_port_driver` (from v0.3) | |
| board ports: `gogo_board_port`, `GOGO_BOARD_PORT` (from v0.3, book 22.8) | |

`GOGO_EXPERIMENTAL` expands to nothing. To see every place a program
leans on the experimental part, define it before the include as a
deprecation:

```
#define GOGO_EXPERIMENTAL __attribute__((deprecated("experimental")))
#include "gogo_posix.h"
```

The compiler then warns at each use (`make test-libgogo` builds its
host this way with `-Werror`, to keep it on the stable part).

The Go binding (`gogotools/embed`) and `libgogoc.a` (`gogoc.h`) are
outside the promise: they may change in any minor release. Their
experimental parts are the C API's (`Grant`, `FSRoot`, `FSQuota`,
`CodeLoad`, the VM parameters, `Stats`, image inspection).

## 18.15 Limits

- No network, TLS or board peripherals in the library yet; host ports are
  the way to give a program access to the host's own devices.
- At most 4 host ports per VM, 256 queued posts, and 255 bytes of name
  and 262,080 bytes of data per post. A post must also fit the receiver's
  memory limit beside its heap and mailbox.
- `gogo_port_close` belongs to the VM's thread; a host whose device goes
  away on another thread hands the news to that thread first (a flag it
  checks between steps, say).
- The `fs_quota` counts regular-file bytes only (section 18.8).
- `libgogoc.a` brings the Go runtime, and only one Go runtime fits in a
  process (section 18.13).
