# gogo design

This document describes how gogo works: the language subset, the actor
model, ports, the value representation and memory layout, the image
format, the scheduler and the main subsystems (network, storage, input,
hot loading, audio, TLS). It is the reference for the VM and the
compiler. The user-facing guide is the book ([docs/book](book/README.md));
open limitations are in [known-issues.md](known-issues.md).

## 1. Intent

gogo runs a set of small, isolated actors, written in **Go syntax**, on
microcontrollers (today the ESP32-S3 boards M5StickS3 and Cardputer ADV;
RP2040 boards are planned) to manage sensors, screens, keys and other
peripherals. It borrows AtomVM's core ideas (lightweight processes, a
heap per process, mailboxes, preemption by reductions, links, monitors,
supervision trees, "let it crash") but is **not compatible with BEAM**:
the language, the bytecode and the memory layout are its own.

It is also a research project: the whole system should be small enough
for one person to read completely, and a clean design comes before
features.

## 2. Goals, non-goals, anti-goals

**Goals**
- Actor code is written in Go syntax, in `.gg` files (editors highlight
  them as Go; gopls does not apply). Programs run **only on the gogo VM**;
  running them with `go run` is not a goal.
- Real isolation between actors: an actor that crashes, loops forever or
  exhausts its own memory limit affects no other actor and not the VM.
- Run on small microcontrollers (down to RP2040 class: 264 KB RAM, 2 MB
  flash, Cortex-M0+) and drive real peripherals.
- The same VM runs on macOS and Linux (the host build, for development
  and tests, not a hardware target).
- Readable code size. The VM core (`runtime/vm/*.c`, tests and
  `check32.c` excluded) is about 5.6k lines of C (5 626 in November
  2026) and the compiler about 5.9k lines of Go, tests excluded. Both
  first aimed at about 5k; hot loading, the off-heap `bytes.Bytes`
  table, the port side of the stream protocol and the internal
  invariant checks took them past it, and each was worth its lines. The
  budget that is enforced is the VM core's code size (64 KB on the
  ESP32-S3, `make vmsize`); its line count is recorded beside it, so
  growth stays visible (section 5.10).

**Non-goals**
- Full Go compatibility: channels, generics, reflection, `unsafe`,
  `recover` (and `defer` beyond its static form) and shared memory
  between goroutines are out.
- Running the actors of one VM on several threads (a shared heap with
  work stealing), JIT. Distribution came later as its own layer
  (§5.13), and servers use many cores by running several VMs, one per
  thread (§5.14).
- Go standard library compatibility; gogo has a small library of its own.

**Anti-goals (failures even if achieved)**
- Becoming a Go compiler clone that keeps adding features for
  compatibility.
- Any way for actors to share mutable state.
- Any single actor's error crashing the whole VM.
- Trading readability for speed with macro tricks (compare AtomVM's
  `opcodesswitch.h`).

## 3. Constraints

- **The VM is plain C99 with no third-party libraries.** It depends only
  on the C library and POSIX; the exception is a board's platform layer,
  which uses the chip vendor's SDK (ESP-IDF) and lives only under
  `platform/<board>`. The VM's test framework is its own (a small
  assertion and test runner). TLS (`runtime/net/tls/`) uses mbedTLS, the
  one external library, and only in the `tls` port.
- **The host tools (the `gogo` command, the compiler) are written in Go
  with only the Go standard library.**
- The same VM sources compile for the microcontrollers and for Unix.
- Memory: **an actor must be as small as possible, no larger than in
  AtomVM.** An idle actor (blocked in `Receive`, no pending messages)
  aims at 160 bytes or less on 32-bit, with a hard limit of 256 bytes; a
  small board should hold 1000 idle actors. For comparison, AtomVM's
  idle process reports 552 bytes in `process_info(memory)` on 64-bit.
- The compiler runs on the computer; the device has no compiler.
- The program image lives in flash and is executed in place: constants
  are not copied into RAM.

## 4. Approach

Three approaches were considered:

| Approach | Description | Trade-off |
|---|---|---|
| **A. Go subset -> own bytecode -> C VM (chosen)** | the compiler is written in Go and uses `go/parser` and `go/types` as its front end | Go syntax, real isolation, fits a microcontroller, readable end to end; costs: only a subset, and an own standard library |
| B. TinyGo, goroutines as actors | only a supervision library to write | no isolation, cooperative scheduling |
| C. TinyGo -> wasm, one WAMR instance per actor | full Go, real isolation | tens of KB per instance; the VM is not our own |

BEAM compatibility (a trimmed AtomVM) and an Erlang-like language of our
own were also considered and rejected in favour of Go syntax.

## 5. Design

### 5.1 Components

1. **The compiler** (`compiler/`, driven by the `gogo` command in
   `cmd/gogo/`; Go standard library only): `go/parser` -> `go/types`
   (32-bit sizes) -> subset check (`compiler/check.go`) -> code
   generation -> a bytecode image (`.ggb`). Sources are the `.gg` files
   of a directory (`compiler.SourceExt`), or one file (`gogo run x.gg`);
   a first line starting with `#!` reads as an empty line, for
   executable scripts. The loader (`compiler/load.go`) parses package
   main from the build root, then loads each import depth first: the
   `gogo/X` libraries (system packages included) from the embedded `lib/`,
   and user packages, every other import path, from disk. A user package
   is found in the build root when the path's first element is the root
   directory's name (`app/util` is `<root>/util/`), else in each
   directory of the search path in turn (`compiler.Config.Path`:
   `-path`, `$GOGOPATH`, or `$HOME/gogo`); the first directory with `.gg`
   files wins, and more than one is a warning (`Program.Warnings`). User
   packages compile exactly like libraries (they join `Program.Libs`, in
   dependency order), so their types are the image's own module types,
   their constant opens count for the requirements and their
   `//gogo:optional` covers their own opens. Their package clause must
   be the directory's name and `main` is only the root's; cycles and
   missing packages are errors naming the chain or every place
   searched. A program that imports no user package compiles exactly as
   before.
2. **The VM** (`runtime/vm/`, C): image loader, interpreter, scheduler,
   per-actor heaps and GC, mailboxes, timers, the port (peripheral driver)
   layer and the module table.
3. **System packages** (`gogo/actor`, `gogo/port`, `gogo/bytes`,
   `gogo/net`, `gogo/fs`, `gogo/code`, `gogo/sys`, ...): gogo sources
   whose declarations the VM implements, each marked in its doc comment:
   `//gogo:builtin` on a function, method or type (bodies are
   `panic("gogo only")`, for `go/types` and the host toolchain; the
   compiler turns every call into a VM instruction or builtin) and
   `//gogo:reserved N` on a struct type with fixed reserved type id N.
   A system package may hold library code beside them (functions with
   real bodies), compiled into an image only where the program uses it.
4. **Libraries**, written in the gogo subset and compiled into every image
   that imports them: `gogo/supervisor`, `gogo/strings`, `gogo/strconv`,
   `gogo/dhcp`, `gogo/dns`, `gogo/http`, `gogo/sntp`, `gogo/kv`,
   `gogo/ringlog`, `gogo/journal`, `gogo/imulog`, `gogo/wav`, `gogo/sound`,
   `gogo/irproto`, `gogo/node`, `gogo/json`. All import paths are under `gogo/`, never a Go
   standard library path. `gogo/strings` and `gogo/strconv` work on bytes
   (no rune decoding). Importing a library compiles all of it into the
   image (no dead-function elimination). Libraries may import system
   packages and other libraries, without cycles. The package table, with each
   package's kind and requirements, is [lib/README.md](../lib/README.md).
5. **Platform layers** (`platform/`): `unix` (the board simulator `gogo-sim`, also built as `gogo-sim` for the tests, and `gogo-server`'s entry, with
   simulated peripherals) and `esp32s3` (one ESP-IDF firmware for both
   boards). RP2040 is planned.
6. **The embed layer** (`runtime/embed/`, public header
   `runtime/include/gogo.h`): the `gogo_*` API that host programs link
   as `libgogo.a` to run VMs inside their own process (§5.11).

**Repository layout.** `runtime/` is the C runtime shared by all boards:
`vm/` (interpreter and actors), `net/` (the network stack; `net/tls/` is
the TLS client port on top of it), `vfs/`, `stream/`, `input/`,
`console/` (the screen console and fonts), `dist/` (the `node` port of
distributed actors, §5.13; `dist/peer/`, the server peer protocol),
`server/` (the host-only server runtime: fixed VM workers, the I/O
owner, budgets, the blocking pool, §5.14), `embed/` (the embedding API's
implementation) and `include/` (`gogo.h`, the one public header). `platform/` holds only
board-specific code (`unix/`, `esp32s3/`). `compiler/` and `cmd/gogo/`
are the Go toolchain (Go module `gogotools`, the repository root). `lib/`
is the library source, `.gg` files, one directory per package (`gogo/X`
is `lib/X/`); its one Go file, `lib/embed.go` (package `gogotools/lib`),
embeds `lib/*/*.gg` into the compiler (`//go:embed`). The Go toolchain
does not read `.gg` files; `tests/lib_test.go` vets the library and runs
its host tests on a copy of `lib/` as a temporary Go module `gogo`.

### 5.2 The Go subset

**Supported today:**
- Types: `bool`; `int` (always 32 bits: the compiler type-checks with
  `types.StdSizes{WordSize: 4, MaxAlign: 4}`, so constant overflow is a
  compile error, and run-time overflow wraps in two's complement as in
  Go); `int64`; the sized integers `int8`, `int16`, `int32`, `uint8`
  (`byte`), `uint16`, `uint32`, `uint64` and `uint` (32 bits, like `int`;
  see Sized integers below); `string` (immutable bytes); `rune` (`int32`),
  the type of character literals (`range` over a string gives
  its bytes, 0..255, with no UTF-8 decoding: the loop variable keeps Go's
  static type `rune`, but its values are bytes); `float32` and `float64`
  (IEEE 754 as in Go, untyped float constants folded exactly at compile
  time and defaulting to `float64`; see Floating point below); slices;
  structs; `any`; func values and func literals (closures, any
  signature); named types of any integer or float type, `bool` and
  `string` (`type Code int`, `type Reg uint32`); `bytes.Bytes` and
  `bytes.Buffer`.
- Operators: arithmetic and comparison; string concatenation and
  comparison; bitwise `&`, `|`, `^`, `&^`, `<<`, `>>`, unary `^` and the
  compound assignments `&=`, `|=`, `^=`, `&^=`, `<<=`, `>>=`, on every
  integer type. Shifts follow Go: the count may be any integer
  type, a count at or above the width gives 0 for `<<` and 0 or -1 for
  `>>`, a negative count ends the actor with `badshift`; `>>` is
  arithmetic on a signed type and logical on an unsigned one, and the
  results of a type narrower than 32 bits are truncated after each
  operation.
- Slices: `make`, `append` (also `append(a, b...)`), `copy`, `len`,
  `cap`, indexing, element assignment and slicing; `len`, indexing and
  slicing of strings and `Bytes`.
- Arrays `[N]T`, values as in Go: literals (`[...]T`, index keys),
  indexing, `len`, `cap`, `range`, element and field assignment through
  them, arrays of structs and in struct fields. An array is a slice of
  length and capacity N (`MAKE_SLICE`). The compiler keeps them values:
  a local variable's array is written in place (`SETINDEX`), `a[:]`
  shares it and `a = b` copies `b`'s elements into it (`COPY`), so its
  slices see the change as in Go; every other array (in a field or an
  element) is never written in place: a write through it copies it and
  stores the copy back along the path, as a field write rebuilds a
  struct, so copies of a struct or of an array of arrays may share inner
  arrays. An array value is copied (`MAKE_SLICE` + `COPY`) whenever it
  goes into a variable, an argument, a result, a field or an element,
  unless it is a literal or a call result; `range` with a value variable
  over an array variable ranges over a copy. Rejected: slicing an array
  that is not a variable ("slice of an array that is not a variable"),
  arrays in an interface (so not a message on their own), `==` on arrays
  (it needs the comparison builtin planned with interfaces) and named
  array types. A closure that captures an array variable shares its
  array, which is written in place. No opcode of their own.
- Statements: `if`, `for` (three-clause, condition-only, infinite, and
  `range` over a slice, a string or an integer), the expression `switch`
  (tagged or not, several values per case, `fallthrough`) on integer,
  float, `bool`, `string`, PID and Ref values, type `switch` over an `any`
  value, `break` and `continue` (also labeled, on `for` and `switch`; no
  `goto`), `return` with any number of results (named or not), `const`
  and `iota`. The compiler lowers a switch to `EQ`/`EQ64` and `JMPT`
  chains, and labels to jumps: no opcode of their own.
- Functions with several results; variadic functions (the caller packs
  the `...T` arguments into a new slice, the nil slice when there are
  none, or passes the slice of `f(s...)` as it is); func values called
  through `CALLV`.
- Methods with value receivers on named struct types and named basic
  types (`type Celsius int`), in any package of the image; calls
  `x.M(args)`, method values `f := x.M` and method expressions `T.M`.
  Dispatch is static: a method is a function whose parameter 0 is the
  receiver, named `Type.Method` in the image (`app/geom.Point.Add` for a
  user package, `strings.T.M` for a library), so `gogo dis`, crash reports
  and `actor.Reason.Func` show it. `x.M(args)` passes `x` in the register
  right below the arguments; `x.M` is a closure that captured a copy of
  `x` (`MKCLOSURE`); `T.M` is the function itself. Structs are immutable
  values, so a method works on its own copy of the receiver, as in Go. No
  opcode of their own. Pointer receivers (15.6) are below, under
  Pointers.
- Field assignment: `p.X = v`, `s[i].X = v`, `a.b.c = v`,
  `m.Items[i].X = v`, `op=` and `++`/`--` on a field, and fields in
  multi-assignments (index operands and right-hand sides first, then the
  assignments left to right, as in Go). Structs stay immutable in the
  VM: a write builds a new struct (`GETFIELD` of every other field,
  `NEWSTRUCT`) and stores it back to the variable, or to the element
  with `SETINDEX`; on a path every struct is rebuilt, innermost first.
  A copy made before the write keeps the old value, as Go's value
  semantics require. Each write allocates one struct (2 + fields words)
  per struct on its path, the same as rebuilding it with a literal by
  hand. A variable that a closure captures and that is written is kept
  in a box (Closures, below): a field write goes to its box. No opcode of
  its own.
- Embedded fields: a struct may embed a named struct or a named basic
  type (not a pointer: "embedded pointer field not supported"). It is an ordinary field named after its type;
  go/types resolves a promoted selector to a path of field indices with
  Go's depth and ambiguity rules (an ambiguous selector is a type
  error). A promoted field read is one `GETFIELD` per level, a write
  rebuilds every struct on the path, and a promoted method is called
  (or made a method value) with the embedded value as its receiver, so
  no wrapper functions are generated. A method expression of a promoted
  method (`Outer.M`) is rejected, and so are the promoted methods of an
  embedded gogo stub type (`bytes.Buffer`, `fs.File`: builtins that take
  their own type), which are called on the field instead. For interfaces, the compiler's
  `gen.methodTable` lists a type's own and promoted methods with the
  field path to each receiver, which interface dispatch uses; a method
  promoted from an embedded interface is that interface's, called
  through its dispatcher on the field's value (`gen.methodFunc`). No
  opcode of its own.
- Pointers (image format 15.6): `&T{...}`, `&x` of a local variable,
  `new(T)`, `*p`, `p.X` (read and written), `*p = v`, `==` (identity) and
  `nil`, pointer receivers with Go's method sets (`x.M()` of a pointer
  method on a variable `x` takes `&x`; `p.M()` of a value method copies
  `*p`), `*T` in interfaces, type switches and assertions, and pointers to
  any type of the subset but arrays. A pointer is a reference to a
  mutable struct of a type of its own, one per pointer type, whose type
  row carries the flag `STRUCT_MUT` (term.h): the only structs `OP_SETFIELD`
  (67) writes in place. A pointer to a struct type `T` has `T`'s fields
  (the type `*T` is laid out as `T`), so `p.X` is one `GETFIELD` and
  `p.X = v` one `SETFIELD` on the pointer, and `*p` copies the fields into
  a new `T` (`NEWSTRUCT`): `T` stays a value, and a copy taken before a
  write through `p` keeps its fields (as `v := *p` does in Go). A pointer
  to any other type is a box of one field (`STRUCT_MUT | STRUCT_BOX`). A
  write below the pointer (`p.A.X = v`) rebuilds the value structs on the
  path, as a field write does, then stores the result with one
  `SETFIELD`. `GETFIELD` or `SETFIELD` of nil ends the actor with the
  reason `actor.Nil` (12, crash kind `nil`). Pointers compare by identity:
  `EQ` on the term, and `B_CMP` compares a mutable struct by identity
  (inside a struct or an interface). A send copies the target with the
  message, as a slice's array is copied, so the receiver gets its own
  target; pointers to one target within one message stay one target.
  Rejected: interior pointers (`&s[i]`, `&v.F`, and a pointer method
  called on a slice element or a field, or promoted from an embedded
  field: "interior pointer ... not supported", "needs a pointer to it"),
  pointers to arrays, embedded pointer fields, the method expression
  `(*T).M` of a value method, and `&` of a package-level variable. A
  local variable whose address is taken (`&x`, or implicitly by a pointer
  method) lives in such a box for its whole life (`findBoxed`): its
  register holds the box, and a read is a `GETFIELD` (or a copy of a
  struct). A three-clause `for` loop's boxed variable gets a new box,
  a copy, before each post statement, so each iteration has its own
  variable as in Go 1.22. A pointer to struct costs one object of 2 +
  fields words; a write through it allocates nothing.
- Package-level variables (15.6, D2 of the language plan): read-only and
  set when the program is built. The compiler evaluates each initializer
  (`compiler/codegen_global.go`): constants, `nil`, composite literals of
  structs, slices and arrays (also with index keys), conversions,
  another package-level variable, a field of a constant struct, and calls
  of functions whose body is a single `return` of one value (such as
  `errors.New`), evaluated with their arguments bound, at most 8 deep. The
  value is a term: an immediate, or a ref into the constant area, which
  gains `K_SLICE`, `K_ARRAY` and `K_BYTEARR` objects (and `K_INT` for an
  `int` outside 31 bits). A use is one `LOADK`; nothing runs at start-up
  and no actor holds a copy. Every write is a compile error (`package-level
  variable x is read-only`): an assignment, `++`, an element or field
  write on a path from the variable that does not go through a pointer,
  `copy` into it, `&x` and a pointer method on it. A write through a copy
  that shares a constant array (`t := table; t[0] = 1`, `copy(t, ...)`,
  or an `append` that would fill the array's spare room) ends the actor
  with `badcode`: `B_SETINDEX`, `B_COPY`, `B_APPEND` and
  `B_BYTES_COPYTO` refuse a constant array, and the elements read out of
  one get its module's tag (`field_term`). Rejected initializers: a
  pointer (`&T{}`: its target would be read-only), a func value, a call of
  anything else (`make`, a function of several statements), arithmetic on
  a function's parameters. A constant value keeps no actor's memory: a
  message that holds one carries the ref, so the receiver's copy is
  read-only too, and it cannot cross modules (`BadMsg`), except a string,
  an int or a float, which are copied.
- Maps (15.6, D4 of the language plan): `map[K]V` with `make` (a size
  hint is ignored), literals, `m[k]` (the value type's zero value for a
  missing key), `v, ok := m[k]`, `m[k] = v`, `m[k] op= v`, `m[k]++`,
  `delete`, `len`, `clear`, `range`, `m == nil`, maps in interfaces,
  type switches and assertions, and package-level maps (sorted when the
  program is built: constant keys of an integer, float, bool or string
  type). A map is a library, `gogo/maps` (a system package that every
  program using a map loads; only the functions it calls are compiled):
  a map value is a reference to a header, a struct of a type of the map
  type's own, flagged `STRUCT_MUT | STRUCT_MAP`, whose one field is the
  entries, a slice of keys and values alternating, sorted by key in
  `B_CMP`'s total order (`maps.compare` is `B_CMP` with its array
  argument and a mode: array keys compare element by element, a NaN
  equals a NaN and sorts before the other floats, and a func, a pointer
  or a map at any depth of a key, or for an interface key type a slice
  at its top, is unordered, which the library turns into Go's panic,
  `hash of unhashable type`; a slice deeper in a key compares element by
  element, as an array). A key that
  is not equal to itself under Go's `==` (a NaN, or a struct holding one)
  is never found and each insert adds an entry after the equal ones, as
  in Go; when the body changes the map's length, `range` steps to the
  first key above the last one in the total order, so it ends even if the
  body inserts a NaN key at every pass (NaN keys not yet reached, equal to
  the last one, are then skipped). A lookup is a binary search;
  an insert or a delete moves the entries after it with `B_COPY`, O(n),
  and writes the header with `SETFIELD`. The compiler lowers each
  operation to a call (`compiler/codegen_map.go`), passing keys and values
  as they are, with no interface conversion: a key is converted to the
  key type (an interface key boxed as any value going into one) and an
  `int64` or `uint64` key is boxed (`BOX64`), so that a map's keys have one
  representation and sort by value (a `uint32` or `uint64` key sorts by
  its signed bit pattern); a value read back is the value type's (an
  array is copied, as Go copies it). `range` calls `maps.next` with the
  index and key the last step left: the next entry is the first whose key
  is above the last one, so the body may delete (an entry not yet reached
  is not produced) and insert (a later key is produced), as Go allows,
  and the order is the keys' own: deterministic, unlike Go's. A write to
  a nil map ends the actor with `actor.Nil`; reading one gives the zero
  value. A map is a reference: assignment shares it; a send copies it
  with its entries. Keys may not hold pointers, maps or funcs (they
  compare by identity, an order the GC changes): "map with key type ...:
  a pointer key". `println` prints a map as `map[k:v ...]`
  (`out_term`, from the header's `STRUCT_MAP` flag).
- `gogo/fmt` (15.6): `Sprint`, `Sprintln`, `Sprintf`, `Print`,
  `Println`, `Printf` and `Errorf` (with `%w`: the error wraps the first
  `%w` operand, which `errors.Unwrap` and `errors.Is` see), the verbs
  `%v %d %s %q %x %X %o %O %b %c %U %t %e %E %f %F %g %G %%`, the flags
  `+ - # space 0`, widths and precisions (also `*`). It is library code
  (`lib/fmt`) on `gogo/strconv` and interfaces: an `error` or `Stringer`
  operand prints through its method (dispatch, for `%v %s %q %x %X`), the
  basic types through a type switch, and anything else (a struct, a
  slice, a map, a pointer, a value of a named type) as `println` prints
  it, through builtin 61 `B_SPRINT`, which runs `println`'s walk into a
  new string (or to the console, for `Print*`). So a box prints as its
  value (`STRUCT_BOX`), a pointer as `&` and its target, a map as
  `map[k:v ...]` in key order. A system package: only the functions a
  program calls are compiled. Its float formatting does not make an image
  require `float` (image format, §5.6). Differences: a field's `String` or
  `Error` method is not called inside a struct, slice or map; a nested
  `uint32` or `uint64` prints signed; a pointer below the top prints its
  target, not an address; `%p` and `%T` are not supported; `%s` of a
  `[]byte` prints its elements; a nil pointer or map in an interface
  prints `<nil>`.
- Static `defer`: `defer f(args)` anywhere but inside a loop (within its
  own function: a func literal is a function of its own), so each defer
  statement runs at most once per call. The function value, receiver
  and arguments are evaluated at the statement, into registers reserved
  for that defer; each `return` (and the end of a function without
  results) compiles the deferred calls itself, last deferred first. A
  return statically knows which defers ran before it: one later in the
  source has not (only a loop could jump back), one in an enclosing block
  has; a defer in a nested block (an `if`, a `switch` clause) gets a flag
  register, set at the statement and tested at the returns outside that
  block. Deferred calls run on **normal returns only**: a crash, a
  failed check and `actor.Exit` end the actor without running them (its
  ports and files are closed as it ends, §5.8), and there is no
  `recover`. With named results, a return with values sets them before
  the deferred calls run, as in Go, and a deferred func literal that
  captures one may change it (the result then lives in a box, Closures
  below, and the return reads it after the deferred calls). Rejected: `defer` inside a loop, a deferred call whose single
  argument is a multi-value call. No opcode, no run-time defer list.
- Interfaces, `error` included, with closed-world dispatch: the image
  holds every type its interface values can hold (a module's own types
  never leave it, D9 of the language plan; reserved types are global),
  so a method call on an interface value is a `CALL` of a dispatcher
  the compiler generates per interface method (named
  `Interface.Method`, `error.Error`): a `TYPEIS` chain over the image's
  named types that have the method, promoted ones included (a box is
  unwrapped, an embedded receiver loaded, with `GETFIELD`), each calling
  its implementation, ending in a panic (`invalid memory
  address or nil pointer dereference`) for nil. An assertion or a type
  switch case to an interface type calls a generated test, a `TYPEIS`
  chain over the implementing types (`Interface.(is)`). Interface
  embedding, interface-to-interface assignment, method values of
  interface values and `I(x)` conversions work; method expressions
  `I.M` do not. `panic` of an error prints its `Error()`. No opcode of
  their own; the VM's own types (`Bytes`, `Buffer`, `fs.File`) are not
  candidates, as their methods are builtins: the checker rejects such a
  value (or a struct embedding one) going into an interface whose
  methods it would provide (`checker.vmMethods`), so a call never
  reaches a dispatcher without its case.
- Interface values (`any`): a value is its own term; an `int64` goes in
  as a `K_INT64` box (`BOX64`), a sized integer (`byte`, `rune`,
  `uint32`, `uint64`, ...: box type `byte`, `int32`, ...) and a value of a named
  non-struct type (`type Celsius int`) in a one-field struct of their own
  type id (a constant one in the const area), so `TYPEIS` tells every
  type apart; type switches and assertions (`x.(T)`, `v, ok := x.(T)`)
  unbox. A failed `x.(T)` panics (`interface conversion: ...`). An
  `int64` taken out of an interface goes back to its plain
  representation (an immediate when it fits).
- `==` on structs, arrays and interface values, and a `switch` on them,
  compare with builtin 57 `B_CMP` (15.4, `runtime/vm/strs.c`): a total
  order of two values, by kind first, then by value: ints, `int64`s and
  floats by value (a NaN equals nothing, `-0 == 0`; `float32` and
  `float64` are different kinds), Refs by serial, strings and `Bytes` by
  their bytes, structs of one type field by field, arrays (slices) element
  by element, anything else by its term (bools, PIDs and `nil`; a func or
  `Buffer` by identity). A slice held by an interface equals nothing
  (Go: false, or a panic for two slices of one type): B_CMP compares a
  top-level slice by its elements only when a third argument says the
  values are arrays; a slice deeper inside compares by its elements, as
  an array. Values of different dynamic types are never
  equal: an `int64` is boxed inside an interface and plain outside one,
  so an `int` and an `int64` of one value differ. Maps (later) order
  their keys with it. The walk does not preempt; nesting deeper than 64
  levels (other than through a struct's last field or an array's last
  element) is `badcode`, and so is a walk past 65536 visited terms
  (`CMP_BUDGET`, deep_live's limit: values that share parts have many
  paths), so one compare cannot freeze the VM. Floats are ordered by
  `floats.c`'s `float_order`, the order of `OP_LTF` / `OP_EQF`.
  Unlike `EQ`, it does not make a value of a gone module `badcode`.
- `println` of any value of the subset except `Bytes` and `Buffer`;
  slices print their elements, `[1 2 3]` (Go's `println` prints
  `[len/cap]address`). Nesting deeper than 16 prints as `{...}` /
  `[...]`, and a value prints at most 65536 terms, then ` ...`.
- Programs: one `package main` (the build root), possibly in several
  files, plus the `gogo/...` libraries and user packages: any other
  import path, found in the build root (`app/util` is `<root>/util/`)
  and then in the search path (`$GOGOPATH`, default `$HOME/gogo`;
  `gogo build -path`), first match wins. No `go.mod`, no versions; a
  package's name is its directory's name (§5.1, the loader).

**Not supported yet:** nothing of the planned "language completeness"
milestone is left (generics, goroutines, channels, `select`, `recover`
and `unsafe` are out of the design). Each is rejected at compile time with a `<what> not supported` error
(`compiler/check.go`). There is no `gogo/fmt` or `gogo/errors` package.

**Out of the design:** channels and `select`, the `go` statement (use
`actor.Spawn`), generics, `recover`, a `defer` inside a loop,
reflection, `unsafe`, complex numbers, `uintptr`.

**Floating point** (image format 15.2, the firmware option `GOGO_FLOAT`,
the requirement `float`):
- Go semantics: `+ - * /`, comparisons and negation, `++`, `--` and the
  compound assignments, IEEE 754 round to nearest even, NaN unordered
  (`NaN != NaN`), `-0 == 0`. Division by zero gives `+Inf`, `-Inf` or
  `NaN`, never a crash. `float32` arithmetic is rounded to `float32` after
  each operation, as in Go.
- Conversions: `float32(x)` and `float64(x)` of any integer or float;
  `int(f)`, `int64(f)` and `byte(f)` truncate toward zero. Where Go leaves
  the result to the implementation (NaN, or out of the target's range),
  gogo does what Go does on arm64: NaN gives 0, and a value out of range
  the nearest end (`int(1e10)` is 2147483647: `int` is 32 bits). `byte(f)`
  is the low 8 bits of that saturated `int` (`byte(300.7)` is 44,
  `byte(-1.5)` 255, `byte(1e10)` 255), which also matches arm64 Go.
- Constants: go/types' exact arithmetic folds constant expressions
  (`1.0/3`, `math.Pi * 2`); a typed `float32` constant is rounded once.
- `println` prints a float as Go 1.27's `println` does:
  `strconv.FormatFloat(v, 'g', -1, width)` at the value's own width, the
  shortest digits that read back as the same value (`1.5`, `0.1` for
  `float32(0.1)`, `1e+21`, `5e-324`, `-0`, `NaN`, `+Inf`). Older Go
  releases printed `+1.500000e+000`; gogo follows the current format.
  The conversion is exact (a small bignum, no libc `printf`) and lives in
  `runtime/floatlib` with the rest of the decimal code: the VM core only
  calls `floatlib_print` from `println`. It is checked against Go over a
  generated corpus (`tools/floatcorpus`).
- `gogo/math` (a stub: `Sqrt`, `Floor`, `Ceil`, `Trunc`, `Round`,
  `RoundToEven`, `Abs`, `Copysign`, `Signbit`, `Inf`, `NaN`, `IsNaN`,
  `IsInf`, `Max`, `Min`, the constants) and `strconv.FormatFloat` /
  `ParseFloat` (builtins of the system package `gogo/strconv`, which is
  compiled only where used, so a program that imports strconv for `Atoi`
  needs no float support; `ParseFloat` is library code that turns the
  builtin's bool into Go's error) are the `B_FLOAT` builtin in
  `runtime/floatlib`, outside the VM core, without libm and without the C
  library's conversions: `ParseFloat` parses Go's syntax (underscores
  included) and rounds exactly on the same bignum, at either width (a
  libc `strtof` need not: the boards' picolibc keeps 9 significant digits
  and can round a longer `float32` input the wrong way).
- Stack: `println` of a float takes about 0.9 KB of C stack (the
  shortest-digit bignums), `FormatFloat` with a precision about 1.6 KB
  (an 800-byte digit buffer besides), `ParseFloat` about 1 KB (two
  3.7-kbit bignums); the VM task's stack on the ESP32-S3 is 16 KB.
- Speed: values are boxed (every result allocates a 2- or 3-word heap
  object). `float32` arithmetic uses the ESP32-S3's single-precision FPU
  (`OP_ADDF` .. `OP_DIVF` on two `float32` boxes never widen to double);
  `float64` is software there (libgcc). The interpreter and the boxing
  dominate both: on the StickS3 a loop of 20000 `x = x*0.999 + 0.25` takes 313 ms in `float32`, 409 ms in `float64` and 226 ms as the same loop on `int`s, so a `float64` operation costs about twice a
  `float32` one. On an RP2040 (no FPU) both are software.

**Sized integers** (image format 15.3 for what they add to the VM):
- Go semantics for `int8`, `int16`, `int32`, `uint8`, `uint16`, `uint32`,
  `uint64` and `uint`: wraparound at the type's width after every
  operation, truncating signed division (`MinInt8 / -1` is `MinInt8`),
  unsigned division, remainder, ordering and `>>`, shift counts of any
  integer type (an unsigned count is never negative), division by zero
  ending the actor with `divzero`, constant overflow a compile error
  (go/types folds constants with 32-bit `int` and `uint`).
- Representation: two, as before. A type of at most 32 bits is an `int`
  term (a 31-bit immediate, a `K_INT` box beyond), a 64-bit one an `int64`
  term (immediate or `K_INT64` box). An unsigned value is stored as the
  bit pattern of the signed type of its width: `uint32(1<<32 - 1)` is the
  `int` -1, `uint64(1<<64 - 1)` the `int64` -1. So equality, `+ - * & | ^
  &^ <<` and negation are the signed ops at every width. A type narrower
  than 32 bits always holds an in-range value (an immediate): after an
  operation that can leave the range, `OP_CONV` modes 2-5 cut the result
  back (`uint8`, `uint16`, `int8`, `int16`; `& | ^ &^ >>` cannot leave it,
  nor can an unsigned `/` or `%`).
- Unsigned ops: `uint64` has `OP_DIVU64`, `OP_REMU64`, `OP_LTU64`,
  `OP_LEU64` and `OP_SHRU64`. `uint32` (and `uint`) has no ops of its own:
  for `/`, `%`, ordering and `>>` the compiler widens both operands to
  `int64` (`OP_CONV` c=6, zero-extending: exact, and on 0 .. 2^32-1 the
  signed `int64` op is the unsigned one), uses the `int64` op and takes the
  low 32 bits back (`OP_CONV` c=0). That costs two or three extra
  instructions for those operators on `uint32`, in exchange for about 150
  bytes of VM core.
- Conversions: within the `int` representation the bits stay, except into
  a narrower type, which cuts them; into `int64`/`uint64` a 32-bit value is
  sign-extended (`OP_CONV` c=1) or zero-extended (c=6, from `uint32`);
  out of it, the low 32 bits (c=0). With floats: `uint32` goes through its
  `int64` value both ways (`uint32(f)` is the low 32 bits of `int64(f)`,
  as Go on arm64 does), a narrow type through `int` (as `byte` did);
  `uint64` to a float and back is a short compiled sequence over the
  signed conversions (halving above 2^63 with a sticky bit, so it rounds
  once; NaN and negative values give 0, values from 2^64 the maximum, as
  Go on arm64).
- `println` prints unsigned values unsigned: a `uint32` argument is
  widened to its `int64` value, and a `uint64` one is marked in the mask
  that `B_PRINTLNU` takes before the values (bit i, i < 30). Inside a
  struct, slice or array the static type is lost, so `println` of a value
  holding a `uint32`, `uint` or `uint64` is rejected.
- Not in `any`: inside an interface a sized integer would be an `int` or
  `int64` that `TYPEIS` could not tell apart (rejected like `byte` and
  named basic types; the planned boxing of named non-struct types would
  lift it). As struct fields, slice and array elements they go anywhere,
  messages included. Indexes may be any integer of up to 32 bits.
- `gogo/strconv` gains `FormatUint`, `ParseUint` and `ParseInt` (with a
  bit size), in `lib/strconv/unsigned.gg`, a `//gogo:ondemand` file: the
  compiler emits its functions only when the program refers to them
  (`onDemandUsed`: a walk over the other files' identifiers, then over the
  bodies of the functions found), so an image that imports strconv for
  `Itoa` is unchanged. They are written with `int64` operations on the
  `uint64`'s bits, so even a caller stays at 15.0 unless it uses unsigned
  ops itself. This is per-file inclusion, not dead-code elimination: an
  ordinary library function is still compiled in whether used or not.

**Closures share what they capture** (15.6, D7 of the language plan).
A func literal copies each captured variable into the closure when it
is created (the capture slots of its `K_CLOSURE`). A variable that is
never assigned after its declaration gives the same result as Go's
capture by reference. One that a closure captures and that is assigned
after its declaration, inside or outside a closure (`=`, `op=`,
`++`/`--`, a `:=` redeclaration, a field write, a `return` with values
for a named result), lives in a box instead, the box of a pointer to it
(`findBoxed`, `compiler/codegen_ptr.go`): its register holds the box,
closures capture the box, and reads and writes go through it, so every
side sees every write, as in Go. An array variable needs no box: it is
written in place already. Loop variables are per iteration, as in Go
1.22: a three-clause `for` loop's variable that only its post statement
assigns needs no box (each iteration's closures copy that iteration's
value), and a boxed one gets a new box, a copy, before each post
statement; a `range` loop's variables are declared fresh each iteration.
A closure passed to `actor.Spawn` is copied into the new actor, boxes
included, so from then on the child's variables are its own.

### 5.3 The actor API (`gogo/actor`)

The authoritative definition is `lib/actor/actor.gg`.

```go
type PID struct{ /* opaque */ }
type Ref struct{ /* opaque; == and != compare */ }
type Reason struct{ Code int; Func string }   // exit reason, §5.8
type Options struct{ MaxMemory int }          // bytes; 0 = the platform default
type ProcInfo struct{ Memory int }
var NoPID PID                                   // the zero PID, actor.PID{}: names no actor

func Spawn(f func()) PID
func SpawnLink(f func()) PID                    // spawn and link atomically
func SpawnOpt(f func(), opts Options) PID       // with a memory limit
func Self() PID
func Send(to PID, msg any)
func Receive() any                              // the next message, FIFO
func ReceiveTimeout(ms int) (msg any, ok bool)  // ms == 0 only looks
func Call(to PID, req any, timeoutMs int) (reply any, err error) // request/reply with a Ref; err: below
func Reply(req Request, reply any)              // the server side of Call
func Link(p PID); func Unlink(p PID)
func Monitor(p PID) Ref; func Demonitor(r Ref)
func TrapExit(on bool)
func Exit(code int)                             // exit with a reason code
func Kill(p PID, code int)                      // send an exit signal
func MakeRef() Ref
func Register(name string, p PID) error         // errors.NoProc (p not alive), errors.Exists (taken)
func Whereis(name string) (PID, bool)
func Unregister(name string)                    // only the registering actor may
func SendAfter(to PID, msg any, ms int) Ref; func CancelTimer(r Ref) bool
func Sleep(ms int); func Now() int64            // ms since the VM started
func Info(p PID) ProcInfo
func Limit(p PID) int                           // p's memory limit in bytes (15.8); 0: no live local actor
func Fail(code errors.Code) int                 // exit reason Failed + int(code) (64..99)

// System messages
type ExitMsg struct{ From PID; Reason Reason }
type DownMsg struct{ Ref Ref; From PID; Reason Reason }
type Request struct{ From PID; Ref Ref; Body any }
```

Reason codes: `Normal`, `Killed`, `OutOfMemory`, `MailboxOverflow`,
`NoProc`, `DivZero`, `BadCode`, `Shutdown`, `BadShift`, `BadMsg` (a value
that may not cross modules or nodes was sent, §5.4.4, §5.13), `Panic`
(`panic(v)`), `NoConnection` (the node of a linked or monitored remote
actor became unreachable, §5.13), `SystemLimit` (a non-reusable identity
namespace is exhausted); user codes start at 100.

A type switch takes the place of Erlang's pattern matching on receive:

```go
for {
    switch m := actor.Receive().(type) {
    case ButtonPressed:
        count++
        actor.Send(screen, ShowText{strconv.Itoa(count)})
    case actor.Request:
        actor.Reply(m, count)
    }
}
```

**Selective receive** exists in one form only: `Call` waits for the
reply carrying its Ref and leaves other messages in the mailbox. There
is no general selective receive (no O(n) scans, simpler semantics).
`Call` does not return early when the server dies; it waits for its
timeout.

**Call's error** (15.7) is a shared code of `gogo/errors`: `nil` when
the reply came, `errors.Timeout` when none came in time (a server that
died meanwhile included), `errors.NoProc` at once when the target is no
live local actor (exited, never existed, the zero PID, a port), and
`errors.NoConnection` at once when it is a remote PID the node cannot
reach: its node is gone or goes while the Call waits, the PID names
nothing any more, or the table of remote Calls in flight is full (the
reason a `Monitor` of such a PID gets is `actor.NoConnection` too).
`actor.Call` is library code over builtin 58 `B_CALL_ERR`, which returns
`(reply, code)`; images before 15.7 keep `B_CALL` and its `(reply, ok)`.
`actor.Register` likewise returns an error (15.7, builtin 59
`B_REGISTER_ERR`): `errors.NoProc` if the PID is not a live local actor
(checked first), `errors.Exists` if the name is taken; `B_REGISTER`'s
bool stays for older images. A `Call` or `Register` whose result is
discarded (an expression statement) compiles to its builtin alone,
without the library function and the `errors.Code` row the error needs.
`actor.Whereis` keeps `(PID, bool)`: a
lookup in the VM's own table is map-like and has no other way to fail,
while `node.Whereis` asks another node and returns an `error`.

**Send semantics.** `Send` deep-copies the message (slices and nested
structs included); the receiver gets an independent copy. This differs
from Go's aliasing and is the price of isolation.
- The copy **preserves internal sharing and cycles** (two fields that
  point to one object point to one copy). It reuses the GC's copying
  algorithm: forwarding marks are written into the source objects during
  the copy and restored afterwards, so no visited table is needed.
- PIDs, Refs, ports, frozen off-heap `Bytes` and constants in flash are
  passed as they are, not copied.
- Closures may be sent (the function and its captures are copied).

**Spawn** deep-copies the closure's captured variables into the new
actor's heap.

### 5.4 Ports (peripherals)

A peripheral is a **port**: a special actor implemented by a C driver.
It has a PID, takes command messages and sends event messages to its
owner. The API is `lib/port/port.gg`: `Open`, `Close`, `Handoff`, the
stream protocol (`Chunk`, `Out`, `Done`, `Closed`) and the host-port
types (`Host`, `Post`). Each device's types are in its own package
(`gogo/gpio`, `gogo/kbd`, `gogo/power`, `gogo/imu`, `gogo/ir`,
`gogo/audio`, `gogo/screen`, `gogo/net`).

```go
led, err := port.Open("gpio", gpio.Config{Pin: 25, Mode: gpio.Output})
actor.Send(led, gpio.Write{Value: 1})
btn, err := port.Open("gpio", gpio.Config{Pin: 15, Mode: gpio.InputPullUp, Edge: gpio.Falling})
// the owner then receives gpio.Edge{Pin, Value} messages
```

- `port.Open(driver string, cfg any) (actor.PID, error)`: the caller
  becomes the owner. An unknown driver, an invalid configuration, a busy
  resource or a lack of memory gives an `errors.Code` and the zero PID:
  the VM keeps the reason as a shared error code, `vm->open_err`
  (`NotFound`, `BadArg`, `TooMany`, `NoMemory` or `Busy`, `port.h`).
  `port.Open` is library code over builtin 26, `B_PORT_OPEN`, which
  returns only a bool: on a failure it reads the reason right away with
  `B_FS` operation 14, `FS_OPENERR` (15.4; no instruction runs in
  between that could let another actor open a port). The interpreter
  answers that one operation itself (`VM_FS_OPENERR`, `opcodes.h`; 24 bytes
  of VM core), the file system hook never sees it, so a board or
  host without `vfs` still gets the reason rather than `badcode`; images
  compiled before this behave the same, with no new builtin or image
  minor. `fs.Open` reports the same reason.
  `port.Close(p)` closes a port; stale or unknown PIDs are ignored.
  `port.Handoff(p, to) bool`: the owner hands the port to another live
  actor; later events go to `to`, the port closes when `to` exits, and
  the port's accounting (driver state, `Bytes` the port holds) moves
  with it. It returns `false` and changes nothing if the caller is not
  the owner, `to` is not a live actor, or `to`'s quota cannot take the
  accounting. Handing a port to oneself only resumes a paused port (a
  freshly accepted TCP connection).
- Any actor holding a port's PID may send it commands; events go only to
  the owner and count against the owner's mailbox quota. A port closes
  when its owner exits, and the VM closes every open port when it ends.
  `Kill` on a port is `Close`. Ports cannot be linked or monitored;
  `SendAfter` to a port is silently ignored, and a `Call` to one fails
  at once with `errors.NoProc`.
- `gpio.Config{Pin, Mode, Edge, DebounceMs}`: Mode is `Input`,
  `InputPullUp`, `InputPullDown` or `Output`; Edge is `None`, `Rising`,
  `Falling` or `Both`; `DebounceMs <= 0` means 20 ms. Pins the platform
  uses itself (the screen, the PM1, PSRAM, USB, the SD card, the
  keyboard, ...) fail to open.
- A driver is a table of C functions (open, command, close, and optional
  hooks such as `command_term` for structured commands, `handoff`); new
  peripherals need no change to the VM core. A generic driver (`gpio`,
  the input ports) is one runtime implementation; a board lists an
  instance of it over its hardware layer (`PortDriver.hw`, §5.11.1).
  The port table grows in chunks of 16 up to a cap per VM
  (`GOGO_MAX_PORTS`, 16 on a board, 1024 in the host VM, at most 2048;
  §5.13).
- Interrupt and input events go through a lock-free single-producer ring
  (`GOGO_EVQ_CAP`): an ISR only writes the ring, without locks or
  allocation, and the scheduler drains it each round into messages.
  `platform_wait` has latched-wakeup semantics: a producer calls
  `platform_notify()` (ISR-safe), and no wakeup is lost. Larger sources
  (the network, input, TLS) register as event sources (`PortSource`,
  `runtime/vm/port.h`) that the scheduler drains, and it does not sleep
  while a source reports pending work.
- Unix: `gpio` reads simulated events from stdin (lines `pin value` and
  `sleep ms`; golden tests use an `input` file). `gogo run --key c=pin ...`
  is a terminal mode that maps keys to pins; Ctrl-C and SIGTERM restore
  the terminal first; Ctrl-D ends input. Outputs are printed.
- ESP32-S3: `gpio` uses GPIO interrupts (StickS3: KEY1 = G11, KEY2 =
  G12). On a single-edge pin, the driver (`gpio_edge`, `runtime/gpio/`,
  the same on every board) drops an edge in the same direction that
  arrives within `DebounceMs` after an unreported opposite change
  (release bounce).
- Board line aliases, every board: a `Pin` from 1000 up (`gpio.ButtonA`
  1000, `ButtonB` 1001, `LedRed`/`LedGreen`/`LedBlue` 1010-1012, `Led`
  1013) names a line through the HAL's alias table (`GpioHal.aliases`,
  entries `GpioAlias{alias, pin, invert, bias, release}`). `gpio_open`
  resolves it first: a missing alias is NotFound, the physical pin then
  goes through the reserved and open checks (an alias and its pin are
  one line: Busy). An aliased line has logical polarity (a button reads 0
  pressed, an LED is on at `Write{1}`): the shared driver XORs `invert`
  into write, read and `gpio_edge`, and the HAL's `config` gets the
  output's first electrical level, so an active-low LED does not flash at
  open. An input alias's `bias` replaces the mode's pull. Both paths
  need the alias: `GpioPin` gains `alias` (the number events report) and
  `invert`, written before `open`, for the edge path; the port's
  `state[0]` packs bits 0-15 = physical pin, 16-30 = alias (0: raw pin),
  31 = invert, for commands and close. `release` (`GPIO_RELEASE_PULL` or
  `DRIVE`) is the HAL's rule for an inverted output at close. Tables:
  `runtime/gpio/gpio_boards.h` (StickS3 A G11, B G12; Cardputer A G0),
  shared by the firmware, gogovm (the host table is the StickS3's) and
  `gogo-sim --board`; a Pi's comes from its board profile.
- Debounce, every board: the gpio driver debounces each port's events on
  the scheduler thread, in its `PortDriver.event` hook (`gpio_event`;
  the port layer hands a driver with that hook its ring events instead of
  delivering them): an edge at least `DebounceMs` after the last delivery
  is delivered at once, one inside the window is held (the latest wins),
  and when the window ends the held level is delivered if it differs from
  the last one, which opens a new window. The window ends are the
  driver's event source, registered in a VM by the first open of a
  debounced input and kept (its context is the count of ports holding a
  value); with no source slot free that open fails with `TooMany`, so the
  debounce never silently stops. The VM
  core has no debounce of its own (it had, in the port layer, for this
  one driver).

Not yet: `uart`, `i2c` and `spi`. The board's screen is a console that
mirrors stdout and stderr; the `screen` port (§5.4.9) takes it over as a
text grid while it is open.

### 5.4.1 The network stack

- **Layers.** `runtime/net/` is plain C (Ethernet, ARP, IPv4, ICMP echo,
  UDP, TCP) and depends only on the platform hooks of
  `runtime/net/netif.h`. Above it are the ports `netif`, `udp`, `tcp`,
  `tcp_listen` and `tls`, and above those the libraries `gogo/dhcp`,
  `gogo/dns`, `gogo/http` and `gogo/sntp`, written in the subset. The
  system package `gogo/net` (`lib/net/`) holds the port types (reserved
  types 9-22 and 41).
- **Ports.** `netif` (`net.IfConfig{}`, one owner for the whole machine;
  command `net.SetAddr{IP, Mask, Gateway, DNS}`). `udp` (`net.UDP{Port}`;
  command `net.SendTo{Addr, Data}`; event `net.Datagram{From, Data}`, the
  payload a heap `K_BYTES` inside the message block; datagrams over the
  receiver's quota are dropped and counted, never killing it).
  `net.Subscribe()` (a builtin) makes the caller receive `net.Up{IP,
  Gateway, DNS}` and `net.Down{}`. `tcp` (`net.Dial{IP, Port,
  TimeoutMs}`; commands `port.Out{Data}`, `net.Shutdown{}`,
  `net.Resume{}`; events `net.Connected{}` and the stream protocol's
  `port.Chunk`, `port.Done` and `port.Closed{From, Reason}`, §5.4.6) and `tcp_listen`
  (`net.Listen{Port}`; event `net.Accepted{Conn}`: the new connection
  belongs to the listener and stays paused until `port.Handoff` or
  `Resume`).
- **Single receive slot.** The platform (the Wi-Fi task on CPU0) hands
  one frame to the stack's only receive slot with `net_rx_offer` (copy or
  drop; the driver buffer is released at once). Each VM has its own stack:
  all of its state is a `NetState` the board supplies (static on the ESP)
  and attaches with `net_install`; `net_rx_offer` and `net_link_event`
  name the stack they feed. A frame arriving while
  the slot is full is dropped; TCP's one-segment window makes that rare.
  The stack allocates no buffers of its own.
- **TCP.** Windows of one segment each way; only in-order segments are
  accepted. A segment is ACKed only after its payload was delivered into
  the owner's mailbox. The window offered is one segment, 0 while the
  owner has no room for another: the ACK of a delivery that leaves none
  says 0, and a segment refused for want of room is answered with window
  0 (not acknowledged), so the peer holds its data and probes the closed
  window (persist) instead of retransmitting into a full mailbox.
  A `Chunk` (Seq counted per connection, `Dropped` always 0) leaves room
  for control events (two `Done`, two `Closed`), so a slow reader cannot
  be choked by them; one that still does not fit is held in the port
  (`Connected` and the `Closed` reason in `StreamOut.user`, `Done`s owed
  in the `StreamOut`) and retried every 50 ms, in order, and no data goes
  out while `Connected` is held. RTO 1 s, doubling to 8 s, 6
  retransmissions; a closed window gets 1-byte probes on the same timer,
  and data in flight answered with a zero window (a probe, or a segment
  the peer's window shrank under, 4.2.2.16) is not counted (persist, RFC
  1122 4.2.2.17: every 8 s for as long as the peer answers); a window
  that opens has it resent at once; TIME_WAIT 2 s. Keepalive (RFC 1122 4.2.3.6): a
  connection in ESTABLISHED, CLOSE_WAIT or FIN_WAIT_2 (never an orphan,
  which has its own limits) with nothing in flight that has heard nothing acceptable from the peer for
  120 s sends a probe (an ACK at `snd_nxt - 1`, which a live peer
  answers) every 10 s; after 3 unanswered probes it is reset and the
  owner (or the upper layer, which then posts its own terminal `Closed`
  or lets TCP post one) gets `Closed{Timeout}`, as when retransmissions
  run out (`GOGO_NET_KEEPALIVE_IDLE_MS`, `_INTVL_MS`, `_PROBES`; idle 0
  turns it off; with it on, an interval of 0 or 0 probes fails the
  build). The keepalive shares the connection's one timer: sending
  data hands it to retransmission, the last ACK hands it back. A closed
  window (the owner has no room) is ordinary flow control: the peer's
  probes are answered (window 0), and its refused data and its answers
  to the keepalive's probes restart the idle time, so a live peer
  keeps the connection however long the owner does not read, as with
  `--host-net`. Meanwhile the owner is checked for room (with the held
  events' retry: after 50 ms, backing off to 800 ms, and at every segment
  from the peer); once it has drained, a window update goes out at once.
  Data (or a FIN) refused although the owner had room (memory, an upper
  layer's full buffer) is not answered and is not progress: the first
  such refusal starts an idle period of its own in which nothing from the
  peer counts as an answer, so a refusal that room does not cure ends the
  connection 150 s after it, unless a delivery comes first. The `Out`s live in the port's
  `StreamOut` (`runtime/stream`): one in flight and one queued, a third
  answered with `Done{-1}` and the connection carries on; one `Done` per
  `Out` once the peer acknowledged all of it; the `Out`s still in flight
  when the connection ends get `Done{-1}` before its `Closed`. TCP keeps
  one deadline per connection and reports it to the scheduler through
  its event source rather than using VM timers.
- **Orphan close.** Closing the port after `Shutdown`, or the owner
  exiting, leaves an orphan connection that finishes the close (FIN
  exchange, retransmissions) on its own, for at most
  `GOGO_NET_ORPHAN_MS` (20 s); otherwise a close resets. Losing the
  address or the link (a `SetAddr` with a new address included) ends
  every connection with `NoRoute`; so does the exit of the `netif` owner.
- **Memory** (measured on the ESP32-S3): the stack's fixed state is
  3640 B (budget 4096 B, checked at compile time); a TCB is 56 B, a UDP
  control block 12 B, a `Port` 44 B (32-bit); the net code is about
  12.5 KB (`make netsize`). The Wi-Fi driver takes about 30 KB of heap and
  31.5 KB of static RAM; lwIP and esp_netif are not linked.
- **`gogo/dhcp`**: `dhcp.Start(dhcp.Config{TimeoutMs}) error` starts the DHCP
  client actor, which owns `netif` (renewal at T1, rebinding at T2, the
  address cleared at expiry). With the configuration keys `net.ip`,
  `net.mask`, `net.gw` and `net.dns` it sets a static address instead.
- **`gogo/dns`**: `dns.Lookup(name, timeoutMs) (int, error)` (`NotFound`,
  `NoRoute`, `Timeout`, `BadArg`), served by a
  resolver actor registered as `dns`: A records, 2 retries, a cache of 4
  entries by TTL, cleared when the network goes down or the DNS server
  changes.
- **`gogo/http`**: the client `http.Get`, `http.Post` and
  `http.Do(method, url, contentType, body, maxBody, timeoutMs)` take
  `http://` (HTTP/1.0) or `https://` (HTTP/1.1, through the `tls` port)
  URLs, both with `Connection: close`, and return `(Response, error)`
  (`BadURL`, `Timeout`, `IO`). Each request runs in a temporary
  actor; the caller waits as with `Call`. The response body is limited
  (`MaxBody`, 8 KB by default; `Do` up to `MaxBodyLimit`, 64 KB), cut
  there and marked `Truncated`, and charged to the caller, whose default
  limit on a board is 16 KB. `NewClient` / `ClientDo` / `ClientUpload` /
  `CloseClient` keep one connection alive; `Upload` streams a file as a
  POST body (§5.4.8). The server `http.Serve(port, handler func(Request)
  Response) actor.PID` starts a listener actor linked to the caller (if
  it cannot listen it exits with code 69, `ListenFailed`,
  `actor.Fail(errors.Busy)`) and hands each
  connection to a new handler actor: request head at most 2 KB, body at
  most 8 KB by `Content-Length` (no chunked bodies), 400 for a malformed
  request, 413 for a body too large, then a response with
  `Content-Length` and `Connection: close`, `Shutdown` and exit. Request
  actors are spawned with a limit of 2 x body limit + 6 KB (22 KB by
  default): the body exists in a buffer and in its frozen copy, and the
  GC copies the heap. When an allocation fails against the limit, the VM
  retries once after a tight GC (block = live data + the request, no
  growth slack).
- **`sys.Config`**: `sys.Config(key) (string, bool)` (builtin 48) reads
  the device configuration store; `wifi.` keys are invisible to programs.
  On Unix the store is `$GOGO_CONFIG` (default `~/.gogo/config`, lines
  `key=value`), edited with `gogo config set|get|list|rm` (§5.9).
- **Program arguments** (`sys.Args() []string`): the arguments after the
  program, as Go's `os.Args[1:]`: no element for the program's name, an
  empty non-nil slice when there are none, a new slice on every call. It
  costs the VM nothing: no builtin, no image minor, no host hook. The
  compiler lowers the call inline (`sysArgs` in `codegen_actor.go`) to a
  `sys.Config` lookup of the key `"\x00args"` (`compiler.ArgsKey`), whose
  value a host serves as every argument followed by a NUL byte (empty
  arguments survive; no arguments is an unset key), and a split loop at
  the NULs. Where the host's `config_get` does not know the key (the
  boards, an embedder that did not add it) the result is an empty slice;
  an image that uses `sys.Args` runs on any VM of format 15. `gogo-sim prog.ggb
  a b` serves the key from `argv` after the image
  (`platform_set_args`, `platform_unix.c`); `gogo run prog a b` passes
  everything after the program to it. The key is also visible to
  `sys.Config`, which is harmless (arguments are public to the program).
- **Wall clock and randomness** (`gogo/sys`, builtins 51-53; `gogo/sntp`):
  `sys.Time() int64` is Unix time in ms (UTC), 0 while unknown.
  `sys.SetTime(ms) bool` sets it, after which it advances with the
  monotonic clock; a time earlier than the build-time floor
  (`GOGO_BUILD_UNIX_MS`, set by the Makefile and the firmware's CMake) is
  refused with `false`, and `ms <= 0` forgets the time. `sys.Random()
  int` returns 30 random bits (`getentropy` on Unix, `esp_random` on the
  ESP). The C hooks are `platform_unix_time_ms`,
  `platform_set_unix_time_ms` and `platform_random`
  (`runtime/vm/platform.h`; `runtime/vm/walltime.c` has weak defaults: an
  offset from the monotonic clock, unknown at boot). There is no
  permission model: any code may set the time, and the floor is the only
  protection. `sntp.Sync(server, timeoutMs) error` does one SNTP exchange
  in a helper actor (up to 3 sends, 60 random bits as a nonce, source and
  fields checked, half the round trip added) and calls `sys.SetTime` on
  success. On Unix the wall clock starts from the host clock or from
  `$GOGO_UNIX_TIME_MS` (0: unknown); with `--sim-clock` it starts unknown.

### 5.4.2 Storage (`gogo/fs`, `gogo/kv`, `gogo/ringlog`)

One file API over `/flash` (on-chip flash, LittleFS) and `/sd` (SD card,
FatFs).

- **Implementation.** `runtime/vfs/` (plain C: path rules, the open-file
  table, the backend interface `VfsBackend`) plus backends: LittleFS
  (`runtime/vfs/lfs/`, over a board's `BlockDev`) and FatFs
  (`runtime/vfs/fat/`, over a `DiskHal`) on the ESP32-S3; a host directory on Unix (`gogo run --fs-root
  <dir>`; without it every path is `NotMounted`). `gogo/fs` is a system
  package: the compiler turns its calls into `B_FS` (builtin 49, first
  argument the operation number); `File.Close` is a port close.
  `fs.Info` and `fs.Space` are reserved types 23 and 24.
- **API.** `Open(path, mode) (File, Err)` (`Read`, `Write`, `Append`);
  `File.Read(max) (bytes.Bytes, Err)`, `Write(data any) Err`,
  `WriteAt`, `Sync`, `Size`, `Close`; `ReadFile(path, max)`,
  `WriteFile(path, data)` (writes `<name>.tmp`, then replaces, so after a
  power loss `/flash` holds the old or the new content); `Stat`,
  `ReadDir`, `Mkdir` (not recursive), `Remove` (a file or an empty
  directory), `Rename`, `Usage(prefix)`. Every call returns an `fs.Err`
  (`OK` = 0, `NotFound` ... `NotMounted`: the shared codes of
  `gogo/errors`, `GOGO_E_*` in C). Calls are
  synchronous and stop every actor while they run (a flash erase takes
  tens of ms, an SD access occasionally hundreds), except on a mount
  flagged `VM_MOUNT_ASYNC` with a board I/O helper (`VmBoard.io`,
  `runtime/vm/iohelper.h`): there `B_FS` parks the caller (as on a server
  domain, `GOGO_FS_ASYNC`) and the board executor (`runtime/vfs/exec_io.c`,
  one fixed 4.4 KB request block) runs the request on the helper; the
  owner-thread rules (Busy, TooMany, claims) are the server's. The
  Cardputer's `/sd` is such a mount in a firmware built with
  `CONFIG_GOGO_IO_HELPER`; `/flash` stays synchronous. Plan and rules:
  `docs/plans/2026-12-02-board-async-design.md`.
- **A File is a port.** Its PID is an ordinary port PID owned by the
  opener; it closes (and commits) when the owner exits, crashes or is
  killed, and `port.Handoff` passes it on. At most 4 files are open in
  the whole VM (`TooMany`, `GOGO_FS_MAX_OPEN`); each is charged to its
  owner. Operations by a non-owner give `Closed` and do not crash.
- **Path rules** (with the names libraries reserve, listed for users in
  book section 9.1). Absolute paths with `/flash` or `/sd` as the whole
  first segment; names of 1 to 32 bytes from `A-Z a-z 0-9 . _ -`; a whole
  path of at most 96 bytes. Segments ending in `.` (`.` and `..`
  included), empty segments and a trailing `/` are `BadPath`. Renaming a
  directory into its own subtree (`/flash/d` -> `/flash/d/x`) is
  `BadPath`; renaming a directory while any file is open on the same
  mount is `Busy`. Case folding happens only on `/sd` (FAT is
  case-insensitive), so a case-only rename works there; `/flash` is
  case-sensitive. Mkdir, Remove and Rename of a mount root, any operation
  on `/`, and renames across mounts are `BadPath`. Names created on a PC
  that break the rules are listed by `ReadDir` but give `BadPath` on open.
- **Busy rules.** One `Write` or `Append` open per path at a time;
  `Remove`, `Rename` (source or target) and `WriteFile`'s final replace
  of a path with an open file are `Busy`; on `/sd`, opening a file that
  is being read with `Write` (which truncates) is `Busy` too, `Append` is
  allowed. A reader may open a file that is being written; what it sees
  is not specified. An open file's slot keeps its path's length and
  32-bit hash, not the path; two paths are the same when both match.
- **`gogo/kv`**: one file per key under `/flash/kv/`. `Get(key)
  (bytes.Bytes, fs.Err)` (a missing key is `fs.NotFound`; read errors are
  returned as they are), `Put(key, v any) fs.Err` (`string` or `Bytes`,
  replaced atomically, at most 4096 B: a larger value is
  `fs.Err(errors.Overflow)`, another type `fs.Err(errors.BadArg)`), `Delete(key) fs.Err`, `Keys()
  ([]string, fs.Err)`.
- **`gogo/ringlog`**: `Append(dir, maxBytes, line)` and `Read(dir, max)`
  over two files `0.log` and `1.log` that rotate, so the total stays
  within `maxBytes` (plus one line); one writer per directory.
- **`gogo/journal`**: group commit for appends to one file, in the gogo
  subset over `gogo/fs` and `gogo/actor` (no VM support). A journal actor
  queues the records of any number of callers and builds batches; a
  linked file actor owns the file (`fs.Append`) and does one `Write` and
  one `Sync` per batch. `Append` answers when its batch is durable, `Post`
  when queued; a failed batch fails every `Append` in it and leaves the
  journal failed (sticky: a later `Sync` cannot be trusted). Each call
  waits through a helper actor that monitors the journal (the caller only
  `Call`s the helper), so a dead journal answers `errors.Closed`, never a
  hang. `MaxPending` and `MaxBytes` bound what waits (`errors.Busy`
  beyond). Batches go to the file actor as strings, not off-heap `Bytes`,
  since a receiver that mostly waits in `Receive` keeps an off-heap
  `Bytes` charged until its next collection. Optional framing: a 4-byte
  little-endian length and the CRC-32 (IEEE, table-driven in 16-bit
  halves so no value boxes) of length and record; `Scan`/`ReadAll` stop at
  the first torn or corrupt frame and a framed `Open` cuts it by copying
  the good prefix to `<path>.tmp` and renaming. Book section 9.7.
- **Configuration.** `fs.flash.size` (`gogo config set fs.flash.size 3M`;
  bytes with an optional K or M suffix, rounded to 4 KB, at least 64 KB;
  unset = the whole partition): a size larger than the current file
  system grows it in place at boot; a smaller one is not applied (a
  message says so); `gogo device format-flash` reformats once at the set
  size (an RTC-memory flag set before a software restart; NVS is not
  written), as the deprecated key `fs.flash.format=yes` still does (and
  deletes the key). A first mount that fails formats. The partition
  `gogofs` is at `0x310000`, size `0x4F0000`.
- **`/sd` file systems**: FAT12/16/32 and **exFAT** (ESP-IDF's `fatfs`
  component is overridden with `FF_FS_EXFAT 1`, in the Cardputer build
  only). Long names are limited to 64 characters (`FF_MAX_LFN`). The card
  is mounted on first access and remounted after an I/O error; there is
  no card-detect pin.
- **Boards.** The StickS3 has `/flash` only; the Cardputer ADV has
  `/flash` and `/sd` (SPI at 20 MHz, falling back to 400 kHz). The build
  picks the board with `GOGO_BOARD=sticks3|cardputer`. The fixed state
  (the vfs table plus LittleFS and FatFs static state) is outside the VM
  core: 1112 B on the StickS3, 2424 B on the Cardputer (budget 3072 B,
  asserted at compile time); details in
  [platform/esp32s3/README.md](../platform/esp32s3/README.md).

### 5.4.3 Input (the `kbd` and `power` ports)

- **API.** `gogo/kbd`: `port.Open("kbd", kbd.Config{RepeatDelayMs,
  RepeatMs})`, events `kbd.Key{Code, Char, Mods, Down}` (`Code` is the USB
  HID usage, Fn is 0xF0; presses and repeats have `Down` true, releases
  false). `gogo/power`: `power.Config{PeriodMs}`, events
  `power.Battery{MilliVolts, Pct, Charging, External}`, command
  `power.Read{}`; `Charging` and `External` are 0 or 1, -1 when unknown.
  `MilliVolts` is the average of the last 4 good samples; `Pct` is
  linear from 3300 to 4100 mV. There is no power-button event.
- **Platform hooks.** `runtime/input/` is chip-independent C (key codes
  to characters, modifiers, auto-repeat, battery sampling and backoff).
  The platform describes each device with a table
  (`runtime/input/input.h`, §5.11.1): `KbdHal` (the key table,
  `open/close/pending/read`, optional `live`) and `PowerHal` (`read`,
  and the optional `pending`, `enable`, `live` and `event_driven`), and
  lists `INPUT_KBD_DRIVER(&hal)` and `INPUT_POWER_DRIVER(&hal)` among its
  ports. `KbdHal.pending` only reads; the ISR only sets a flag and calls
  `platform_notify()`; every I2C and ADC access happens on the scheduler
  thread (or before the VM starts).
- **Event source.** `input_install()` registers a `PortSource`; each
  round the scheduler calls `pending` then `drain`. Keys go straight to
  the port's owner, not through the event ring. Power is polled every
  `PeriodMs` on the ESP; on Unix it is event-driven (only `battery`
  script lines and `Read` produce events).
- **Unix.** `kbd` and `power` are simulated from the stdin script or the
  terminal (`platform/unix/input_unix.c`).
- **Cardputer ADV.** TCA8418 keyboard on the shared I2C bus (G8/G9,
  address 0x34, 400 kHz, INT on G11); battery through ADC1 on G10 (12 dB,
  curve-fitting calibration, x2); charging and external power cannot be
  read (-1). G8-G11 are not available to the `gpio` port.
- **StickS3.** No keyboard (`kbd` fails to open). The battery comes from
  the M5PM1 (VBAT at 0x22/0x23, external power at 0x04 bit 0, charging =
  PM1 GPIO0 low), on the shared I2C bus G47/G48 that also powers the LCD.

### 5.4.4 Hot loading (`gogo/code`)

A running program can load another image (a `bytes.Bytes` obtained from
the network, a file or a message) as a **module** and start its entry
functions in new actors by name. Code is never replaced in place: an
upgrade is a supervisor restarting a child with the new module. Book
chapter 14 explains it from the user's side.

**API** (system package `gogo/code`, compiled to builtin 50 `B_CODE`; the C
side is `runtime/vm/module.c`):

```go
type Module struct{ H int; missing string }   // reserved type 30; a plain value, may be sent
type Err int  // OK BadImage Unsupported NoMemory NotFound BadArg TooMany BadVersion (gogo/errors codes)
func Load(b bytes.Bytes) (Module, Err)
func Spawn(m Module, entry string, arg any) (actor.PID, Err)       // also SpawnLink, SpawnOpt
func Hold(m Module) Err
func Release(m Module)
func Missing(m Module) string    // after Load returned Unsupported: the first requirement the firmware lacks
func MemUsed() int               // code bytes of loaded modules (counted in code.mem)
```

An entry is an exported function of the module's `package main` with
signature `func()` or `func(arg any)`, or `func main()` (exported as
`main`); it is looked up by name, case-sensitively. `arg` is copied into
the new actor by the message rules.

**Lifetime.** Every image has the same format; the boot image is module 0
(same load and start path; held by the VM, never unloaded, not counted in
`code.mem`). A module stays loaded while an actor of its own is alive or
an actor holds it: `Load` makes the caller a holder, other actors call
`Hold`, and a hold ends with `Release` or the holder's exit (at most 4
holders per module). When neither remains, the module is unloaded: its
code memory is freed and the slot's generation increases, so a `Spawn`
through an old handle returns `NotFound`, and a constant, closure or
struct value still pointing into it ends the actor that uses it with
`badcode`. The module table has `GOGO_MAX_MODULES` (8) entries; when it
is full, `Load` returns `TooMany`.
`supervisor.SuperviseModule(m, entry, arg, spec)` holds the module and
restarts the child with `SpawnLink` after a crash; sending it
`supervisor.Upgrade{Module: m2}` (with `actor.Call`; the reply is
`int(code.Err)`) holds the new module, stops the old child, restarts it
from the new module and releases the old one.

**Encoding.** The module is written into the values themselves: constant
refs, closures and a module's own struct type ids carry a 3-bit slot and
an 8-bit generation. Images hold them untagged; the VM adds the tag at
run time (`LOADK` and the like) and checks the module table on every
access, so a stale value is `badcode`. The bit layout, the alias bound and
the cost are in §5.5.3. Images carry a requirement list and an export
table after the constant map (§5.6).

**Cross-module rules** (symmetric: the main program is not special).
When sender and receiver belong to different modules, constant strings,
bytes and boxed `int64`s in the message are copied to the heap; only
basic values, `Bytes`, PIDs, Refs, `Module` values and reserved types
(the reserved structs of the `gogo` system packages) may cross. A message that
contains a module's own struct type or a closure makes the **sender**
exit with `BadMsg`, for its supervisor to handle; `code.Spawn`'s `arg`
follows the same rule but returns `BadArg`. The check runs when the
message is built (`Send`, `Call`, `Reply`, `SendAfter`, a `Spawn`'s
captures); messages within one module are not affected. A target in an
unloaded module, or a message with a stale value, is `badcode`
(`term_live`). In exit notifications across modules `Reason.Func` is
empty. Only the actor that registered a name may unregister it.

**Requirements.** An image lists, by name, what it needs from the board:
port drivers (`kbd`, `tcp`, `tls`, a host port's name) and mount prefixes
(`/sd`). The compiler infers them (`Requires` in `compiler/modinfo.go`):
the driver of every constant `port.Open`, and `/sd` for constant `/sd`
paths given to `gogo/fs`. An import alone requires nothing; a driver name
known only at run time requires nothing and gives a build warning. The
loader checks each name against the VM's driver list (`port_find_driver`,
which includes registered host ports) and its board's mount list
(`VmBoard.mounts`). The first missing name refuses the image: `Load`
returns `Unsupported` and `code.Missing` names it; the boot image is
checked by the same rule (`gogo: image requires kbd, which this VM
lacks`). A board's capabilities are exactly its port and mount lists,
built with what its build has (§5.4.5); there is no separate bit table.

**The `//gogo:ondemand` directive.** A comment line `//gogo:ondemand`
in a file (meant for libraries) makes the compiler emit that file's
top-level functions only when the rest of the program refers to them,
directly or through another such function (`onDemandUsed` in
`compiler/codegen.go`); the file may declare no methods. It is per-file
inclusion, not dead-code elimination: every other function of a
compiled package is still in the image. `lib/strconv/unsigned.gg` uses it,
and so does every library function that calls `actor.Call` or
`actor.Register` (all of `gogo/node`, `gogo/dns`, `gogo/dhcp`,
`gogo/sntp`; `http/client.gg`, `supervisor/module.gg`,
`sound/record.gg`, `tui/open.gg`), so that a program needs format 15.7
only if it can reach one.

**The `//gogo:optional` directive.** A package (a library or `package
main`) can declare drivers it uses only softly: opened only when a call needs them at run
time, and their absence (`port.Open` returning an error) reported as
that call's failure. The directive is a comment line in any file of the
package, `//gogo:optional name...` (by convention at the end of the
package doc comment, after an empty `//` line, as gofmt places
directives).
- It applies only to the declaring package's **own** constant
  `port.Open` calls: those drivers add nothing to the image's
  requirements.
  Importers and the other packages still count their own calls (a
  program that calls `port.Open("tls", ...)` itself requires tls unless
  main names `tls` in its own directive).
- Any driver name is accepted, a board's or a host port's. An empty
  list or a misspelt `//gogo:` directive is a compile error.
- A non-constant driver name is a loophole: the compiler cannot see it,
  so it requires nothing and escapes the load-time check; the build warns
  at each such call (`file:line: port.Open with a non-constant driver
  name: ...`), pointing to `//gogo:optional` as the intended way.
- `gogo/http` declares `//gogo:optional tls` (an image that uses http
  does not require tls; on a firmware without tls, https requests fail);
  `gogo/sound` declares `//gogo:optional mic speaker` (without a microphone
  `Record` returns false, without a speaker `Play` does). No library path
  appears in the compiler.
- `gogo firmware` picks features from the requirements, so it never turns soft
  drivers on by itself; `tls` and audio are on by default, and building
  without them makes those calls fail at run time.

**Code memory and `code.mem`.** The code bytes of all loaded modules
(the boot image aside) are limited by the configuration key `code.mem`
(`K`/`M` suffix; 64 KB by default); past it `Load` returns `NoMemory`.
This memory counts against no actor's limit. Where the code goes:
`module_load` first asks `platform_code_alloc` (`runtime/vm/platform.h`;
the weak default returns `NULL`); if it succeeds, the image is copied
there (on the StickS3, always PSRAM). If it returns `NULL`, a whole,
off-heap, 4-byte-aligned `Bytes` runs in place (the module holds it), and
any other `Bytes` (on the heap, a slice, unaligned) is copied into VM
memory. The count is always the image size. The StickS3 has 8 MB of
octal PSRAM; `platform_esp.c` allocates code with
`heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_32BIT)`. PSRAM is used
only through caps allocation (`CONFIG_SPIRAM_USE_CAPS_ALLOC`, not the
global malloc), so the VM arena, Wi-Fi and the LCD buffers stay in
internal RAM. The Cardputer ADV has no PSRAM and returns `NULL`.

Not provided: permissions (modules have the main program's rights),
signatures (planned: see `docs/known-issues.md`), modules stored in
flash, `sys.Has`, in-place code replacement, cross-module function calls
and shared types. Since a module has every right the main program has,
load only images from a trusted source over an authenticated channel.
`examples/hotload` is the host golden example; `examples/hotload_net`
fetches modules over HTTPS (and refuses plain HTTP) and upgrades on a
board.

### 5.4.5 Optional firmware features

Not every program needs everything in the firmware: an offline display
program needs neither Wi-Fi nor the network stack, a board without an SD
slot needs no FatFs, and an English-only interface needs no 160 KB CJK
font.

- **Developer switches** (not `gogo firmware` features; `gogo firmware`
  always writes them off): `GOGO_IO_HELPER` (default off until it has run
  on the boards): the I/O helper task (`iohelper_esp.c`, core 0, 8 KB
  stack, started by the first `tls` or `ble` open or `/sd` call) that
  runs `/sd` calls, the TLS ClientKeyExchange step and the BLE radio's
  start and stop; `gogo device stats` adds `io_jobs`, `io_max_us`,
  `io_stack_free`. `GOGO_FLASH_ASYNC` (needs it): `/flash` on the helper
  too, for the flash auto-suspend experiment only.
- **Build switches** (Kconfig, `platform/esp32s3/main/Kconfig.projbuild`,
  all on by default): `GOGO_NET` (Wi-Fi and the network stack), `GOGO_TLS`
  (depends on `GOGO_NET`), `GOGO_SD` (the Cardputer's `/sd`),
  `GOGO_FS_EXFAT` (depends on `GOGO_SD`), `GOGO_FONT_CJK` (off: a 1.5 KB
  ASCII font is built in and CJK characters are drawn as boxes),
  `GOGO_KBD`, `GOGO_BATTERY`, `GOGO_IMU`, `GOGO_IR`, `GOGO_AUDIO`,
  `GOGO_SCREEN` and `GOGO_FLOAT` (floating point: the VM's float code and
  `runtime/floatlib`; off, the VM lacks the requirement `float` and
  refuses an image that uses floats); `GOGO_BLE` (the `ble` port,
  5.4.10) depends on NimBLE, which the fragment `sdkconfig.ble` turns on
  (the default build lists it), and `GOGO_BLE_PROV` (Wi-Fi provisioning
  over BLE, 5.4.11) on `GOGO_BLE` and `GOGO_NET`. A
  switched-off feature behaves as if the board lacked the hardware: its
  `port.Open` returns `errors.NotFound`, and `gogo device scan` and the like
  answer "no network in this firmware".
- **What a build provides.** `platform_esp.c` lists in `esp_ports` only
  the drivers the build has (`#if HAS_KBD && CONFIG_GOGO_KBD`, ...) and
  in `esp_mounts` `/flash` and, with `HAS_SD && CONFIG_GOGO_SD`, `/sd`.
  An image or module that requires anything else is refused at boot
  (`gogo: image requires ..., which this VM lacks`) or by `code.Load`
  (`Unsupported`).
- **`gogo firmware -board sticks3|cardputer [-o dir] [-build] [-with
  list] [-without list] files...`** reads the requirement names of images
  and modules, maps them to features (`net` builds `netif`, `udp`, `tcp`
  and `tcp_listen`; `sd` builds `/sd`; `irtx` builds `ir_tx`; and so on;
  `gpio` and `/flash` are always there; any other name is an error),
  writes an `sdkconfig.gogo` overlay and prints (with
  `-build`, runs) the `idf.py` command. A needed feature cannot be
  removed, and a feature the board lacks is an error. It manages its own
  build directory and deletes an existing `sdkconfig` that disagrees with
  the new switches.
- **Sizes** (`gogo.bin`, ESP-IDF 6.1.1, before audio and TLS were
  added): turning off `GOGO_NET` takes the StickS3 from 883728 to 460352 B
  and its static DIRAM down by about 33 KB; `GOGO_FONT_CJK` off saves
  about 161 KB; `GOGO_SD` off saves 42.6 KB on the Cardputer; with every
  optional feature off the StickS3 is 298704 B and the Cardputer 276160 B
  (about -66 % and -70 %). Current figures per feature are in
  [platform/esp32s3/README.md](../platform/esp32s3/README.md).

### 5.4.6 IMU, infrared and streams

- **The stream protocol** (`runtime/stream/`, plain C), spoken by every
  port that moves bytes: tcp, tls, imu, ir, mic, speaker and (with its
  own owed rule) screen. Every event carries `From`, the port's PID, so
  one actor can own several such ports. Input streams deliver
  `port.Chunk{From, Seq, TimeMs, Dropped, Data}` (`Seq` counts dropped
  chunks too; a chunk that does not fit the mailbox is dropped and
  counted, never killing the receiver; tcp and tls build theirs with
  `stream_chunk_new` and refuse the segment instead, so they never drop).
  Output streams take `port.Out{Data}` commands; every accepted `Out` is
  answered with a `port.Done{From, Seq}` (sent ones numbered from 1;
  refused or failed ones -1; a refusal `Done{-1}` may be dropped when the
  receiver reads nothing and already owes `STREAM_OWED_MAX`, 8, as many as the screen port). At most
  2 `Out`s per port are in flight, an `Out` whose `Done` is owed
  included; a third gets `Done{-1}` at once. A `Done` that does not fit
  the mailbox is owed and delivered later, in order: the one owed rule of
  every acknowledging port. The Dones of accepted Outs come in the Outs'
  order; a refusal is answered at once and may come before the Dones of
  Outs still in flight. While the driver holds events of its own
  (`StreamOut.user`: tcp's held `Connected` or `Closed`) every `Done` is
  owed, so none overtakes them. A port that ends by itself sends
  `port.Closed{From, Reason}` (tcp and tls, with the `net` reasons, and
  a host port the embedder ends with `gogo_port_close`, with the reason
  it gives; a failing microphone is meant to, later).
  Reserved types 31-34.
- **`imu` port** (`gogo/imu`): `imu.Config{RateHz, Gestures, BatchMs}`.
  `RateHz` is 0, 25, 50, 100 or 200; a sample is 12 bytes `gx gy gz ax ay
  az` (int16 LE, +-2000 dps and +-8 g, the chip's own axes), collected
  into one `Chunk` per `BatchMs` (default 200, clamped to 50..1000); the
  batch buffer comes from the VM allocator and is charged to the owner (at
  most 2400 B). Gestures arrive as `imu.Gesture{Kind, Value}`; the bits
  are `Tap DoubleTap TripleTap Orientation Flat AnyMotion NoMotion Step`.
  For `Orientation` the low two bits of `Value` are portrait / landscape
  left / portrait upside down / landscape right, +4 for face down; for
  `Step`, `Value` is the step count. The port polls every `min(BatchMs,
  50)` ms.
- **`ir_tx` and `ir_rx` ports** (`gogo/ir`, `gogo/irproto`): timings are
  uint16 LE microseconds, alternating mark and space, starting with a
  mark, each 1..32767, at most 256 values per frame, the same format both
  ways (a received frame can be replayed as is). `ir.TX{CarrierHz,
  DutyPct}` takes `Out`s; `ir.RX{GapUs}` delivers one `Chunk` per frame,
  and a frame that is too long is cut and counted in `Dropped`.
  `gogo/irproto` encodes and decodes NEC.
- **Platform hooks.** `ImuHal` (`open/close/read_fifo/read_gestures`),
  `IrTxHal` (`start/busy` and the optional `open/close`, called when a
  transmit port opens or closes; the ESP uses them to reference-count the
  StickS3's EXT_5V; NULL on Unix) and `IrRxHal` (`open/read/close`).
  Signatures and contracts are in `runtime/input/input.h`.
  Unix simulates them from the stdin script (`imu sample`, `imu
  gesture`, `ir rx`); `ir_tx` prints to stderr.
- **ESP32-S3.** Both boards have a BMI270 on the shared I2C bus (probed at
  0x69, then 0x68; polled only). The first open uploads Bosch's legacy
  configuration (8192 B, BSD-3, license header kept,
  `bmi270_legacy_config.c`), the only one with tap and orientation. IR
  uses the RMT (1 MHz): TX on G46 (StickS3) and G44 (Cardputer); RX only
  on the StickS3 (G42, 3 frame slots, receive re-armed in the completion
  callback). On the StickS3, the PM1's EXT_5V is on while any IR port is
  open (reference-counted, off after the last close; the Grove/Hat 5 V
  pins are outputs then and must not be fed), and the speaker amplifier
  (PM1 GPIO3) is off while `ir_rx` is open.
- **Background recording** (`gogo/imulog`, written in the subset on
  `gogo/fs`): `imulog.Start(cfg, dir, maxBytes)` opens the imu port and
  hands it to a logging actor that appends every `Chunk` and gesture as a
  binary record (a 15-byte header `kind, a, timeMs, b, len` plus the
  payload) to `dir/0.imu` and `dir/1.imu`, rotating like `ringlog`, so
  the total stays within `maxBytes` plus one record; `imulog.Read(dir,
  max)` returns the newest `max` records.
- **Switches.** Kconfig `GOGO_IMU` and `GOGO_IR` (on by default) build
  the `imu`, `ir_tx` and `ir_rx` drivers. With `GOGO_IR` off
  the RMT driver is not linked. The IMU costs about 10.5 KB of flash
  (8 KB of it the configuration) and IR about 25.8 KB (mostly IDF's RMT
  driver).

### 5.4.7 Audio (the `mic` and `speaker` ports)

- **Ports** (`gogo/audio`, reserved types 39-40). PCM is always 16-bit
  little-endian mono; `RateHz` is 8000 or 16000. `mic`: `audio.Mic{RateHz,
  FrameMs, GainDb}`; `FrameMs` 0 means 100, otherwise it is clamped to
  20..500. Each full frame (`RateHz * FrameMs / 1000 * 2` bytes) is sent as
  a `port.Chunk` whose `TimeMs` is the frame's nominal start (the open
  time plus `FrameMs` per earlier frame, dropped ones included).
  `Dropped` counts whole frames: chunks that did not fit the mailbox, and
  bytes lost to a hardware overflow (rounded up to frames). On an
  overflow the partial frame before it and the data after it up to the
  next frame boundary are discarded, so every `Chunk` is contiguous and
  its `TimeMs` exact. `speaker`: `audio.Speaker{RateHz, VolumePct}`; the commands
  are `port.Out`s holding PCM, and each `Done` comes when its `Out` has
  really been played (not merely written to a hardware buffer). With two
  `Out`s in flight the second follows the first without a gap. Closing
  (or the owner's exit) cuts playback at once, without `Done`.
- **Half-duplex.** One `mic` or one `speaker` at a time; a second open is
  refused before any hook is called, and the open one is unaffected. Both
  boards have one ES8311 codec on one I2S bus.
- **GainDb and VolumePct** are relative to the platform, not codec values.
  `GainDb` (clamped to 0..24, rounded down to 6 dB steps) is added to
  the platform's "normal" microphone level, at which speech at arm's
  length is well above the noise floor without clipping. `VolumePct` 0 is
  mute; 1..100 runs from 40 dB below the platform's maximum level to the
  maximum. A different codec later needs no program change.
- **Memory.** The frame buffer is allocated from the VM allocator at open
  and charged to the owner (`Port.charge_words`; F = frame bytes / 4
  words); each `Chunk` waiting in the mailbox costs F + 11 words more.
  Open also checks that the owner has room for one `Chunk` beside the
  buffer (`Port.room_64w`, in `Port`'s padding, so `Port` stays 64 bytes)
  and fails with `errors.NoMemory` otherwise, rather than staying silent forever. To
  survive a stall of S ms (writing to SD), the owner needs heap + F +
  (ceil(S / FrameMs) + 1) x (F + 11) words: at 16 kHz and 100 ms, a 300 ms
  stall needs heap + 4044 words, more than the default 4096-word limit on
  a board, so `gogo/sound`'s recorder starts with `actor.Options{MaxMemory}`
  and opens `mic` itself.
- **Platform hooks.** `MicHal` (`open/read/close`) and `SpkHal`
  (`open/write/queued/close`) (contracts in `runtime/input/input.h`;
  `close` and `queued` optional; a board without the device lists no
  driver for it), all called on the scheduler thread. `MicHal.read` may
  return a single DMA buffer, fewer bytes than asked, and reports bytes
  lost to a full buffer in `*lost`; `SpkHal.write` does not block, and
  `queued` returns the bytes written
  but not yet played, from which the common code knows when an `Out` has
  finished. The common driver is `runtime/input/audio.c`, and all data
  goes through `runtime/stream/`. Unix simulates the ports from the stdin
  script (`mic tone <hz> <ms>`, `mic silence <ms>`) and prints speaker
  writes to stderr; `--fs-quota` (test only) simulates a full disk (a byte quota per medium).
- **ESP32-S3** (`audio_esp.c`, Kconfig `GOGO_AUDIO`, on by default):
  ES8311 on the shared I2C bus (0x18); I2S_NUM_0 as master, Philips,
  simplex, created at open and deleted at close; the codec is clocked by
  BCLK. `mic` uses 11 DMA buffers of 30 ms (960 B at 16 kHz, internal RAM,
  allocated at open), which survives a 300 ms stall; the first 2 buffers
  are discarded. `speaker` uses 4 DMA buffers of 10 ms plus an 8 KB ring, for
  at most 40 ms of latency. `GOGO_AUDIO` selects
  `CONFIG_I2S_ISR_IRAM_SAFE` (callbacks in IRAM); otherwise during a
  `/flash` write the GDMA reports only the last finished buffer and data
  is lost or replayed. The StickS3's amplifier (AW8737, PM1 GPIO3) is
  turned on last at open and muted then turned off first at close; `speaker`
  cannot open while `ir_rx` is open. The StickS3's maximum level is
  capped at DAC -4 dB (`AUDIO_SPK_MAX_DB`), the Cardputer ADV's is 0 dB.
  The codec's analog reference stays on after the first open, so only
  the first `mic` open after power-up has about 1 s of zeros. With
  `GOGO_AUDIO` off, IDF's I2S driver is not linked and the board lists
  no `mic` or `speaker` driver.
- **`fs.File.WriteAt`** (`B_FS` operation 13) overwrites bytes of a file
  opened with `Write`, without extending it or moving the append
  position; the host (`pwrite`), FatFs, LittleFS and memfs backends behave
  the same. It needs no new space, so a WAV header can be fixed on a full
  SD card; on `/flash` (copy-on-write) it needs one free block.
- **`gogo/wav`** (subset library): `Create(path, rate, planned)` writes a
  standard 44-byte header for the planned length, `Write` appends PCM,
  and `Close` fixes the header in place with `WriteAt` when the real
  length differs; `Info` parses a header.
- **`gogo/sound`** (subset library): `sound.Record(dir, cfg, maxSec)`
  starts a recorder actor (it opens `mic` itself; `Record` waits for its
  answer with `actor.Call`, so the open's charge falls on the recorder's
  `MaxMemory`) that writes each `Chunk` to `dir/NNNN.wav`, starts a new
  file every `maxSec` seconds (default 600, at most 3600) and sends a
  `sound.Recorded` per file; `sound.Stop{}` ends it, followed by exactly
  one last `Recorded`. On a write error or a full disk it closes the file
  properly, reports the error in `Err` and ends, deleting nothing.
  `sound.Play(path)` opens `speaker`, keeps two 4096-byte `Out`s in flight
  and answers with a `sound.Played` at the end. Both actors close their
  port before their last message, so the caller can open the other
  direction at once. `gogo/sound` declares `//gogo:optional mic speaker`.

### 5.4.8 TLS (the `tls` port) and HTTPS

The contract is at the top of `runtime/net/tls/tls.h`; book chapter 17
explains it from the user's side.

- **The key exchange on the I/O helper.** With a board helper
  (`VmBoard.io`) the step that starts in ClientKeyExchange (the unsliced
  ECDHE) runs there, behind a bio that neither sends nor reads; the VM
  keeps receiving into the connection's buffer and takes the step back
  on its next drain. A connection that ends meanwhile stays the stack's
  one connection (a zombie) until the step returns. Not when output is
  still pending (a server that asked for a client certificate): then the
  step runs on the VM.
- **Port.** `tls`, configured with `net.DialTLS{IP, Port, TimeoutMs,
  Host}` (reserved type 41). Its messages are exactly those of `tcp`
  (`Connected`, `Shutdown` and the stream protocol's `Out`, `Done`,
  `Chunk`, `Closed`), with TLS plaintext as the bytes. It is a mode of the `tcp` driver (a
  `TcpUpper`), not a second stack: TCP's events, retries, write rules and
  deadlines all apply, and the owner sees `tcp`'s semantics. TLS 1.2
  client only (mbedTLS 4.x's TLS 1.3 key exchange cannot be sliced), with
  ECDHE and AEAD suites.
- **Sliced handshake.** Each drain of the network stack runs one
  `mbedtls_ssl_handshake_step`. The ECDSA verifications
  (ServerKeyExchange and the certificate chain) are split with PSA's
  interruptible operations (`GOGO_TLS_MAX_OPS` per slice), and a slice
  that gives up continues at the next drain. While work remains, the
  port source's `pending()` stays true, and `vm_step` checks it before
  reporting idle, so the next slice runs at once. **Not sliced:** the ECDHE key
  generation plus agreement (one step) and each RSA signature check.
- **Verification is always on.** The platform provides the trust anchors
  (`platform_tls_verify_setup`); validity dates are checked against the
  wall clock (`gogo/sys`, set by `gogo/sntp`, with the build time as a
  floor) and the name against `Host` (also sent as SNI). Without a clock
  the result is `Closed{NoTime}`, a bad certificate is `Closed{BadCert}`,
  any other TLS failure `Closed{TLS}`. There is no "don't verify" mode.
- **Memory.** Each connection charges its owner about 23 KB (16 KB in and
  4 KB out of record buffers plus the connection state); the measured
  peak is about 34-35 KB, the difference being handshake temporaries,
  freed when the handshake ends and not charged. One TLS connection
  exists at a time per VM (`GOGO_TLS_MAX` 1; the connection lives in the
  VM's net stack state).
- **One `TlsHw` per process.** mbedTLS's allocator, time and RNG hooks
  are process-global and take no context, so they are bound to the first
  board TLS table (`TlsHw`) that sets mbedTLS up. Every VM in one process
  must use that same table: a VM whose board brings another one has its
  `tls` opens refused (an error, logged once). This is the runtime's
  one piece of process-global state. VMs on different threads may still
  run TLS at the same time: on the host the time hook reads a
  thread-local pointer to the VM being driven, so each VM checks
  certificates against its own wall clock, and the host's mbedTLS is
  built thread-safe.
- **`gogo/http`.** `https://` uses the `tls` port. One-shot `Get`, `Post`
  and `Do` send HTTP/1.1 with `Connection: close` over https (HTTP/1.0
  over http), because some servers (Cloudflare among them) answer an
  HTTP/1.0 request with a body delimited only by the connection close,
  which is refused over TLS (a close can be forged at a record boundary).
  `NewClient` / `ClientDo` keep the connection and handshake once;
  `Upload` / `ClientUpload` stream a file. Actors that open a tls
  connection are spawned with `http.TLSMemory` (26 KB) more memory.
- **ESP32-S3** (Kconfig `GOGO_TLS`, on by default, depends on
  `GOGO_NET`). The firmware uses ESP-IDF's own mbedTLS component (4.1.1,
  the same source as the host build) rather than a second copy: hardware
  AES, SHA and MPI and the certificate bundle come with it, and Wi-Fi's
  WPA links it anyway. The configuration is in `sdkconfig.defaults`
  (restartable ECC, TLS 1.2 client only, record buffers 16384 / 4096
  without IDF's dynamic buffers, which would move the output buffer the
  port sends from, X25519, `HAVE_TIME_DATE` so that validity is checked
  at all, mbedTLS built with -O2). A build without TLS adds
  `sdkconfig.tls-off`, which restores IDF's defaults for the settings that
  also affect Wi-Fi's WPA crypto (-O2, the allocator, restartable ECC,
  time); `gogo firmware` adds it by itself. `tls.c` is built with
  `GOGO_TLS_MBEDTLS_HOOKS=0` and installs no hooks into the shared mbedTLS;
  the platform sets it up:
  - **Memory:** `CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC`; `platform_esp_init`
    first installs the `platform_tls_alloc` allocator, which prefers PSRAM
    on the StickS3 (a handshake leaves internal RAM untouched; about
    35 KB of PSRAM at the peak) and uses internal RAM on the Cardputer.
    `gogo device stats` shows `mbedtls_mem`, `mbedtls_mem_peak`,
    `psram_*` and `tls_*`.
  - **Time:** the wall clock is the system clock (`settimeofday` /
    `gettimeofday`), which mbedTLS reads with `time()`, consistent with
    `gogo/sys`; `platform_unix_time_ms` returns 0 until it is set.
  - **Randomness:** IDF's mbedTLS draws keys from `esp_fill_random` (a
    CSPRNG while Wi-Fi is on); `platform_tls_random` uses the same source
    and only guards open.
  - **Trust anchors:** IDF's certificate bundle in flash. The chain is
    checked link by link (restartably) up to the last certificate the
    peer sent; if that one is itself a bundle root (same subject and key;
    the shared rule in `runtime/net/tls/anchor.c`, host-tested through
    `$GOGO_TLS_BUNDLE_FILE`), it is trusted (a root cross-signed by an
    older root, as for example.com), otherwise its signature is checked
    with its issuer's key from the bundle (one step). IDF's
    "cross-signed" mode is off: it verifies through a CA callback, with
    which mbedTLS checks the whole chain in one unsliced call.
  - **lwIP:** x509 calls `inet_pton` to match IP-address names, which IDF
    maps to lwIP and would link all of lwIP (whose `tcp_*` names clash
    with gogo's stack); the platform defines `lwip_inet_pton` (dotted
    IPv4 only).
- **Size.** TLS on adds about 140 KB to `gogo.bin` (the bundle 66 KB,
  mbedTLS -O2 about 28 KB); see "TLS" in
  [platform/esp32s3/README.md](../platform/esp32s3/README.md). With it
  off, neither `tls.c` nor mbedTLS's TLS layer is linked.
- **Measured** on the StickS3 against example.com
  (`examples/httpsdemo`): a handshake takes about 2.5 s, nearly all of it
  software ECC (the chain about 1.75 s, ServerKeyExchange about 0.35 s);
  sliced steps take 11-26 ms, a few that cannot be split further about
  50 ms; the unsliced ECDHE step (X25519) takes 204 ms (about 300 ms with
  P-256). A keep-alive `http.Client` handshakes once and later requests
  take about 0.3 s.

### 5.4.9 The text screen (the `screen` port, `gogo/tui`)

Book chapter 19 is the user's side; `runtime/screen/screen.h` and
`screen_port.h` hold the contracts.

- **Model.** A grid of cells, like ncurses, not pixels: each cell a BMP
  code point, a 16-colour foreground and background and the attributes
  bold, underline and reverse, in one `uint32_t` (1760 bytes for the
  boards' 40 x 11 of 6 x 12 pixel cells). A wide character takes two cells
  (the console's width rule; box drawing and block elements are narrow);
  overwriting either half blanks the other.
- **Port.** `screen`, configured with `screen.Config{Cols, Rows}`
  (reserved type 44, format 15.1; 0 = the whole display). One per Vm, refused when the
  board's hook says the display is busy. The grid is allocated at open and
  charged to the owner. The owner first gets a `port.Chunk` (cols, rows,
  colours, attributes). Every `port.Out` is a frame of byte-coded
  operations (clear, move, text, colour, attributes, fill, clip, scroll,
  cursor; `lib/screen/screen.gg`): checked whole, then applied at once, the
  data read in place on the sender's heap (no copy, no held Bytes), and
  answered with `port.Done` (-1: malformed, nothing applied). A Done that
  does not fit the mailbox is owed and retried every 10 ms by the port's
  event source (GOGO_MAX_SOURCES is 4, 5 with BLE: the boards also use
  net, input, the gpio driver's debounce and an open ble port),
  after collecting a waiting owner's heap slack as stream/ does; with 8
  owed, further Outs get Done{-1}, counted, so every Out gets its Done. Every operation is
  clipped to the clip rectangle, which is always inside the grid, so no
  sequence, malformed or not, writes outside the cell array (fuzzed in
  `make test-screen`). Only the rows whose cells differ at the end of a
  frame from its start are handed to the display (compared by a 64-bit
  row hash, so a clear-and-redraw costs nothing on the LCD).
- **Display hooks.** A board passes a `ScreenHw` (open, present the dirty
  rows, close) through its own open function (`SCREEN_PORT_DRIVER`); the
  VM core only gains the reserved type, the capability name and the
  third event-source slot. ESP32-S3 (`console_task.c`): `present` copies the
  changed rows into a grid shared with the console's render task, under
  the console's spinlock, one row per hold; the render task draws them
  with `screen_render_row` (RGB565, box drawing and blocks drawn as lines
  and fills, bold as a one-pixel double strike) instead of the console,
  and redraws the console whole on close. Unix (`screen_unix.c`): ANSI on
  a terminal (alternate screen, SGR colours), else a text dump of every
  frame for goldens (`--screen ansi|text|none`).
- **The Linux boards' LCD** (`platform/linux/st7789_linux.c`, a second
  ST7789 `ScreenHw`, design 2026-12-02-rpi-board-design.md section 10).
  The same structure as the ESP32's with a pthread in place of the render
  task, and a mutex and condition variable in place of the spinlock and
  task notification: `present` copies the changed rows into a shared
  snapshot under the mutex (microseconds a row) and signals; the render
  thread draws them inside the profile's margins with `screen_render_row`,
  one CASET/RASET window and a RAMWR split into spidev messages of at most
  `bufsiz` (4096) bytes per row band, and starts at most one frame per
  `frame_ms` (20 ms); the console is drawn the same way whenever the port
  is closed. The grid is the profile's (Whisplay: 40 x 22, both default
  and largest). The console's dirty mask is 32 bits and `CONSOLE_ROWS` a
  build define (11 by default, 22 in the Linux build; at most 32,
  checked at compile time). Init sequences are shared data in
  `runtime/screen/st7789_init.h` (`st7789-m5` for the ESP32 boards,
  `st7789-whisplay`; a profile names one). Userspace spidev rather than
  the kernel's `panel-mipi-dbi-spi` or fbdev: no boot-config overlay or
  firmware blob per HAT, one description of the HAT in its profile, the
  renderer and console handover shared with the ESP32, and an affordable
  cost: on a Pi 5 a full 40 x 22 repaint is 17 ms of the render thread's
  time, a one-row update 0.8 ms, and its CPU is 0.02% of a core with a
  clock row redrawn each second and 7.6% with a full redraw every frame.
- **Library.** `gogo/tui` is gogo code: frames that share the screen's
  `bytes.Buffer` and track the port's clip, colours and attributes, windows
  (an origin and a clip), widgets as value structs and functions (Label,
  Box, List, progress bar, status line, Edit), and `tui.Key` over the
  keyboard or two buttons. It never receives on its own (`Event` maps a
  message the caller received and takes only as many Dones as the screen
  has Outs unanswered; `Open` reads the size Chunk in a helper
  actor that hands the port over), so a UI composes with other messages.
  It declares `//gogo:optional kbd`.
- **Switch and sizes.** Kconfig `GOGO_SCREEN` (on): the board lists the
  driver, the requirement `screen`; `screen.Config` is image format 15.1. `runtime/screen` is 4.8 KB of code on the
  ESP32-S3 with no fixed state (`make screensize`); the firmware grows by
  about 5.1 KB, plus the 1760-byte shared grid allocated at the first
  open.

### 5.4.10 Bluetooth LE (the `ble` port, `gogo/ble`)

- **Shape.** One port, `ble`: a peripheral (GATT server) whose services
  the program declares at open; peripheral only, one connection at a
  time, one port per board (the radio is the board's). The central role
  and scanning are not built. Book chapter 23 is the user's view.
- **Start and stop as jobs.** Open makes the quick checks
  (`BleHal.check`) and returns; the radio's start and stop are jobs on the
  board's I/O helper (inline without one, where a failed start is still
  Open's error), driven by a desired-state loop; with a helper a start
  that fails later is a `port.Closed{Reason}`. Each start is a session:
  the radio side's events are queued only while its session is the open
  port's, so a previous phone's `Disconnected` never reaches a new port.
- **No new types.** The port speaks the generic host-port types: the cfg
  is a `port.Host{Arg: 1, Data}` whose Data encodes the Config (name,
  services, UUIDs little-endian, flags: `runtime/ble/ble.h`), commands are
  `port.Post{Kind: cmd | char << 8, Data}` (SetValue, Notify), events
  `port.Post{From, Kind: ev | arg << 8, Data}` (Connected with the MTU and
  the peer's address, Disconnected with the HCI reason, Written, Subscribed,
  MTU, NotifyFailed), and each Notify is answered with a `port.Done`. `gogo/ble` is a
  library (no builtins, no reserved types) that encodes the Config
  (`ble.Open`) and decodes a Post into typed events (`ble.Event`). So the
  VM core and the image format are unchanged; the requirement name `ble`
  is the only image-side trace, recorded by the library's constant
  `port.Open`, so importing `gogo/ble` requires the driver. The price is
  `ble.Open(cfg)` and `ble.Event(post)` where a reserved type would let a
  program write `port.Open("ble", cfg)` and switch on the event directly.
- **The driver** (`runtime/ble/ble.c`, C99, a `PortDriver` with
  `open_term` and `command_term`) keeps its state in board storage (a
  `BleBoard`: the Config, the connection as the events said it, the
  characteristic of each Notify in flight) and the port's `StreamOut` in
  `Port.state`: Notify reuses the stream protocol's Out bookkeeping
  (`stream_out_accept_data`: two in flight, Dones in order, owed when the
  mailbox is full). The radio side (a NimBLE callback, a socket thread)
  never touches the VM: it appends records to a fixed 2 KB queue in the
  `BleBoard` under the HAL's lock and wakes the VM; the driver's event
  source (registered while the port is open, one more slot:
  `GOGO_MAX_SOURCES` 5 on the boards and in `gogo-sim`) delivers them in
  order. A record the owner has no room for stays queued and is retried
  every 5 ms, never dropped; a write with a response that finds the queue
  full is answered with an ATT error so the phone retries, and 128 bytes
  are kept free for the small events, so a Disconnected is never lost
  behind writes. Reads never reach the VM: the HAL answers them from the
  values SetValue stored there. A Notify the stack has no buffer for
  (`BLE_AGAIN`) is retried every 5 ms for as long as the connection
  lasts (no cap: a dead link always ends in Disconnected), and its Done
  comes when the stack took it; on Disconnected every Notify in flight
  fails. A Notify is checked when it is sent and again before each try,
  against the connection as the events applied so far say; while a
  state event (Connected, Disconnected, Subscribed, MTU) is queued but
  not applied yet (the radio side counts them, the driver counts the
  ones it applied), no Notify goes to the radio, so none reaches a later
  phone or one that unsubscribed. Every `Done{-1}` follows a `NotifyFailed` event (char and a
  shared error code: BadArg, Closed, Refused, TooMany, IO), sent directly
  by the driver and dropped, unlike the Done, if the mailbox is full.
- **Hardware layer** (`BleHal`: start, stop, set_value, notify, lock,
  unlock). ESP32-S3 (`ble_esp.c`): NimBLE, the GATT tables built from the
  Config in static arrays, legacy advertising (flags and name, the first
  service's UUID in the scan response), advertising restarted when the
  phone leaves (every second until it works, if it fails) and after a
  host reset (`ble_host_on_resync`); 251-byte link-layer packets asked
  for at the connect, then a 15 ms interval once that procedure is done,
  or a second after the connect if it never reports (a central without
  data length extension); the two timers are NimBLE callouts, so they
  run on the host task, deleted after the host task stops
  (`ble_host_on_stopped`); the host's
  lifetime is `ble_host.c`'s
  (`ble_host_acquire`/`release`, reference-counted, shared with the
  firmware's Wi-Fi provisioning, which `ble_prov_active()` reports so the
  port refuses to open with `errors.Busy` meanwhile). Unix
  (`ble_unix.c`): a Unix-domain socket at `$GOGO_BLE` (default one per
  process, `$TMPDIR/gogo-ble-<pid>.sock`; open refuses a file that is not
  a socket and a live VM's socket, and close removes only the socket it
  made) and a line protocol
  a test client plays the phone over (`tests/ble`).
- **Switch and sizes.** Kconfig `GOGO_BLE` (on by default on both boards,
  depends on NimBLE, which `sdkconfig.ble` turns on; `gogo firmware` adds
  that fragment with the feature, the table's `onDefaults`). Figures per
  board are in [platform/esp32s3/README.md](../platform/esp32s3/README.md)
  ("BLE").

### 5.4.11 Wi-Fi provisioning over BLE

Book section 2.1 is the user's side (chapter 23 the program's `ble`
port, which shares the radio); `platform/esp32s3/main/ble_prov.c`
and `runtime/prov/provmsg.h` hold the details.

- **In the firmware, not the program.** A phone gives the board its
  Wi-Fi network before any program runs; the firmware writes it to the
  same config keys `gogo setup` and `gogo config` write (`wifi.ssid`,
  `wifi.password` in the NVS namespace `gogo`; never the Wi-Fi driver's
  own NVS, which is off, `ESP_WIFI_NVS_ENABLED=n`), so the program never
  sees the password and the rest of the firmware needs no change.
- **Protocol.** ESP-IDF's standard provisioning protocol, so Espressif's
  phone apps ("ESP BLE Provisioning") and `esp_prov.py` work unchanged:
  protocomm (an IDF component) for the session and the endpoints, over a
  GATT service of our own that copies the wifi_provisioning BLE scheme
  (service `021a9004-...`, one characteristic per endpoint with its name
  in a user description, advertised as `PROV_gogo_XXXX`, the prefix the
  apps look for). Endpoints: `prov-session` (security), `proto-ver`
  (`{"prov":{"ver":"v1.1","sec_ver":2,...,"cap":["wifi_prov"]}}`: no
  `wifi_scan`, the phone asks for the name) and `prov-config` (get status,
  set config, apply: the protobuf messages, decoded and encoded by
  `runtime/prov`, pure C99, tested against Python protobuf's bytes). The
  managed component `network_provisioning` is not used: its manager
  needs esp_netif and lwIP, which gogo does not run, and its own BLE
  transport would start NimBLE itself instead of through the shared host
  (`ble_host_acquire` / `ble_host_release`, reference-counted).
- **Security model (owner's decision).** Security 2: SRP6a (3072-bit
  group, user `wifiprov`, the apps' default) with a one-time six-digit PIN
  as the password, then AES-GCM with the derived key for every message.
  The PIN comes from the hardware RNG at each session and is shown only
  on the board's screen and its serial console; the board computes the
  SRP salt and verifier itself, so no PIN or verifier is stored anywhere.
  A listener learns nothing that allows an offline guess of the PIN; an
  active attacker gets one guess per session attempt, at most five
  refused attempts per session (then it closes), and a session exists
  only after someone held the **setup key at boot** for about a second
  (StickS3: button A, KEY1 on G11; Cardputer: W, read from the TCA8418
  with its pins switched to GPIO, since the chip keeps scanning across a
  reset), and for at most 120 seconds. The key is read only after a
  power-on or a reset by the user or a tool (`ESP_RST_POWERON`,
  `ESP_RST_USB`): never after a crash, a watchdog or a brownout, when a
  program may have been pressing it, and never after a session's own
  restart (an `RTC_NOINIT` flag, so a stuck key does not loop). Pressing
  the key again, after it was let go, cancels the session; a phone that
  has not finished the security handshake within 60 s of connecting is
  dropped, so a bystander cannot hold the one connection for the window
  (the handshake is done when the board sends security 2's SessionResp1,
  which it does only after checking the phone's proof:
  `prov_session_ready`; a phone that has done it may stay to the end,
  while a person types the network's name and password). The five-refusal bound is per
  session, and a session needs a deliberate boot with the key held. The
  PIN and the SRP salt are drawn after the Wi-Fi station is up (the RF
  on: `esp_random` is then a true RNG). An unconfigured board does not
  open it on its own. The password is never printed (a dry run prints its length) and is
  wiped from RAM after use.
- **Flow.** The VM task calls `ble_prov_boot` after the console and the
  config store are up and before Wi-Fi and the image. Not held: it
  returns, the radio untouched. Held: Wi-Fi driver up (station, settings
  in RAM), NimBLE through the shared host, advertising; on apply the
  station joins with the received settings (up to three attempts; a
  successful association, i.e. the WPA2 handshake, proves the password)
  and the phone reads Connected or ConnectionFailed with the reason, and
  may send other settings. Once the phone has read Connected, the
  settings are written (the old SSID removed, the password, then the
  SSID, into the keys `gogo setup` writes; NVS writes each key on its
  own, so a write cut short leaves no SSID, which the board reports at
  boot, never a password paired with another network's name) and the
  board restarts. A join that succeeded is
  saved whatever the clock says (the phone may not have polled yet when
  the window ends). The loop's decisions are `prov_session_step`
  (runtime/prov, tested on the host) over the session's events and
  times. On timeout (not while a join is
  under way, for up to 30 s more), on cancel or after too many refusals
  nothing is written and it restarts too: every session ends in a restart, so a
  normal boot sets up the radio and the memory the program gets.
  `ble_prov_active()` is true from the host's acquire to its release. No
  program runs then (the session comes before the image and ends in a
  restart), so the interlock is a guard: `port.Open("ble")` would answer
  `errors.Busy`. The session holds the shared host once and releases it
  once, before the restart.
- **Switches.** Kconfig `GOGO_BLE_PROV` (default on; depends on `GOGO_NET`
  and `GOGO_BLE`, so it is in the default firmware of both boards with the
  `ble` port, and its NimBLE and protocomm settings are in the one
  Bluetooth fragment, `sdkconfig.ble`; `gogo firmware` turns it on with
  `ble` and `net`, `-without bleprov` drops it). Test only:
  `GOGO_PROV_DRYRUN` writes nothing and does not join (apply reports
  Connected at once, the board prints the SSID and the password's
  length); `GOGO_PROV_TEST_ENTER` (with the dry run) starts the session at
  power-on without the key.
- **Costs.** Per board in
  [platform/esp32s3/README.md](../platform/esp32s3/README.md)
  (`GOGO_BLE_PROV`): the firmware's size and static RAM, and the free
  internal heap during a session. All of a session's memory is returned
  by the restart.

### 5.5 Value representation and memory

- **One 32-bit tagged word format** on the host and the microcontroller.
  Small integers live in the word (31 bits, for `int` and `int64`); values
  outside that range are boxed automatically. An `int64` put into `any`
  is always boxed (the compiler picks the `*64` opcodes by static type
  and inserts `BOX64` at the conversion), so a type switch can tell `int`
  from `int64`. Other composite values are references into the actor's
  heap.
  - Tagged words rather than raw values typed statically: the GC needs no
    stack maps from the compiler and the VM stays simple; the cost is
    boxing some integers.
- **Heap references are word offsets, not native pointers**, so the
  memory layout on a 64-bit host is the same as on the microcontroller.
- Structs carry a header with their type id on the heap (for type
  switches).
- **Each actor has one contiguous block** holding its heap and its stack
  frames. When space runs out, a Cheney copying GC runs and grows or
  shrinks the block by policy. Each actor has a memory limit; exceeding
  it ends the actor with `OutOfMemory`.
- **Zero-copy large data goes through one type only.** A
  `gogo/bytes.Buffer` (writable, owned by the current actor) becomes an
  immutable `bytes.Bytes` with `Freeze()`. A `Bytes` larger than 64 bytes
  (`GOGO_BYTES_INLINE`) lives off the heap, reference-counted, and a send
  passes only the reference. Ordinary `[]byte` and `string` values are
  copied when sent (string constants in flash are not).
- **Messages** are deep-copied into a separately allocated message block
  that is linked into the receiver's mailbox; `Receive` merges the block
  into the receiver's heap. The VM is single-threaded and needs no atomic
  operations.
- **Accounting.** Queued messages count against the **receiver's** limit
  (heap + mailbox). A receiver over its limit exits with
  `MailboxOverflow` (its supervisor decides whether to restart it); the
  sender is not affected.
- **Machine out of memory.** When an allocation fails, the actor that is
  allocating is killed (`OutOfMemory`). The VM keeps a small emergency
  reserve (`GOGO_RESERVE_BYTES`, 1 KB) so that exit processing and the
  exit and down messages still complete; the VM itself does not crash.
- Constants in the image (strings, constant tables) are referenced in
  flash, not copied.
- **GC roots and dead registers.** The GC scans every register of every
  live frame, so a dead register that still holds a heap value keeps it
  alive. The compiler therefore emits `CLEAR a n` (`ra..ra+n-1 = nil`) at
  the end of each statement (for freed temporaries, discarded call
  results and, at the end of a block or loop, its locals) and before
  every backward jump, merged into one instruction per contiguous range.
  Jumps carry the "to clear" set to their target label, so paths that
  leave through `break`, `continue` or a conditional jump are cleared too.
  Registers that never hold heap objects (bool, PID, constants) need no
  clearing. Register allocation is lexically scoped: every register
  below the current allocation point is a live local of an enclosing
  scope and is never cleared.

**Values by static type**

| Static type | Zero value | Term | Into `any` | GC | Message copy |
|---|---|---|---|---|---|
| `int` | small int 0 | small-int immediate within 31 bits; a `K_INT` heap box beyond | as is (`TYPEIS` -> `int`) | immediates not scanned; a `K_INT` box is copied, its content not scanned | immediates as is; boxes deep-copied |
| `int64` | small int 0 | immediate within 31 bits; a `K_INT64` box (heap or constant area) beyond | always `BOX64` to a `K_INT64` box (constants boxed at compile time in the constant area), to tell it from `int` | as `int` | as `int`; constant-area boxes as is |
| `int8`, `int16`, `int32`, `uint8`, `uint16` | small int 0 | always a small-int immediate (the value, cut back to the type's range after each operation) | not allowed (only `int` and `int64` go into `any`) | not scanned | as is |
| `uint32`, `uint` | small int 0 | as `int`, holding the bit pattern (`uint32(1<<32-1)` is the immediate -1; values whose signed reading needs more than 31 bits are `K_INT` boxes) | not allowed | as `int` | as `int` |
| `uint64` | small int 0 | as `int64`, holding the bit pattern | not allowed | as `int` | as `int64` |
| `float32`, `float64` (15.2) | a constant-area `K_FLOAT` 0 of the width | always a `K_FLOAT` box, heap or constant area: `[hdr][bits]` (2 words, `float32`) or `[hdr][lo][hi]` (3 words, `float64`); never an immediate, so every arithmetic result allocates | as is (`TYPEIS` -> `float32` / `float64` by the box size) | copied, content not scanned | heap boxes deep-copied; constant-area boxes as is (copied when crossing modules) |
| `bool` | `T_FALSE` | the specials `T_FALSE` / `T_TRUE` | as is | not scanned | as is |
| `string` | `T_EMPTYSTR` | a `K_STRING` heap object or a constant-area ref | as is | heap strings copied (bytes not scanned); constant refs untouched | heap strings deep-copied; constant strings as is |
| `byte` (`uint8`) | small int 0 | small-int immediate 0..255; `byte` arithmetic is truncated after each operation | not allowed (indistinguishable from `int` at run time; rejected at compile time) | not scanned | as is |
| `rune` (`int32`) | small int 0 | small-int immediate; only the type of character literals (the `range`-over-a-string variable is typed `rune` but holds bytes, 0..255) | not allowed | not scanned | as is |
| `[]T` (slice) | `T_NILSLICE` = `0x52` (`s == nil` is true) | a `K_SLICE` heap object `[hdr][off][len][cap][array]` with raw off/len/cap; `array` is a `K_ARRAY` `[hdr][n][elems]` (elements scanned as terms) or a `K_BYTEARR` `[hdr][nbytes][bytes]` (`[]byte`, bytes not scanned), or `T_NIL` at capacity 0; an empty non-nil slice is a `K_SLICE` with cap 0 | as is | the header and the backing array are copied; `K_BYTEARR` bytes not scanned | deep copy preserving sharing and cycles (aliases hold within a message, never across actors) |
| `bytes.Bytes` | `T_EMPTYBYTES` = `0x62` | a heap `K_BYTES` `[hdr][nbytes][bytes]` (immutable, not scanned; `Freeze` results up to 64 bytes and the results of `FromString` / `FromSlice`), or, for a larger `Freeze` result, an off-heap handle with tag `1110`: `(index << 4) \| 0xE` into the VM-wide reference-counted table | as is (`case bytes.Bytes` matches `TY_BYTES`) | heap bytes not scanned; handles' holders recomputed at GC, released when unreachable | heap ones deep-copied; handles passed by reference (count + 1), the receiver charged their full size (queued ones in the mailbox) |
| `bytes.Buffer` | not usable (methods on the zero value are `badcode`; use `NewBuffer`) | a `K_BUF` `[hdr][len][array]` with raw `len`; `array` is a `K_BYTEARR` (its capacity), `T_NIL` at capacity 0; `Freeze` copies once and empties it | as is | array bytes not scanned | deep copy |
| struct (the reserved `actor.*`, `port.*`, ... types included) | a `K_STRUCT` with each field's zero value | `K_STRUCT` heap object `[hdr][type id][fields...]`; a module's own type ids carry the module tag, reserved types do not (§5.5.3) | as is (`TYPEIS` compares the type id) | fields scanned | deep copy preserving sharing and cycles |
| `*T` (15.6) | `T_NIL` | a `K_STRUCT` heap object of the type `*T`, whose row and type word carry `STRUCT_MUT`: `T`'s fields for a struct `T` (written in place by `SETFIELD`), else one field (`STRUCT_BOX`) | as is (`TYPEIS` -> the type `*T`) | fields scanned | deep copy (a copy of the target; aliases within one message preserved) |
| `map[K]V` (15.6) | `T_NIL` | a `K_STRUCT` heap object of the type `map[K]V` (`STRUCT_MUT \| STRUCT_MAP`), one field: the entries slice, keys and values alternating, sorted by key; a package-level map's in the constant area (read-only) | as is (`TYPEIS` -> the type `map[K]V`) | the entries scanned | deep copy |
| `any` | `T_NIL` | the term of the dynamic value | - | by the dynamic value | by the dynamic value |
| func value (any signature) | `T_NIL` (`Spawn` and calls are `badcode`) | a `K_CLOSURE` heap object `[hdr][module tag \| function index][captures...]`; `CALLV` passes the captures as leading arguments, then the arguments | not allowed (rejected at compile time) | captures scanned | deep copy |
| `actor.PID` | `T_ZEROPID` = `0x6` (slot 0, generation 0: slot 0 never has generation 0 and port slots are >= `0xFFF0`, so it equals no live actor or port; slots from `0xF000` up to the first port slot are remote PIDs when the VM has node links, §5.13) | PID immediate `(gen << 20) \| (slot << 4) \| 0x6` | as is (`TYPEIS` -> `PID`) | not scanned | as is |
| `actor.Ref` | `T_ZEROREF` = `0x42`, a special whose serial counts as 0 | a `K_REF` heap object `[hdr][serial lo][hi]`; serials start at 1 | as is (`TYPEIS` -> `Ref`, the zero value too) | a `K_REF` is copied, content not scanned; `T_ZEROREF` not scanned | `K_REF` deep-copied (same serial); `T_ZEROREF` as is |

Zero PID and Ref (`actor.PID{}` or `actor.NoPID`, a PID variable
never set): `Send` to the zero PID is dropped; `Link` or `Monitor` of
the zero PID behaves as for a dead PID (`NoProc`); `CancelTimer` and
`Demonitor` of the zero Ref do nothing (`false`); zero values are equal
to each other and to no live value; `println` prints `<pid 0>` and
`<ref 0>`. Crash reports and `println` show only a PID's slot (`<pid
N>`, no generation): a restarted worker may reuse its predecessor's
slot, and the zero PID looks like the main actor (slot 0). `Whereis` of
an unknown name and a failed `port.Open` return the zero PID.

### 5.5.1 Per-actor memory budget

An idle actor's memory has three parts (32-bit targets):

| Part | Target | How |
|---|---|---|
| control block | 48 bytes | only pc, frame pointer, heap bounds and allocation pointer, mailbox head and tail, id, state and flags, memory limit, module slot, and a pointer to the extra record. Unlike AtomVM, no x registers, exception fields or process dictionary in the control block |
| heap + stack | about 96 bytes at start | registers live in stack frames inside the actor's block, not in the control block. The initial size is the entry function's frame + the closure environment + some slack (the image gives each function's frame size); it grows on demand |
| extra record | 0 unless used | links, monitors, pending exits and the charge of timers live in a separate record allocated on demand (`struct ActorExtra`, `runtime/vm/signals.c`); registered names (`runtime/vm/names.c`) and timers (`Vm.timers`) are in global tables. Most actors pay nothing |

Rules that go with it:
- **Shrink when idle.** When the GC finds a block mostly empty (live data
  under a quarter of it), it copies into a smaller block (not below the
  minimum), so an idle actor shrinks back, much like Erlang's hibernate
  but automatic.
- **No hidden per-actor overhead.** The run queue and mailboxes are
  intrusive lists through the control block and the message blocks; no
  extra nodes are allocated. Message blocks count against the receiver.
- **Allocator.** The VM has its own small-block allocator (size classes
  with free lists, `runtime/vm/alloc.c`) to avoid the 8-16 byte header
  per block of a platform malloc.
- **Observable.** `actor.Info(pid).Memory` returns the actor's bytes
  (control block + table slot + block + charged words: queued messages,
  pending `SendAfter`s, links and monitors), comparable to AtomVM's
  `process_info(memory)`, and `actor.Limit(pid)` (15.8) the most it may
  reach. `tests/footprint` checks the idle-actor budget.
- **The VM's parameters** (`runtime/board/params.h`): the limits that size a
  VM are one model on every platform, with a default per platform and a
  hard ceiling: an actor's default memory (`vm.actor_memory`: 16 KB on a
  board, at most 256 KB; 1 MB on the host, at most 1 GB), all actors
  together (`vm.memory`: a board's 160 KB arena; none on the host), live
  actors (`vm.max_actors`: 1024 / 16384, at most 61440, below the remote
  PIDs, so a node can always open; 65520 in libgogo, which has no node
  port), ports (`vm.max_ports`: 16 / 1024, at most 2048), node links
  (`node.max_links`: 8 / 512, at most the ports, and on a board what fits
  a quarter of the arena: `DIST_TABLE_BYTES`, cut with a line), module code (`code.mem`: 64 KB / 16 MB) and
  off-heap `Bytes` handles (`vm.handles`: 64/16 / 4096/256, at most 1024 /
  65535). One helper outside the VM core (`runtime/board/params.c`,
  linked by gogo-sim, the board firmware and libgogo) resolves them before
  `vm_init`, from one table of the keys: a gogo-sim flag or a
  `gogo_config` field beats the config key (the platform answers it
  first in its `config_get`, `params_overlay`, so the resolver reads keys
  only), the key beats the default, and a value past the ceiling is
  clamped with one console line (`vm_params_resolve`; 32-bit arithmetic
  on a board). If the VM does not fit with what the keys changed,
  `gogo_board_main` names them and boots with the defaults;
  `vm_params_apply` then sets the Vm's fields (`actor_words`, the
  allocator's limit, the port and link caps, `mod_cap`, `bytes_cap`,
  `bytes_per_actor`), which a board keeps in its `Vm`'s padding (its size
  and free RAM are unchanged). The off-heap `Bytes` table and each holder
  list grow on demand up to their caps (64 and 16 entries first, then
  doubling), and the distinct-root sets that charging builds on the C
  stack are sized for the most a VM may have (`GOGO_BYTES_HANDLES_MAX`):
  132 bytes on a board, 8 KB on the host. Each actor takes `actor_words` as its
  `max_words` when made; the VM core keeps only those fields and their
  enforcement, never the keys or the parsing. `gogo-sim --info` and `gogo
  device info` print them, and gogo-sim's config store answers the node
  agent's derived limit as `node.agent_memory`. Fixed by the image format or the term encoding, not parameters:
  8 module slots, 2048 ports, 16 nesting levels and 4 KB per message
  across nodes, 65535 words per message.

### 5.5.2 Memory layout (32-bit)

**Terms** (low-bit tags, `runtime/vm/term.h`):

```
xxxxxxxx xxxxxxxx xxxxxxxx xxxxxxx1   small int, 31-bit signed (boxed beyond)
oooooooo oooooooo oooooooo oooooo00   heap ref: word offset within the actor's block (not a pointer)
iiiiiiii iiiiiiii iiiiiiii iiii0010   special: nil, false, true, empty string, zero Ref, nil slice, empty Bytes
iiiiiiii iiiiiiii iiiiiiii iiii0110   PID: 16-bit slot + 12-bit generation (slot 0 gen 0 = zero PID)
gggggggg sssooooo oooooooo oooo1010   const ref: module tag (8-bit generation + 3-bit slot) + 17-bit const-area word offset (§5.5.3)
iiiiiiii iiiiiiii iiiiiiii iiii1110   off-heap data handle: index into the VM-wide reference-counted table (frozen Bytes)
```

Heap references are offsets from the start of the block, so a block can
move as a whole (GC, growth, shrinking), and merging a message block into
a heap only adds one constant to every reference in it.

### 5.5.3 Module tags (hot loading)

The VM holds at most `GOGO_MAX_MODULES` (8 by default, at most 8)
modules in its module table `Vm.mods` (`runtime/vm/module.h`). The boot
image is module 0 and takes the same load and start path as a hot-loaded
module: `vm_boot` installs the image in slot 0 (the requirement check
included), and `vm_start` starts it with `module_spawn` through its export
`main` (without one it reports `gogo: image has no main` and exits
non-zero). Module 0 differs only in that its code is in flash, it does
not count against the code-memory limit, and the VM holds it forever.
Each actor records its module slot (the control block's `mod` byte);
actors spawned with `actor.Spawn` inherit it.

Every term or raw word that names something in a module's image carries
the **module tag** in its top 11 bits: bits 31-24 are the low 8 bits of
the slot's generation, bits 23-21 the slot.

```
const ref          gggggggg sss  17-bit const-area word offset    1010
closure word 1     gggggggg sss  21-bit function index
struct word 1      gggggggg sss  00000  16-bit type index        (a module's own type, index >= TYPE_OWN_BASE = 128)
                   00000000 000  00000  16-bit type index        (reserved types 0..TYPE_RESERVED_COUNT-1: global, untagged)
```

The five bits between the slot and a struct's type index are per-type
flags (15.6), copied by `NEWSTRUCT` from bits 16-18 of the type row's
field-count word: `STRUCT_MUT` (16, a pointer's target or a map header:
`SETFIELD` writes it, `B_CMP` compares it by identity), `STRUCT_MAP` (17,
a map header) and `STRUCT_BOX` (18, a box: `println` prints its field;
an interface box's row gets it only in an image that needs 15.6 anyway,
`flagBoxes`, so an image without 15.6 features keeps its minor and its
`println` output, `{5}`).
A reserved row has none (the loader compares its count whole); bits 19-20
are free (see the reserved term encodings under the image format, §5.6).
`struct_type()` leaves the flags out.

- **Images hold no tags.** The compiler emits `offset << 4 | 0xA` as
  before, so the image format is unchanged except that offsets are
  limited to 17 bits (at most 2^17 words = 512 KB of constants per image;
  the ESP image partition is 1 MB), function indexes to 2^21 and type
  indexes to 2^16 (`TYPEIS`'s basic types start at `0x10000`). Both the
  loader and the compiler check this (`IMG_ERR_BOUNDS` / a compile
  error), and constant refs inside constant objects and the type words
  of constant structs must be untagged.
- **The VM adds the module's tag where an image word becomes a run-time
  term:** `LOADK` (constant refs), `MKCLOSURE` (function index),
  `NEWSTRUCT` (a module's own type index), a crash's function name, and
  fields read out of constant objects (the container's tag). `TYPEIS`
  tags the type ids of its own image before comparing, so equal indexes
  in two modules are different types, while reserved types are the same
  in every module.
- **Module 0's tag is 0.** Slot 0 is never unloaded and its generation
  stays 0, so the main program's terms equal the image's bit for bit.
  This is not a special case but the uniform rule (every slot starts at
  generation 0 and increments on unload).
- **Every access through a tag checks the module table.** Constant refs
  resolve through `const_obj_of` (NULL when the slot is empty or the
  generation differs; the caller then ends the actor with `badcode`) and
  only to object starts in that module's constant map. Closures may be
  called or spawned only by actors of their own module (`CALLV` and
  `Spawn` require the tag to match the current actor's module; code never
  runs across modules). `GETFIELD` and `TYPEIS` require a struct's type to
  be reserved, the actor's own module's, or another module's that is
  still loaded; otherwise `badcode`. Comparisons (`EQ`/`NE`), `TYPEIS` and
  `println` (struct fields and slice elements included) that meet a value
  of an unloaded module (a constant ref, closure or struct) are `badcode`
  too, rather than "not equal", "not this type" or `?`: they share one
  check, `term_live`. `println`, port commands and `port.Open` apply it to
  the whole value, to the depth `println` prints and for at most 65536
  terms (`WALK_BUDGET`); a port command or `port.Open` whose value needs
  more is `badcode` as well.
- **Alias bound.** A tag holds 8 generation bits, so a stale term
  resolves again (to whatever module then occupies the slot) only after
  256 more loads into the **same slot**. `module_load` picks free slots
  round-robin (starting after the last slot used), which spreads reloads
  over the 7 non-boot slots: with all 7 free it takes about 7 x 256 =
  1800 loads. Even then the result is memory-safe (a constant ref must
  land on an object start of the new module; a closure runs only through
  the new module's checked function table), but it is the wrong module's
  data or code rather than `badcode`. An exact solution would scan every
  actor and invalidate matching tags before a generation wraps; it is not
  done.
- **Why tag at run time rather than relocate at load:** an image in flash
  or in another actor's `Bytes` cannot be rewritten; tagging once per
  `LOADK` by the actor's module serves the main program (tag 0) and
  hot-loaded modules with the same code. The cost: one test per `LOADK`
  of a constant, one table lookup per constant access (`const_obj_of` is
  no longer inline), and one comparison more in `GETFIELD` and `TYPEIS`.
  Measured on Unix (Apple M series): `fib(30)` runs about 3.5 % more
  instructions and takes about 4 % more time; loops heavy in constant
  strings and structs run about 6 % more instructions in about the same
  time. Hot loading as a whole added about 5.3 KB to the VM core.
- **Module table entries** (`ModEntry`, 64 bytes on 32-bit, allocated with
  `va_alloc` at load and freed at unload; `Vm` holds only 8 pointers, 8
  generations, the code bytes in use and the round-robin start): the
  validated `Image` (48 bytes; the interpreter reads it in place, so it is
  kept whole; the code memory is the image itself, its size derived from
  the header), the `Bytes` it lives in (one reference held), the actor
  slots of up to 4 holders (2 bytes each, cleared when the actor exits,
  so they are invalid before the slot is reused), the number of live
  actors and flags (held by the VM / counted in the limit). The
  generation lives only in `Vm.mod_gen`. When an actor is freed
  (`actor_free` -> `module_actor_exit`), its module's live count drops
  and its holds end; when neither remains, the module is unloaded: the
  generation increments and the `Bytes` reference and the entry are
  released. A `code.Module` handle is `slot << 16 | generation` (16
  generation bits, less prone to collisions than the 8 in terms).

**Actor control block** (`runtime/vm/actor.h` is authoritative). Its
word counts (`mem_words`, `hp`, `sp`, `fp`, `mbox_words`, `max_words`) are
`gogo_words_t` (`runtime/vm/config.h`): `uint16_t` in the board
configuration (`GOGO_DEFAULT_MAX_WORDS` at most 65535: a board build
sets 4096), which keeps the block at 48 bytes and caps an actor at 65535
words (256 KB); `uint32_t` on the host, whose actor ceiling
(`GOGO_ACTOR_MAX_WORDS`) is 2^28 words, 1 GB (heap refs are a word
offset shifted by 2: 30 bits, no term change). The board's layout
(32-bit), checked by `make check32`:

```
offset size field
 0     4    next         run queue / free list link (intrusive)
 4     4    mem          start of the memory block
 8     2    mem_words    block size in words (at most 65535 words = 256 KB per actor)
10     2    hp           heap top (word offset, grows up)
12     2    sp           stack top (word offset, grows down)
14     2    fp           current frame (word offset)
16     4    pc           bytecode position (in flash)
20     4    mbox_head    message list head
24     4    mbox_tail    message list tail
28     4    extra        extra record, NULL for most actors
32     4    id           PID (slot + generation)
36     1    state        RUNNABLE / WAITING / EXITED
37     1    flags        trap_exit, has_extra, ...
38     2    reductions   reductions left in this time slice
40     2    mbox_words   total size of queued messages (charged)
42     2    max_words    memory limit (the VM's default, Vm.actor_words, unless SpawnOpt set one)
44     1    mod          module slot whose code it runs (counted in that module's live actors)
45     3    pad          unused; keeps 48 bytes on 32-bit
```

On the host the same fields in the same order, with 4-byte word counts:
60 bytes on 32-bit (`make check32` checks that too), 88 on 64-bit (72
with the board's configuration), so an idle host actor is about 152
bytes. The code is the same for both: only the typedef, `HEAP_MAX_WORDS`
and the mailbox counter's top (`GOGO_WORDS_MAX`) differ, except for the
message size walk (msg.c), which reverses pointers through the fields on
a board, storing `(parent offset << 16) | field index`, and on the host,
where offsets pass 16 bits, keeps the way back on a stack of frames (64
in place, then in VM memory; none for an object's last term; if it
cannot grow, the send fails as `OutOfMemory`). A message stays at most
65535 words everywhere (`Msg.words`).

There is also a global actor table, 4 bytes per slot (a pointer to the
control block); a PID's slot indexes it, and the generation stops stale
PIDs from reaching a new actor.

**Memory block** (heap and stack share one block):

```
mem[0]                                                        mem[mem_words]
+--------------------------+--------------+-----------------------------+
| heap objects ...    -> hp |     free     | sp <- ... frame n ... frame 0 |
+--------------------------+--------------+-----------------------------+
         grows up                                   grows down
hp meets sp -> GC (Cheney copy into a new block, growing or shrinking it)
```

**Stack frame** (the registers live here, not in the control block):

```
high  +--------------+
      | ret_pc       |  a small int (code offset; -1 for an entry frame)
      | saved_fp     |  a small int (top-relative; 0 for an entry frame)
      | r(n-1)       |
      | ...          |  the register count comes from the compiler
      | r1           |  (the frame size in the image's function table)
low   | r0           | <- fp
      +--------------+
```

Every word on the stack is a valid term (the return address and the
saved frame pointer are small ints), so the GC scans the stack without
stack maps.

**Heap objects**: the first word is a header `[size: 26 bits | kind: 6
bits]`, followed by the contents (`runtime/vm/term.h`).

```
K_STRUCT   [hdr][type id][field0][field1]...     struct (type id for type switches)
K_STRING   [hdr][len][bytes...]                  string built at run time
K_INT      [hdr][raw32]                          boxed int
K_CLOSURE  [hdr][func index][cap0][cap1]...      closure
K_REF      [hdr][serial lo][serial hi]           actor.Ref
K_INT64    [hdr][lo][hi]                         boxed int64
K_SLICE    [hdr][off][len][cap][array]           slice header (array: K_ARRAY or K_BYTEARR)
K_ARRAY    [hdr][n][e0][e1]...                   slice backing store (terms), mutable
K_BYTEARR  [hdr][nbytes][bytes...]               []byte backing store, mutable, not scanned
K_BYTES    [hdr][nbytes][bytes...]               bytes.Bytes on the heap, immutable, not scanned
K_BUF      [hdr][len][array]                     bytes.Buffer
K_FORWARD  (written during GC)                   forwarding mark
```

**Message block** (off the heap, from the VM's small-block allocator):

```
+------+-------+-------+------+-------------------------+
| next | words | flags | root | copied objects ...      |
+------+-------+-------+------+-------------------------+
  4B     2B      2B      4B     refs are relative to the block
```

`Receive` copies the block to the receiver's `hp`, adds `hp` to every
reference in it and frees the block. A message that is a plain value (a
small int, a PID: `root` is the value itself) has `words = 0` and no
objects.

**The extra record** (allocated only when used): `struct ActorExtra` in
`runtime/vm/signals.c`: a pending exit's reason code and function name,
three lists of one node type (links, monitors of this actor, and watching:
monitors this actor set up; a monitor node adds the Ref serial), and
`charged_words` (the words of pending `SendAfter`s it created, its
monitors (entries at both ends plus a reserved `DownMsg`) and its side of
links (entry plus a reserved `ExitMsg`), which count against its limit
together with `mbox_words` through `actor_charged_words`).

**An idle actor** (a typical `for { switch m := actor.Receive().(type) {
... } }` loop):

| Item | Bytes |
|---|---|
| control block | 48 |
| actor table slot | 4 |
| memory block: entry frame (2 + 4 registers) + closure environment (about 4 words) + slack | about 96 |
| extra record | 0 |
| **total** | **about 148** (target 160 or less) |

### 5.6 Bytecode and interpreter

- The per-opcode reference (every opcode, builtin, reserved type and the
  image file layout as tables) is [bytecode.md](bytecode.md), generated
  from `runtime/vm/opcodes.h`; this section is the narrative.
- Register-based bytecode with fixed 32-bit instruction words (`op | a<<8
  | b<<16 | c<<24`: an 8-bit opcode and three 8-bit operands), some
  followed by one extension word (`runtime/vm/opcodes.h`, which the Go
  compiler parses too). Each function has a fixed number of registers
  (its frame size, computed by the compiler).
- The interpreter is a plain `switch` loop with one case per opcode, no
  macro-generated code.
- **Image layout** (`runtime/vm/image.h`, little-endian words): an
  8-word header (magic, version, n_funcs, n_types, consts_words,
  code_words, entry, n_reserved), the function table (3 words each), the
  type table (2 words each: field count and flags, name), the constant
  area (strings, `K_INT`, `K_INT64`, `K_FLOAT`, structs, closures, and
  from 15.6 the slices, arrays and byte arrays of package-level
  variables), the
  code, and the constant map: one bit per constant word, set where an
  object starts (ceil(consts_words / 32) words, read in place from flash,
  no RAM). After the map come the requirements (`n_requires`, then one
  constant offset per name: a driver or a mount prefix, §5.4.4) and the
  export table (`n_exports`, then one `{name constant offset, function
  index}` pair per export). Every image is a module: `main` is exported as
  `"main"`, and exported `func()` / `func(arg any)` functions of package
  `main` are exported too. The loader checks that requirement and export
  names are constant strings at object starts and rejects out-of-range
  function indexes. Images are position-independent and run in place.
- **Types.** The type table holds `n_reserved` reserved rows (header word
  7), then the image's own struct types. Code names a reserved type by its
  fixed index (`TYPE_*`) and an own type by `TYPE_OWN_BASE` (128) plus its
  position among the own types, whatever the reserved count; the table row
  is `t < 128 ? t : t - 128 + n_reserved`. The compiler emits reserved rows
  only up to the highest one the program uses, so an image built by a newer
  compiler runs on an older VM unless it uses a newer type. A VM refuses
  `n_reserved` above its own `TYPE_RESERVED_COUNT` as a newer format.
- **Append-only reserved fields.** A reserved type may gain fields only at
  the end, of type int, where 0 means the default (`RepeatMs` 0 means 50,
  `BatchMs` 0 means 200, and so on). The loader compares each reserved row's
  field count with its own (`TYPE_NFIELDS`, a packed table in
  `runtime/vm/opcodes.h`) and refuses a larger one as a newer format;
  `GETFIELD` past the end of a reserved struct from an older image reads
  int 0 (past the end of an own struct it is still `badcode`); drivers read
  field `i` only when `i < n`. A field is never reordered or removed: a
  deprecated one is renamed `_`.
- **Image validation.** The loader checks the structure of every table
  and of the constant area: the map must mark exactly the object starts
  that the constant headers define, and constant refs inside constant
  objects, function names and type names must point to marked starts,
  otherwise the image is refused (`IMG_ERR_BOUNDS`). `LOADK`'s constant
  operand is checked against the map when executed, not at load (a jump
  may land on an extension word, so a linear decode at load cannot see
  every operand). A ref into the middle of an object could forge one (a
  fake struct header inside a string's bytes, say), which would be a
  memory-safety bug, not just `badcode`. Function indexes, type ids and
  jump targets are checked when used (out of range is `badcode`).
- **Image format version** (`IMAGE_MAJOR`.`IMAGE_MINOR`: format **15**,
  the current minor in `runtime/vm/image.h`):
  header word 1 is `major << 16 | minor`. A VM runs the images of its own
  major whose minor is at most its own (one unsigned compare); any other
  is refused (`IMG_ERR_VERSION`: `GOGO_EVERSION` in the embedding API,
  `code.BadVersion` from `code.Load`, and gogo-sim, the firmware and the
  embed layer name both formats, `unsupported image format 15.4 (this VM
  runs 15.0 to 15.3)`). The compiler stamps each image with the lowest
  minor its program needs: the highest minor among the opcodes, builtins
  and reserved rows it uses, from tables in `compiler/image.go` (everything
  in 15.0 except the additions listed there: 15.1 `screen.Config`; 15.2
  floating point, the float ops, `B_FLOAT`, `K_FLOAT` constants and the
  `TYPEIS` ids of `float32` and `float64`; an image that can make a
  float out of other values (a `K_FLOAT` constant, `CONVF` of an integer,
  `math.Inf`, `math.NaN`, `strconv.ParseFloat`) also requires `float`,
  one that only handles floats (the other float ops, `FormatFloat`, a
  float case of a type switch: `gogo/fmt`'s formatting) does not, since
  on a VM without floats no float value can reach that code (15.6; before
  it every float op and `TYPEIS` required `float`); 15.3 sized integers, the unsigned `uint64` ops,
  `B_PRINTLNU` and `OP_CONV` modes 3-6 (`sizedMinor`, which the scan
  reads off each `OP_CONV`'s mode); 15.4 the language's abstraction
  phase, `panic` and the interface and equality builtins (`ifaceMinor`);
  15.5 distributed actors, the reserved types of the `node` port
  (`distMinor`, §5.13); 15.6 the reference phase
  (`refMinor`): `OP_SETFIELD`, the type flags (a type row or a constant
  struct with any), the reason `actor.Nil` and the constant slices; 15.7
  the actor API's error results (`actorMinor`): `B_CALL_ERR` and
  `B_REGISTER_ERR`, under `actor.Call` and `actor.Register`, so a program
  that calls one (itself or through a library function that does: the
  libraries keep those in `//gogo:ondemand` files, so `http.Get` or
  `supervisor.SuperviseModule` count and `http.Serve` or
  `supervisor.Supervise` do not) needs 15.7 and any other keeps its
  minor; 15.8 `actor.Limit` (`limitMinor`): `B_LIMIT`, an actor's memory
  limit. It is a builtin, not a `Limit` field appended to `ProcInfo`
  (reserved type 0): an appended field is a minor too, but it would be
  stamped on every program that calls `actor.Info` (the compiler emits the
  whole `ProcInfo` row), so programs that only read `Memory` would stop
  running on 15.7 firmware; the builtin is stamped only where it is used.
  15.9 adds the `wide_identity` runtime requirement, explicitly selected by
  `compiler.CompileWithOptions` or `gogo build` for target host (book
  chapter 12, Targets). It
  requires installed full PID/Ref semantics, not just a wide-capable build,
  and also emits own-struct wire shapes without importing `gogo/node`.
  The minor independently excludes older loaders; a port or mount cannot
  supply this capability. Compact images keep their previous minimum minor.
  This requirement does not promise peer connectivity or authentication.
  The versioning policy:
  - **Minor (additive):** a new builtin number, opcode, reserved type, or
    an int field appended to a reserved type (0 means the default). Old
    images keep running; a new image runs on an old VM unless it uses the
    addition.
  - **Major:** a change to the term encoding, to opcode or builtin
    semantics, or a reserved field reordered or removed. v15 is planned to
    be the last major for a long time; the single-number versions 1 to 14
    before it are listed at the top of `runtime/vm/image.h`.
  - `gogo version` and the device's boot banner print the format
    (`image format 15.<minor>`).
  - **Reserved term encodings.** So that later additions need only a
    minor, v15 keeps encodings free (`runtime/vm/term.h`):
    the special immediates from `0x72` up, the
    `TYPEIS` ids `0x10009` to `0x100FF` beside `TY_*` (15.2 gave `0x10007`
    and `0x10008` to `float32` and `float64`), and bits 19-20 of a struct's
    type word (15.6 gave bits 16-18 to the type flags). Nothing in a v15
    compiler or VM produces the free ones; `image_load` refuses a constant object of an unknown kind but
    does not check the others. What keeps them from an older VM is the
    version check: an image that uses one is stamped with the minor that
    gave it a meaning, so an older VM refuses it rather than misreading
    it. Heap kinds 13-15 are now allocated to experimental host runtime-only
    wide Actor/port/Ref identity values (06-W); they are immutable raw heap
    objects and remain forbidden in image constants. This does not yet
    enable a wide actor runtime or define its final feature requirement;
    see the [wide identity audit](plans/2026-11-29-peer-wide-identity-audit.md).
- **Builtins** (`B_*` in `runtime/vm/opcodes.h`, called with
  `OP_BUILTIN`): 0-27 actors and ports (`println`, `Spawn`, ... ,
  `port.Open` 26, `port.Close` 27), 28-45 strings, slices, `Bytes` and
  `Buffer`, 46 `port.Handoff`, 47 `net.Subscribe`, 48 `sys.Config`, 49
  `B_FS` (gogo/fs), 50 `B_CODE` (gogo/code), 51-53 `sys.Time`,
  `sys.SetTime`, `sys.Random`, 54 `B_FLOAT` (15.2: gogo/math and
  `strconv.FormatFloat` / `ParseFloat`, `runtime/floatlib`), 55
  `B_PRINTLNU` (15.3: `println` with `uint64` values); from 15.4, 56
  `panic`, 57 `B_CMP` (`==` on structs, arrays and interfaces); 58-60
  were kept for distributed actors (15.5), which needed none; from 15.6,
  61 `B_SPRINT` (gogo/fmt: the text `println` prints for a value, as a
  new string, counted then written into it, or written to the console);
  from 15.7, 58 `B_CALL_ERR` and 59 `B_REGISTER_ERR` (`actor.Call` and
  `actor.Register`: `B_CALL` and `B_REGISTER` with a shared error code
  in place of the bool); 60 is free.
- **Float ops** (15.2, `OP_ADDF` .. `OP_CONVF`, 52-61): one set for both
  widths. The operands' boxes carry the width (a 2-word `K_FLOAT` is a
  `float32`, a 3-word one a `float64`), and the op computes in it; mixed
  widths are `badcode`. `CONVF` converts between floats and integers
  (modes in `runtime/vm/opcodes.h`). A VM built without `GOGO_FLOAT` has
  none of them. An image that can make a float (a `K_FLOAT` constant,
  `CONVF` of an integer, `math.Inf`, `math.NaN`, `ParseFloat`) requires
  `float`, so such a VM refuses it before any runs; one that only handles
  floats (the other float ops, `B_FLOAT`'s `FormatFloat`, a float case of a
  type switch: `gogo/fmt`) needs no requirement and runs there, since no
  float can reach that code (15.6).
- **`OP_SETFIELD`** (15.6, 67): `a=src b=struct c=index`, the shape of
  `GETFIELD`, sharing its case in the interpreter: writes a field of a
  heap struct whose type word has `STRUCT_MUT` (a const one is in flash,
  an immutable one may be shared); nil is `R_NIL`, anything else
  `badcode`.
- **Unsigned ops** (15.3, `OP_DIVU64` .. `OP_SHRU64`, 62-66): `uint64`
  division, remainder, `<`, `<=` and logical `>>` on `int64` terms
  holding the bits; `uint32` uses the `int64` ops on widened values
  (Sized integers, §5.2). `OP_CONV` gained modes 3-6 (`uint16`, `int8`,
  `int16`, and `int64` of a `uint32`).
- **Reserved types** (`TYPE_*` in `runtime/vm/opcodes.h`, 47 of them,
  0..44): 0-5 `gogo/actor` (`ProcInfo`, `Reason`, `ExitMsg`, `DownMsg`,
  `Request`, `Options`), 6-8 `gpio.Config`, `gpio.Write`, `gpio.Edge`,
  9-22 `gogo/net`, 23-24 `fs.Info`, `fs.Space`, 25-29 `gogo/kbd` and
  `gogo/power`, 30 `code.Module`, 31-34 `port.Chunk`, `port.Out`,
  `port.Done`, `port.Closed` (the stream protocol), 35-36 `gogo/imu`,
  37-38 `gogo/ir`, 39-40 `gogo/audio`, 41 `net.DialTLS`, 42-43
  `port.Host`, `port.Post` (embed mode), 44 `screen.Config` (15.1), 45-46
  `errors.Code` (the box an error holds it in) and `errors.errorString`
  (15.4), 47-48 `net.NodeLink`, `net.NodeEvent` (15.5, §5.13). The 15.0 table (0..43) is frozen by `TestMinorBaseline` in
  `compiler/`. The names of the types after 44 go into an image's
  constant area only with their row, so a new one changes no image that
  does not use it.

### 5.7 Scheduling

- One scheduler with a FIFO run queue.
- Every call and every backward jump costs one reduction; when the
  budget (1000 per slice) is used up the actor is switched out, so an
  endless loop is preempted too.
- With no runnable actor and no event source reporting pending work, the
  scheduler computes the nearest deadline (timers and event sources) and
  waits on the platform (`platform_wait`: a FreeRTOS notification on the
  ESP, `poll` on Unix) until an interrupt or event wakes it.
- The run loop is split (`runtime/vm/interp.h`): `vm_start` starts
  `main`, `vm_step` runs scheduler passes and reports runnable, idle or
  done, `vm_next_deadline` gives the nearest deadline and `vm_stop`
  closes the ports. `vm_run` loops over them; an embedding host may
  call them itself, waiting with the same latched wakeup.

### 5.8 Errors and crashes

- A run-time error (index out of range, division by zero, a write to
  read-only memory, exceeding the memory limit, ...) ends only the
  current actor.
- **Exit reasons** are `actor.Reason{Code int; Func string}`. `Code` is
  `actor.Normal` (the entry function returned), `Killed`, `OutOfMemory`,
  `MailboxOverflow`, `NoProc`, `DivZero`, `BadCode`, `Shutdown`,
  `BadShift`, `BadMsg`, `Panic` (10), `NoConnection` (11, 15.5: the node
  of a linked or monitored remote actor became unreachable, §5.13), `Nil`
  (12, 15.6: a nil pointer or map dereference), `SystemLimit` (13: identity
  exhaustion), a library failure (64..99:
  `actor.Failed` (64) plus a shared error code, `actor.Fail(code)`, such as
  `http.ListenFailed`; 14..63 are kept for the VM), or a user code (100
  or more, from
  `actor.Exit(code)` / `actor.Kill(p, code)`); `Func` is the name of the
  function where a run-time error happened, else empty.
- On exit, linked actors get an exit signal (an `ExitMsg` if they trap
  exits, otherwise they exit too unless the reason is `Normal`), and
  monitors get a `DownMsg`. The message blocks for both notifications are
  reserved when the link or monitor is set up, so exit allocates nothing
  and delivery is guaranteed; the reserved memory counts against the
  limit of the actor that set it up. `Kill(p, Killed)` cannot be
  trapped.
- Crash reports go to stderr: `gogo: actor <pid N> crashed: <kind>[ in
  <func>]`, where `<kind>` is `killed`, `oom`, `mailbox_overflow`,
  `noproc`, `divzero`, `badcode`, `badshift`, `badmsg`, `panic`, `nil`,
  `noconnection`, `system_limit` or
  `exit(<code>)`; `Normal` and `Shutdown` are not reported. There are no
  line numbers yet.
- **`panic(v)`** (builtin 56 `B_PANIC`, 15.4) prints `panic: ` and `v`
  (as `println` prints it) on stderr and ends the actor with
  `actor.Panic`, like any run-time error: links, monitors and supervisors
  see it. There is no `recover`: a supervisor restarts the actor
  instead.
- **Error codes** are one space, `gogo/errors` (`errors.Code`; the C
  side's `GOGO_E_*` in `runtime/include/gogo_errors.h`, which a test keeps
  equal): 0 is `OK`, 1..35 are meanings every package shares
  (`NotFound`, `Exists`, `NoMemory`, ... `BadVersion` = 27, `NoProc` =
  28 and `NoConnection` = 29, `actor.Call`'s and `actor.Register`'s; 30..35 are free), capped
  so that `actor.Failed` (64) + a shared code stays a library exit reason below the user codes from 100; 36..99 are reserved,
  and each package that needs its own codes gets a block of 20 from 100
  (`gogo/http` 100..119, `gogo/sound` 120..139). The codes are
  compile-time constants: no opcode, reserved type or image field
  depends on the table, and the builtins that return a code (`B_FS`,
  `B_CODE`, `B_CALL_ERR`, `B_REGISTER_ERR`) use the C side's names for the same numbers. `Code` is
  an `error` (15.4): `gogo/errors` has `Code.Error` (the texts of
  `gogo_strerror`), `New`, `Is` and `Unwrap`. `Code`'s interface box and
  `New`'s `errorString` are reserved types 45 and 46, so these errors
  cross modules, and every program that uses `error` loads `gogo/errors`
  (a system package: only what it uses is compiled) so that its
  dispatchers know them. `fs.Err` and `code.Err` are type aliases of
  `errors.Code` (`type Err = errors.Code`; the language decision of 15.4
  over an `errors.Is`-like rule): one type, so `err == errors.NotFound`
  holds for an error from any package, as a `Code` or as an `error`, and
  `fs.NotFound` stays a constant of it.
- Supervision is the `gogo/supervisor` library, written in the subset:
  `Supervise(child, spec)` and `SuperviseModule(m, entry, arg, spec)`
  supervise one child each (restart types Permanent and Transient, a
  maximum restart intensity), and `Upgrade` replaces a module's child.
  There is no multi-child strategy yet.

### 5.9 Toolchain and workflow

```
gogo run ./app                        # on the target: this computer (host), or build + flash + monitor on a board
gogo build ./app -o app.ggb           # compile the .gg files of ./app for the target
gogo build --target sticks3 ./app     # for a board, whatever gogo.toml says
gogo-sim --board sticks3 app.ggb      # a board's image by the board's rules, on the host
gogo dis app.ggb                      # disassemble
gogo flash app.ggb                    # write a board's image to the board's image partition (needs esptool)
gogo monitor -reset -timeout 30       # capture the serial output
```

**Targets.** A program is built for a target: `host` (the default; this
computer and the server runtime, wide identity), `sticks3` or `cardputer`
(compact identity). It comes from `--target`, else the nearest
`gogo.toml` at or above the program's directory (up to the repository
root or `$HOME`), else `host`; nothing infers it (cmd/gogo/target.go,
docs/plans/2026-12-01-cli-design.md). The target's provides are what a
board firmware can build (`fwBoards`/`fwFeatures` in cmd/gogo/firmware.go)
or, for host, all of them plus the server-only `peer` and `resolve`; a
requirement the target lacks, or a package whose `//gogo:targets` leaves
the target out (`gogo/peer`, `gogo/resolve`: host only), is a compile
error, checked only for the packages the image uses
(`compiler.UsedPackages`). Target host provides what the host runtime
has: the board ports a computer emulates, its TCP sockets, `peer` and
`resolve` (docs/plans/2026-12-01-toolchain-server.md).

**Target kinds and board profiles** (docs/plans/2026-12-02-rpi-board-design.md).
Each target has a kind: `host`, `esp32` (`sticks3`, `cardputer`: firmware,
compact identity) or `linux-board` (`rpi`, `rpi-whisplay`,
`rpi-whisplay-joy`: a Raspberry Pi running `gogo-server --board P`, wide
identity). `//gogo:targets server` names every target whose runtime is
`gogo-server` (host and the linux boards); `gogo/peer` and
`gogo/resolve` say it. A linux-board target is a **board profile**,
`boards/<name>.toml` (the `gogo.toml` subset, one key per field): the
header chip per model (label and line count), reserved lines, line
aliases, the screen, buses and `[vm]` defaults; a HAT `extends` a base
and can only add reservations and remove buses or devices. Package
`boards` (Go) parses and resolves them and **derives** the requirement
set (`gpio`, `/flash`, `float`, `tcp`, `tcp_listen`, `peer`, `resolve`,
plus `screen` with a `[screen]`), so the set is never written by hand.
`gogo-server` gets the built-ins as C tables Go generates (`go generate
./boards` writes `platform/linux/boards_gen.c`, `BoardProfile` in
`platform/linux/board_profile.h`); a test fails when the file is stale,
and another checks each derived set against `gogo-server --board P
--simulate --provides`. The profile's `[vm]` reaches the server as flags
the CLI writes. `gogo.toml` gains `server` and `board` (a custom
profile, checked at build; running it needs the C parser of a later
phase), only for a Pi target.

`gogo` with no arguments prints its commands. `gogo run` on host builds a directory
to a temporary image, runs it in `gogo-server`'s local mode (`$GOGO_SERVER`,
next to gogo, or `<repo>/build/gogo-server`) and exits
with its status: 0 when `main` exited Normal, 1 for a usage, toolchain or
build error, 2 for a bad image or version, 3 for a missing requirement, 4
when `main` crashed, 64..99 for a library failure of `main` and 100..255
for `main`'s own code (book chapter 12). The VM core does not keep main's
exit reason: `platform/unix/main.c` reads it from the crash report the VM
writes on stream 2 for every abnormal exit, matching main's PID while the
actor is still in its slot, so the status costs no VM bytes.

On an ESP32-S3 the firmware and the image are stored separately: the
firmware is built with ESP-IDF and flashed once, and programs change
without reflashing it:

```
. ~/esp/esp-idf/export.sh
idf.py -C platform/esp32s3 build flash         # firmware (VM + platform + screen console)
gogo flash app.ggb                             # image, into the gogo partition at 0x210000 (header + CRC)
gogo monitor [-port P] [-timeout seconds] [-reset]
```

`gogo flash` uses the only board port by default (`/dev/cu.usbmodem*` on
macOS; `/dev/ttyACM*` of an Espressif USB device on Linux). `gogo monitor`
sets the serial port to raw, CLOCAL and no HUP on its own descriptor, and
resets the chip only with `-reset` (DTR/RTS are the reset and boot
pins). Only one program can open the serial port at a time. Boot
messages and the partition table are described in
[platform/esp32s3/README.md](../platform/esp32s3/README.md).

**Recovering a silent USB link (`cmd/gogo/usbreset.go`).** The boards'
USB device sometimes stops answering (not even its string descriptors)
while the chip runs on ([known-issues.md](known-issues.md)); a USB bus
reset of that device brings it back without restarting the chip. Every
command that talks to a board runs its exchange through one wrapper,
`usbRecovery.retry`: when the exchange fails with `errNoAnswer`
(`boardConn.request`'s timeout) or esptool exits with an error
(`esptoolExitError`; esptool keeps the terminal, its output is not
read), it probes the USB device behind the port with a GET_DESCRIPTOR(string 0)
request and resets it only when that request times out or returns
nothing (the fault's signature; a board without gogo firmware, or one
restarting, still answers and is never re-enumerated); then it waits for
the port and runs the exchange once more. `gogo monitor` has no request
to time out, so for it the trigger is a capture that got nothing. A
retried esptool command is the same checked command again: esptool
erases and rewrites every region from its start and checks each file's
digest, so a region the first run left half-written is rewritten whole,
and a retry that fails too leaves what any failed flash leaves (the
image header's CRC and the app image's checksum refuse it at boot). The device is found from the port,
never from its serial number (a silent device cannot report one): on
macOS the port's IOSerialBSDClient is walked up the IOService plane to
its IOUSBHostDevice, whose IOUSBDeviceInterface187 re-enumerates it
(USBDeviceReEnumerate, as libusb_reset_device does); IOKit and
CoreFoundation are reached without cgo, through dlopen/dlsym trampolines
into libSystem (`usbreset_darwin.s`, the technique of
golang.org/x/sys/unix) and `syscall.syscall6`, so the release build stays
`CGO_ENABLED=0` with no module dependency. On Linux, sysfs maps the tty
to `busnum`/`devnum` and the `USBDEVFS_RESET` ioctl resets
`/dev/bus/usb/BBB/DDD`. Only vendor id 0x303a is reset, and never a port
another process of the user holds (lsof, with a 5 s timeout, on macOS;
`/proc/*/fd` on Linux). Neither sees root's or other users' processes,
and a check that fails or times out counts as "held"; the probe gate
keeps a healthy link from being reset whatever the check misses. Windows has
none: the hint says to replug.

**Device configuration (`gogo config`).** `gogo config set|get|rm|list
<key> [value]`; `gogo device scan` (the 2.4 GHz networks the board sees),
`gogo device stats` (network counters, heap), `gogo device info` (the
firmware's version, board, image format and provided requirement names:
one `\x02ok fw=... board=... image=M.m provides=...` line; a firmware
older than it answers `\x02err bad key`, read as "unknown") and `gogo
device format-flash` use the same channel (`gogo config scan|stats` still work,
deprecated). A value of `-` reads one line from
stdin (`gogo config set wifi.password -` keeps the password out of the
shell history). On the device the store is the firmware's NVS
(namespace `gogo`; reflashing the firmware or the image does not clear
it), reached over the USB serial port with `\x02gogo-config ...` frames;
`\x02` in a program's own output is written as `?`, so a program cannot
forge a reply. `wifi.` keys are invisible to `sys.Config`, and `get
wifi.password` echoes only `(set)`. Store selection on the host: `-port`
names a board; `-local` the local file `$GOGO_CONFIG` (default
`~/.gogo/config`); with neither, a set `$GOGO_CONFIG` means the local
file, otherwise exactly one connected board is used (with a note on
stderr); no board or several is an error, never a silent fallback to the
local file. A secret written to the local file warns that it is plain
text. `import <file>` checks every `key=value` line (as `set`, and no
repeated key) before writing any, then writes them in file order (a
board key by key, stopping at the first refusal; the local file at
once); `export` prints the store in that format, secrets as comments.

**Pushing files (`gogo push`).** The same frames carry a file to
`/flash`: `push <path> <len> <crc32>`, then `data <offset> <base64>`
frames of 128 bytes each, each answered (`ok <bytes so far>`) before the
next is sent, so the board's 256-byte console input buffer never
overflows, then `end`. The console task writes a temporary file beside
the target (`fs_lfs.c`; LittleFS calls take a mutex, since the VM task
uses the file system too), reads it back, checks the length and CRC-32,
and renames it over the target, atomically. A failure, an `abort` or a
new `push` drops the temporary file. While a push erases or compacts a
flash block, a `/flash` call of the VM waits for the mutex, tens of ms
at worst (no audio frames were dropped during a push on the M5StickS3). `set` validates against a key table
in `cmd/gogo/config.go` (name, type: string, size, ip, bool or int,
platform-owned or a library's): keys are 1-15 bytes of `[a-z0-9._]`,
an unknown key under a reserved prefix (`wifi.`, `net.`, `fs.`,
`code.`, `gogo.`) is refused, and a known key's value must parse as its
type, as its reader parses it (`fs_lfs.c`, `module.c`, `gogo/dhcp`). The
firmware and the VM still parse what they read and fall back to a
default on a bad value; the table only moves the error to the moment the
value is typed. `gogo config keys` prints it.

### 5.10 Tests

- **Golden output tests** (`tests/golden/`, `tests/golden_test.go`): the
  output of example programs under the host VM is compared with expected
  output committed in the repository. Programs make their output depend
  only on the causal order of messages (for example through one printing
  actor), not on scheduling details. This is the main check of the
  compiler and VM semantics. Board examples with an `expected.out`
  (`examples/`) run the same way.
- Compiler: positive and negative tests of the subset check, code
  generation and image tests (`compiler/*_test.go`).
- VM: C unit tests per module (`runtime/*/test/`), built for the host and
  for the MCU configuration (`make test`), plus a 32-bit compile check
  (`make check32`).
- Network: scenarios against a peer simulator over a socket link with a
  simulated clock (`tests/net/`), TLS included.
- **Memory footprint test**: creates N idle actors and checks
  `actor.Info().Memory` against the 160-byte target (warning) and the
  256-byte hard limit (failure) (`tests/footprint`).
- Size: `make vmsize` measures the VM core as the ESP32-S3 firmware
  carries it: `runtime/vm/*.c` compiled with the firmware's flags, linked
  with relaxation and `--gc-sections` from the VM's API (the exports that
  code outside `runtime/vm` names), and `.text` + `.rodata` + `.literal`
  of the result summed, about 33.8 KB (33758 B at the end of November
  2026, after the distributed actors and the interpreter and
  runtime-area reductions), with a per-file table from the linker map.
  It agrees with a real build: for the tree it was checked on (38149 B), the VM objects'
  sections in the StickS3 IDF build's `gogo.map` add up to 37697 B
  against 37750 B here without the 399 B pool of merged strings,
  which the IDF map gives to another object (0.14 %;
  `platform/esp32s3/vmsize.sh` reads that map). The older
  measure, the sum of the unlinked objects' sections without the firmware
  flags (41233 B for the same tree), overstated the core by the
  unrelaxed long calls and charged a helper shared across files more than
  one copied into each; `tools/vmsize.sh --objects` still prints it.
  `make vmsize` also counts the lines of C; `tools/vmsize.sh --record`
  appends both to `docs/vmsize-history.csv`, whose `method` column says
  which measure a row used (`objects` or `linked`; the `lines` column is
  empty in rows recorded before it existed); `tools/vmsize.sh --no-float`
  measures the core built without floating point (`GOGO_FLOAT=0`), never
  recorded, and `make netsize`, `vfssize`, `screensize` and `floatlibsize`
  measure the other libraries the same linked way.
- Floats: goldens (`tests/golden/float_*`, one on a gogo-sim built with
  `GOGO_FLOAT=0` to check the refusal), and the C tests compare
  `println` and `strconv.FormatFloat` with Go's output over the corpus
  `runtime/vm/test/float_corpus.h` (`tools/floatcorpus`, `make
  float-corpus`; a Go test fails when it is stale).

### 5.11 Runtime architecture: instances, host and board tables

Since embed mode the runtime is a library of instances: every piece of
run-time state belongs to one `Vm`, and the VM reaches the outside world
only through two tables of function pointers that the caller hands it.

- **Per-instance state.** `struct Vm` (`runtime/vm/actor.h`) holds the
  actor table, run queue, timers, names, the `Bytes` handle table, the
  emergency reserve, the wall-clock offset, the fallback PRNG state, the
  module table, the allocator's free lists (`VaHeap`), the port table and
  the event ring with its indices. Subsystems that only some builds link
  hang off it as pointers to state the caller supplies: `vm->vfs`
  (`VfsState`: mounts and open files), `vm->input` (`InputState`: kbd,
  power, IMU, IR, audio), `vm->net` (`NetState`: the whole MCU IP stack,
  with the TLS connection inside it). `runtime/` has no mutable globals
  and no weak symbols; `tools/globals.sh` (run by `make globals` and on
  `libgogo.a`) fails the build on any `.bss`, `.data` or common symbol
  not on its allow-list. Board code under `platform/` may keep
  singletons (the ESP firmware's one `Vm`, its `NetState`, the GPIO pin
  slots). Field order matters on the ESP32-S3: the hook pointers and hot
  scalars come first, within the short-load range, and the large arrays
  (`ports[]`, the event ring) last.
- **The host table** (`gogo_host`, public in `gogo.h`): what every host
  gives: output, memory chunks, the monotonic clock, wall clock, random,
  `wait`/`wake` (a latched wakeup: a wake before or during a wait ends
  it), config lookup, module code memory, and (embed only) `destroy`, run
  once with the host's context after the VM's last reference. Hooks a
  host may omit are `NULL`; the wrappers in `runtime/vm/host.c`
  (`vm_now`, `vm_out`, `vm_alloc_chunk`, ...) are the only callers and
  apply the defaults. A hook that can fail returns 0 or a negative
  `GOGO_E*` (`set_unix_time_ms`; `host.c` turns that into the VM's own
  1/0). The table starts with its `size` and grows only at the end;
  every table is written with designated initializers (`.write =
  host_write`), never positionally. The ESP firmware's table is
  `esp_host` (`platform_esp.c`), the unix VM's is in `platform/unix/`,
  and `gogo_host_posix()` is the one that `libgogo` ships. The VM core
  reads a board's table in place and does not look at `size`;
  `gogo_new` copies an embedder's table into the `gogo_vm` (the first
  `size` bytes, the rest `NULL`), so the embedder's copy may go at once.
- **The board table** (`VmBoard`, internal, `runtime/vm/host.h`): board-only
  hardware: the port drivers (each generic driver an instance over the
  board's hardware layer, §5.11.1), the network interface (`NetIf`), the
  TLS port's hooks (`TlsHw`: allocator, clock, trust anchors, random) and
  the file systems it serves (`VmMount`: `/flash`, `/sd`, each with its
  backend). The port and mount lists are also what the board provides: an
  image's requirements are checked against them, so a board builds both
  with `#if` from what its build has. An embedded VM has no board
  hardware: its drivers are the host ports registered before
  `gogo_load`, and its one mount is `/flash` when `fs_root` serves it;
  `gogo_config.grant` can withhold names.
- **Time.** `vm->t0` is the host clock when the VM starts, and `vm_now`
  counts from it, so every VM starts near 0 whatever the host clock reads
  (the ESP's `esp_timer` has been running since boot). Code that gets a
  host timestamp (an IR frame's start, the GPIO debounce) converts with
  `t0`.
- **Interrupts and other threads.** Every producer names its instance.
  The event ring stays single-producer, single-consumer and ISR-safe; the
  ESP GPIO ISR finds its `Vm *` in the pin's slot and pushes with
  `evq_push(vm, ...)`. The Wi-Fi task hands frames and link changes to
  the stack it feeds, `net_rx_offer(NetState *, ...)` and
  `net_link_event(NetState *, ...)` (a single-slot handoff, not the
  ring). Both then wake that VM through its host's `wake`.
- **Start-up order.** `vm_init` (tables, limits), `vm_boot` (the
  image becomes module 0, requirements checked), then the board attaches its
  subsystems to the instance (`net_install`, `vfs_init`,
  `input_install`), then `vm_run`. Both boards go through one function
  for this, `gogo_board_main` (§5.11.1). Wi-Fi frames or link events that
  arrive before `net_install` are dropped; the first link-up and DHCP
  after boot work unchanged (checked on the StickS3 in E12).
- **Run loop.** `vm_run` is a loop over `vm_step` (scheduler passes until
  runnable, idle or done) and `vm_next_deadline`, waiting in `host->wait`
  when idle. A host that drives the VM itself (a game loop, an event loop)
  calls the same pair through `gogo_step` / `gogo_next_deadline`;
  `gogo_step` returns idle only after a final check that the event ring
  and the post inbox are empty, so a post that races the check is never
  slept through.
- **The embed layer** (`runtime/embed/`): `gogo_new` / `gogo_load` /
  `gogo_start` / `gogo_step` / `gogo_run` / `gogo_free` around a `Vm`;
  `gogo_post` (lock-free multi-producer inbox, delivered as `port.Post`
  to a registered actor) and `gogo_close_posts`; for other threads a
  `gogo_poster` (`gogo_poster_post`, `_port_post`, `_close_posts`,
  `_free`): a small block from the host's `alloc` holding a reference to
  the `gogo_vm` and a state word (a use after the free is undefined
  behaviour, which a debug build often catches), so a posting thread may outlive
  the owner's `gogo_free` (posts then return
  `GOGO_ECLOSED`; the memory and the host's `destroy` wait for the last
  reference); host ports (`gogo_register_port`, `gogo_port_emit`,
  `gogo_port_close`, which delivers every queued post and then a
  `port.Closed` made at the open and queued outside the owner's quota, so
  it is never lost; a `gogo_port`
  is an opaque `uint32_t`) opened from Go as `port.Host`, registered
  before `gogo_load` so they
  satisfy the image's requirements (`gogo_config.grant`, a list of names
  or NULL for all, can withhold them); a sandboxed `/flash` on a host directory
  (`fs_dir.c`, `gogo_config.fs_root`, per-instance `fs_quota`); and the
  POSIX host (`host_posix.c`, `gogo_run_thread`, declared apart in
  `gogo_posix.h` so that `gogo.h` stays free of threads). Every call that takes a
  `gogo_vm` runs on the thread that owns the VM; the poster's calls run
  on any thread, so the two handle types carry the threading rule (in
  Rust, `Send` and `Send + Sync`). A post and `gogo_free` meet in a
  store-buffering handshake (the poster counts itself in with seq_cst,
  then reads the state; the free raises the state, then waits for the
  count to drain), so either the post sees the close or the free waits
  for it. Names are a pointer and a length throughout. Several VMs in one
  process share nothing.
- **`libgogo`.** `make lib` builds `build/libgogo.a`: the VM core, vfs,
  stream and the embed layer, strict C99 with `-DGOGO_EMBED`, no board,
  input, net or TLS code. The objects are prelinked into one relocatable
  object whose only globals are the `gogo_*` functions of `gogo.h`
  (`tools/libsyms.sh` checks it); `libgogo-debug.a` is the same objects
  unprelinked. The book's chapter 18 (Embedding gogo) is the user guide;
  `examples/embed-c` is the smallest host.
- **The Go binding** (`gogotools/embed`, build tag `libgogo`): cgo over
  `libgogo.a`, one Go call per C call. The host table's hooks are C
  functions in `embed/bind.c`: memory is `malloc`, counted per VM in the
  host context (atomically: posters allocate on their threads), and the
  default clocks and entropy are the OS's; the rest call exported Go
  functions with the context's `cgo.Handle`, never a Go pointer. A VM
  carries the gogo.h threading rule as Go's "not safe for concurrent
  use": calls must not overlap, but may come from any OS thread, which
  the library does not check. There is no `wait` hook: `Run(ctx)` steps
  the VM and waits in Go on a one-slot channel that the `wake` hook fills
  (the latch, drained before each step), the next deadline's timer and
  the context, with a step budget so that a spinning actor cannot keep
  it from seeing the context end. `Poster` wraps a `gogo_poster` with a
  read-write lock, so a Go caller cannot use it after its free. Host
  ports are a `PortDriver` interface behind one static C driver whose
  context is the Go driver's handle. A VM call made from a hook is
  refused in Go (`ErrBusy`) before it reaches C, which keeps `Close`
  refused for the whole outer call. A panic in a hook is recovered at
  the C boundary and raised again when the outermost library call
  returns (a panic must not unwind C frames); `Close` forgets the
  `gogo_vm` before freeing it, so a panic from a driver's close leaves
  no dangling handle. Hooks and drivers must not block: `Run` sees its
  context only between steps. Without the tag the package holds only
  the compiler, so `go build ./...` and `go vet ./...` need no C.
- **In-process compilation.** `embed.Compile` calls the compiler
  package; since the loader reads a build root on disk (it resolves user
  packages with `os.Stat` and `os.SameFile`), `Compile` and `CompileFS`
  write the sources into a temporary root and strip its path from
  messages, which leaves the compiler unchanged. `libgogoc.a`
  (`embed/gogoc`, `gogoc.h`) is that call built with Go's c-archive
  mode, for C hosts: `gogoc_compile` (a path, or the text of one file)
  gives an image from `malloc` and the warnings or the error message.
  `tools/libgogoc.sh` prelinks the archive like `libgogo.a`, so its only
  globals are the `gogoc_*` functions; the Go runtime it carries (one per
  process, so one Go c-archive per program) is the price, which a host
  that runs only precompiled images does not pay.
- **Cost on the boards** (E12, measured against the pre-embed tree): VM
  core +644 B (`tools/vmsize.sh`), firmware +1.9 to +2.9 KB, static
  internal RAM +256 to +320 B, of which 196 B is the `Vm *` in each of
  the 49 GPIO pin slots; console output and the board smoke programs are
  unchanged.

### 5.11.1 The platform layer: driver instances and hardware layers

A board does not copy runtime code: every generic driver lives once in
`runtime/`, and the board describes its hardware to it in small tables
of functions, each with a `ctx` its hooks get first (so one set of hooks
can serve two devices, and the table can be a board's `static const`).

- **Tables are designated.** Every driver table (`PortDriver`, the
  `GPIO_DRIVER` / `INPUT_*_DRIVER` / `SCREEN_PORT_DRIVER` macros), hardware
  layer and `VmBoard` is written with designated initializers, and a
  table only grows at its end, NULL meaning absent; so a new field
  (`hw`) breaks no table, and a driver left without a hardware layer
  refuses to open.
- **Driver instances.** `PortDriver.hw` (`runtime/vm/port.h`) is the
  instance's hardware layer; the VM never reads it. A board lists
  `GPIO_DRIVER(&my_gpio)`, `INPUT_KBD_DRIVER(&my_kbd)`, ... among its
  ports, and the driver finds its table at `p->drv->hw` in every
  callback, and through the open port in the event source's polls. An
  absent device is a driver the board does not list (`port.Open` fails,
  and an image that requires it is refused).
- **GPIO** (`runtime/gpio/gpio.c`, `GpioHal`): `npins`, a bitmap of
  reserved pins, the per-pin slots (`GpioPin`, board storage: `runtime/`
  keeps no state of its own) and `config` / `write` / `read` / `release`
  (+ optional `live`). Validation, the reserved pins, the edge match and
  the single-edge bounce filter are in the runtime once; the board's
  interrupt handler (or the unix stdin reader) reads the level and calls
  `gpio_edge(hal, pin, level, now_ms)`, which pushes to the event ring
  of the VM that opened the pin and returns whether to wake it.
  `config` may lower the debounce (unix script mode: 0) and refuses a
  pin the chip cannot use in that mode. `raw_edges` turns the bounce
  filter off for a HAL whose edges are clean and may come in the same
  millisecond (the unix `--key` presses); the driver's debounce
  (`gpio_event`) still applies. `aliases`/`naliases` are the board's
  line aliases (5.4); `pins[pin].alias` still names the alias at
  `release`, for the HAL's release rule. `gpio_edge` must not overlap `release` of its pin: the ESP's
  interrupt runs on the VM's core, and a board with the interrupt on
  another core routes it to the VM's or waits out a running handler in
  `release` (gpio.h).
- **Input** (`runtime/input/input.h`): `KbdHal`, `PowerHal`, `ImuHal`,
  `IrTxHal`, `IrRxHal`, `MicHal`, `SpkHal`, one per device, each with a
  `ctx` and, where events can stop coming, an optional `live`. The
  drivers' logic (key mapping, auto-repeat, battery averaging, batching,
  streams) is unchanged; `InputState` still holds one port of each kind
  per VM.
- **Storage** (`runtime/vfs/lfs/`, `runtime/vfs/fat/`): LittleFS over a
  `BlockDev` (`read` / `prog` / `erase` / `sync` on blocks, its
  geometry), with the mount policy (first-boot format, grow in place,
  refuse a shrink or a file system larger than the device) in
  `lfs_be_mount`; FatFs over a `DiskHal` (`attach` at two speeds,
  `check`, sector `read` / `write`, `sectors`), with the lazy mount and
  remount in the backend and FatFs's disk layer as `fat_be_disk_*` for
  the board's FatFs glue. The volume state (`LfsVol`, `FatVol`) is board
  storage. `lfs_be` checks every block number and offset against the
  `BlockDev` before calling it and refuses a file system bigger than the
  device in every mount mode, so a corrupt superblock cannot reach past
  the device (raw flash, on a board without partitions); the read and
  program sizes come from the `BlockDev`. Neither backend is in gogo-sim or
  libgogo: `make test-fat` runs FatFs over a RAM disk (the vendored
  FatFs, built for the host with the Cardputer's options) and `make
  test-lfs` LittleFS over a RAM block device (the copy a firmware build
  fetches; skipped before one).
- **Mounts** (`VmMount{prefix, be, ctx}` in `VmBoard.mounts`):
  `vfs_init` mounts every entry with a backend; an entry without one
  still satisfies a requirement (unix without `--fs-root`, the embed
  layer's `/flash`, which `gogo_new` mounts itself). A volume that failed
  to come up stays listed and answers `NotMounted`.
- **Configuration** (`runtime/configsvc/`): the `\x02gogo-config`
  protocol (`gogo config`, `gogo device`, `gogo push`) once, over a
  board's `KvHal` (`get` / `set` / `rm` / `each`), its console output
  (whole lines), its `/flash` backend for push, and optional board
  requests (`scan`, `stats`, `format-flash`, and `info`, whose fields
  the board fills in a `ConfigInfo`). The board's console reader
  feeds it bytes; `configsvc_vm_get` is `sys.Config`'s lookup (no
  `wifi.` keys). The ESP's store is NVS (`config_esp.c`). The unix VM has
  no console protocol: `gogo config` edits its file directly.
- **One boot path** (`runtime/board/board_main.c`):
  `gogo_board_main(board, host, run, words, nwords, &run_rc)` does
  `vm_init` (with the VM's parameters the platform resolved,
  `BoardRun.params`, §5.5.1; NULL: the build's defaults and the config
  keys), `vm_params_apply`, `vm_boot`, `net_install`, `vfs_init`,
  `input_install` in that order and runs the VM, for the ESP firmware and
  the unix VM alike.
  The board's state (the `Vm`, `VfsState`, `InputState`, `NetState`) is
  in the `BoardRun` it fills, with hooks for its own steps (unix: the
  wall clock after `vm_init`, its own run loop for exit statuses; ESP:
  the Wi-Fi heap report before the run); `net_install` is a pointer
  there, so a build without the network links none of it. The platform
  reports a boot error its own way (unix exit statuses, the ESP console
  line and idle).
- **Linux boards: profiles as data.** A Raspberry Pi is not a firmware
  build: `gogo-server --board P` runs the program in its local mode (one
  domain) with the drivers profile P derives, its tables generated from
  the profiles in `boards/` (5.9). The local hook table (`ServerLocalPorts`,
  `runtime/server/worker.h`) gains `flash_only` (a board lists `/flash`
  only, never `/sd`) and `pump(now_ms)`, called on every loop pass of the
  domain, busy or not, before it decides whether to wait: the local
  descriptor (`poll_fd`) is read only when the domain idles, so a board
  reads its pending input in the pump too, at most once per ms (a
  domain that never idles still sees its button). `--simulate` backs the
  profile with the unix simulations (`server_local_board_sim`: gpio with
  the profile's pins, reserved lines and aliases; the screen at its
  grid; a pump that reads a terminal's `--key` presses). Local mode's
  `platform_now_ms` is absolute `CLOCK_MONOTONIC` ms, the VM's own base
  (`h_now`), because `gpio_event` subtracts the VM's `t0` from an event's
  stamp.
- **Linux board platform (`platform/linux/`).** Built into `gogo-server`
  when the compiler targets Linux (`LINUX_BOARD`, so a cross build for
  linux/arm64 counts); `gogo-server --board P` without `--simulate` then
  runs on the board's hardware (`board_local.c`). The gpio HAL
  (`gpio_linux.c`) talks to the gpiochip character device, uAPI v2, with
  no libgpiod: the header chip found by label and line count, one line
  request per open pin (the mode's bias, both edges for a watched input,
  an output's first level as an `OUTPUT_VALUES` attribute), the watched
  requests in one epoll set that is the local `poll_fd`, read by
  `readable` when the domain waits and by `pump` while it is busy. An
  event's kernel timestamp is `CLOCK_MONOTONIC`, the VM's own base, so it
  goes to `gpio_edge` as it is and debouncing measures when the edge
  happened; kernel debounce and `ACTIVE_LOW` are not used (inversion and
  debounce are the shared driver's). A `line_seqno` gap (queue overflow)
  resynchronises from the line's value. Release: a raw output becomes an
  unbiased input; an inverted output alias an input pulled to its
  inactive level (`release = "pull"`, the default) or kept driven
  (`"drive"`); EBUSY is logged with the holder. All system calls go
  through a `LinuxIo` table, so `make test-linux-board` runs the driver
  over a fake kernel (chips, requests, event queues with seqno gaps,
  epoll) and `make test-gpio-sim` against the kernel's gpio-sim. The LCD
  (`st7789_linux.c`, phase-2 console driver) holds DC, RST and the
  backlight, sends the named init table (`runtime/screen/st7789_init.h`)
  over spidev in messages of at most `bufsiz` bytes, and draws the text
  console from a render thread at most once per `frame_ms`, taking the
  dirty rows and a snapshot under a mutex and rendering outside it; at
  exit (also SIGHUP, a dropped ssh session) the panel sleeps and the
  backlight line is pulled off. The Linux build has `GOGO_MAX_SOURCES=10`
  (the board's ports and a spare), `CONSOLE_ROWS=22` (the console's dirty
  mask is 32 bits) and the CJK font embedded with `.incbin`
  (`font_blob.S`).
- **Not libgogo.** The boards do not boot through the embedding API.
  `gogo.h` is the stable surface for hosts that bring only a `gogo_host`
  and host ports; a board needs what that API hides on purpose (the
  `VmBoard` with its driver instances and mounts, the net stack's
  `NetState`, the input source, a `Vm` in static storage) and would have
  to widen it to reach them. libgogo stays dogfooded by its own tests and
  `examples/embed-c`; `gogo_board_main` is the boards' shared path
  instead.
- **Board ports: one driver API for boards and hosts.** The host-port
  layer (`runtime/embed`: `hostport.c`, `inbox.c`, `poster.c`) works on an
  `EmbedPorts` (`ports.h`): the host ports, the driver list, the post
  inbox, the state and references, a pointer to its `Vm` and to the host
  table it posts through. libgogo's `gogo_vm` begins with one; a board
  makes one too (`runtime/board/board_ports.c`), so a driver written
  against `gogo.h`'s `gogo_port_driver` runs unchanged in an embedding
  host (`gogo_register_port`), in `gogo-sim` and in the firmware. A board
  driver registers itself with `GOGO_BOARD_PORT(name, &driver, ctx)`: a
  constant pointer in a linker section (Mach-O `__DATA,gogo_bport`, ELF
  `gogo_board_port` with `__start_`/`__stop_`, ESP-IDF `.gogo_board_port`
  kept by `main/linker.lf` between `_gogo_board_ports_start`/`_end`), so
  no code runs to register it, nothing is mutable (no globals exemption)
  and no gogo file names it: the driver is a component of the product's
  (`EXTRA_COMPONENT_DIRS`, `WHOLE_ARCHIVE`), built by `gogo firmware
  -component`. A board port's name has a vendor prefix (a `.`:
  `acme.dice`), and the runtime's names never have one
  (`tests/portnames_test.go`), so a later built-in driver cannot shadow a
  third party's; the charset (letters, digits, `_`, `-`, `.`, at most 31
  bytes) is checked at boot, in `gogo_register_port` (hosts may omit the
  dot, for the names they already use, at the risk that a later minor
  reserves one: `GOGO_EEXIST` at startup, book 18.7) and by `gogo
  firmware`. A
  entry records the `GOGO_VERSION` it was compiled against
  (`gogo_board_port.api`, the field after `size`), and the board refuses
  one of another major (during 0.x, minor) with a boot line;
  `gogo_version` lives in `runtime/embed/version.c`, linked by boards
  too; `gogo-driver.json` carries `"format": 1`, and an unknown key is an
  error. A
  requirement name was always any string, so dotted names needed no
  change to the compiler or the image format. A constructor-based registry was the alternative; it is
  portable C but needs a mutable list head in `runtime/` and its order
  is the constructors' (link order), where the section is const data and
  ESP-IDF's own pattern (`esp_trace`'s encoders). The layer's own NULL
  entry keeps the section defined in every build; clang's
  AddressSanitizer is told not to pad the entries (GCC leaves sectioned
  globals alone). `gogo_board_main` registers the entries after
  `vm_init` and before `vm_boot`, in name order, so the image's
  requirements see them; a refused one (a runtime or board driver's
  name, too long, more than 8) gets a boot line, and so does every entry
  of a name two have (none is registered: the winner would be the link
  order's). With no
  entry nothing changes: no shell, no source, no driver list. The board's
  posts allocate from a host table any task may use (`BoardRun.ports_host`:
  the ESP's internal heap, not the VM arena), within a byte budget
  (`ports.postbytes`: 16 KB on the ESP, whose internal heap Wi-Fi and
  TLS share, 1 MB in `gogo-sim`, at least 1 KB; a post with no room left is
  `GOGO_EFULL`, one larger than the whole budget `GOGO_E2BIG`; libgogo's
  inbox has none, its host's memory is its own), and wake through the board's
  latched wake; an ISR does not post (a post allocates). A board's inbox
  keeps the VM alive only while a post is queued (libgogo's also while a
  name is registered), so a board program ends as before. The layer is a
  build option on the ESP32-S3 (`CONFIG_GOGO_BOARD_PORTS`, about 3.5 KB of
  flash, a fifth event source for the inbox) and always in `gogo-sim`
  (`make vm DRIVERS=...`). A `GOGO_BOARD_PORT` linked into a build
  without it fails to link (`gogo_board_ports_enabled`). A component not
  linked whole loses its entry without a link error, so two checks fail
  loudly instead: `gogo firmware -build` reads `gogo.map` for each
  component's `.gogo_board_port` input section, and the firmware compares
  the names `gogo firmware` baked into `CONFIG_GOGO_BOARD_PORT_NAMES`
  (from the json files) with those it registered, with a boot line for
  each missing one.
- **Atomics.** The VM core uses only a fence (`vm_barrier`); keep
  compare-and-swap out of it. The embed layer's post inbox and
  `embed_set_state` use `__atomic` compare-and-swap, which a Cortex-M0+
  (RP2040: no LDREX/STREX) does not have across its two cores; libgogo
  on such a chip needs a lock hook (a hardware spinlock) in place of
  those operations. Not implemented.

**What a new board writes** (an RP2040 board, say; about 600 lines and
no runtime copies):

1. A `gogo_host`: output, memory, `now_ms` (`time_us_64() / 1000`),
   `wait` / `wake` (WFE / SEV: the latched wake), `random`
   (`get_rand_32`), `config_get` (`configsvc_vm_get` over its `KvHal`).
2. A `GpioHal`: `npins` 30, the reserved bitmap (flash QSPI, the
   board's own pins), `GpioPin pins[30]` in static storage, `config` /
   `write` / `read` / `release` over the SDK, and an edge interrupt that
   calls `gpio_edge` and wakes the VM; listed as `GPIO_DRIVER(&hal)`.
3. Storage: a `BlockDev` over the flash region after the image (erase
   and program run from RAM with interrupts off, the other core parked),
   a static `LfsVol`, and at boot `lfs_be_mount`; its `VmMount{"/flash",
   &lfs_be_backend, &vol}` in the board's mounts. With an SD slot: a
   `DiskHal` over the SPI card, a static `FatVol`, FatFs's `disk_*`
   calling `fat_be_disk_*`, and `VmMount{"/sd", &fat_be_backend, &vol}`.
4. Input devices it has: one `*Hal` each and its `INPUT_*_DRIVER`.
5. A `NetIf` for the CYW43 on a Pico W (net/netif.h), optionally `TlsHw`.
6. Configuration: a `KvHal` over a flash sector, a static `ConfigSvc`,
   and a console reader that feeds it (`configsvc_feed`).
7. Its `VmBoard` (designated initializers), a `main` that maps the image
   and calls `gogo_board_main` with a static `Vm` and its states, and
   the build lines for `runtime/vm`, `runtime/board`,
   `runtime/gpio`, `runtime/vfs` (+ `lfs/`), `runtime/input`,
   `runtime/stream`, `runtime/configsvc` and `runtime/net`.

### 5.12 Versioning and stability

- **Releases** follow semantic versioning for the toolchain and firmware
  together. While at 0.x a minor release may break things, only with a
  "Breaking" section in its notes and a mechanical rewrite tool where one
  is possible; patch releases never break anything. 1.0 freezes the stable
  sets below.
- **Image format:** `major.minor` in header word 1 (§5.6). A VM runs the
  images of its major up to its own minor, and the compiler stamps the
  lowest minor a program needs. A new builtin, opcode, reserved type or
  appended int field (0 the default) is a minor; a term-encoding change, a
  change in opcode or builtin semantics, or a reserved field reordered or
  removed is a major (a deprecated field is renamed `_`, never removed).
  Language phases still to come are planned so that at most one more major
  is needed. Release notes state "firmware X runs images of format M.0 to
  M.m; compiler Y emits M.k"; `gogo version` and the boot banner print the
  format.
- **Requirements** are names (§5.4.4), so a new driver needs no format
  change: an image that names it is simply refused by a firmware without
  it.
- **C ABI** (`runtime/include/gogo.h`): within an ABI version functions
  keep their signatures and meaning and new ones are additive; the structs
  a host fills (`gogo_host`, `gogo_config`) carry a leading `size`, set by
  their `GOGO_*_INIT`, and grow only at the end: the library reads the
  fields it knows, an older struct's missing fields take their defaults,
  and a newer one's extra fields are ignored, so a field may be appended
  only if its 0 keeps the old behaviour; a size below the v0.2 struct's
  or not a multiple of 4, and a nonzero reserved word, are refused
  (`GOGO_EINVAL`), so no size ends inside a 4-byte word and the reserved
  words stay free to use; no struct ends in padding (`gogo_config` ends
  in a reserved word; `runtime/embed/version.c` asserts it for every
  sized struct, on 64 and 32 bits), so an appended field never lands in
  bytes an older host left uninitialized; in the structs the library fills
  (`gogo_stats`, `gogo_image_info`) it writes back in `size` how much it
  filled, and every field within that is written, 0 on an error; anything marked experimental is
  outside these guarantees (`GOGO_EXPERIMENTAL` on the declaration, a
  macro that is empty unless the host makes it a deprecation; the book's
  18.14 has the table: `grant`, `fs_root`, `fs_quota`, the VM
  parameters appended after v0.2, the code-load flag (the `flags` field
  itself is stable), stats, image inspection, `gogo_run_thread`; the
  driver API, host and board ports, lost the mark in v0.3, and the one
  change a minor may bring a driver is a new reserved, undotted, port
  name);
  `gogo.h` is C99 without threads and `gogo_posix.h` adds the POSIX host
  and `gogo_run_thread` (a split of the headers only: the prelinked
  `libgogo.a` still needs pthreads, `getentropy`, `clock_gettime` and the
  `*at` file calls); `libgogo.a` exports only `GOGO_API` symbols,
  the reviewed list in `runtime/include/libgogo.syms`
  (`tools/libsyms.sh`). `gogo_version()` gives the library's version and
  `gogo_image_format()` the image formats it loads; `gogo_image_info_get`
  and `gogo_image_requires` read an image's format and requirement names
  without a VM. The API's error
  results are the shared error codes negated (`GOGO_EINVAL` is
  `-GOGO_E_BADARG`), so one table describes them (`gogo_strerror`); only
  `GOGO_ESTATE` (-36) is the API's own, from the range 36..99 that is
  never a shared code.
- **Library API:** stable at v0.2: `actor`, `bytes`, `port` (its generic
  part), `fs`, `sys`, `strings`, `strconv`, `kv`. Experimental: `net`,
  `http`, `dns`, `dhcp`, `sntp`, `code`, `supervisor`, `imu`, `ir`,
  `audio`, `sound`, `wav`, `imulog`, `ringlog`, `irproto`, `json`. A deprecated
  name stays for one minor release with a compiler warning.

### 5.13 Distributed actors (`gogo/node`, the `node` port)

**Topology (step one): a star.** Boards connect over TCP to one server
node, a host VM with real sockets (`gogo-sim --host-net`, or `GOGO_NET=host`:
`platform/unix/hostnet.c` gives the `tcp` and `tcp_listen` ports on POSIX
sockets, with the MCU stack's messages; listening binds every interface,
connections go anywhere, each with the kernel's keepalive at the MCU
stack's timings (`GOGO_NET_KEEPALIVE_*`, `platform/unix/sockopts.c`)
where the system has the per-socket options, though a socket that is not
polled (paused, or read to its end with nothing to write) reports the
failure only once it is polled again, and a full mailbox keeps the
connection (the kernel's window closes); `netif`, `udp` and `tls` stay
on the simulated stack). The server relays board-to-board frames. `actor.Send`,
`Call`/`Reply`, `Monitor`, `Link` and `Kill` work on remote PIDs.

**Remote PIDs are proxies.** PID slots from `DIST_SLOT_BASE` (0xF000) up
to the port PIDs (`vm->port_base`; `vm_dist_of`) name entries of the VM's proxy
table `{node id, the PID on its node, generation, last use}`
(`runtime/dist/`). The table interns, so `==` is exact; an entry is freed
(generation bumped, so its terms name nothing) when its node goes, when
a message is sent to it after its actor exited (its node answers that
sender only with GONE, passed on by the server to that node only: an
exit costs nothing, one GONE per node that still uses the PID), or when
the full table needs a slot (the least recently used entry that no link
or monitor names; doors too, made again on demand). A local PID that comes
back is the local term again. `println` shows `<pid N@node>`. A VM that
opens a node link keeps its actor table below 0xF000: `vm.max_actors`
stops at 61440 on gogo-sim and boards (the open would fail otherwise; the
embed API's `max_actors` bound, 65520, is unchanged: libgogo has no node
port).

**The core's part** (`VmDist`, `runtime/vm/actor.h`; NULL until the first
node link opens, and in builds without `runtime/dist`): a PID that names
no local actor and is a proxy (`vm_dist_of`) goes to a hook in
`msg_send` and `msg_send_reply` (one function, `send_to`), `B_CALL`,
`sig_monitor`, `sig_demonitor`, `sig_link`, `sig_unlink`, `sig_kill` and
`println`; `actor_exit` calls the `exited` hook; `B_SEND_AFTER` to a
proxy is `R_BAD_MSG`. A Call to a proxy with no route fails at once
(`h_send` returns 1: `B_CALL`'s `ok` is false, `B_CALL_ERR`'s code
`GOGO_E_NOCONNECTION` for a PID in the remote range, `GOGO_E_NOPROC` for
a local one); a reply block flagged `MSG_FAILED` ends a Call the same
way (`msg_take_reply` returns 2: `GOGO_E_NOCONNECTION`). The core keeps no
entries for remote peers. Cost, with the growable port table and the
per-VM caps: +449 B of VM core (tools/vmsize.sh, linked: 35943 -> 36392).

**The `node` port** (`runtime/dist/dist.c`, outside the core, 12.1 KB linked
of code with `hmac.c`): one port per link, opened by `gogo/node` with
`net.NodeLink{Self, Peer, Relay, Agent, Name, Key, Conn, Hello}` (reserved type 47,
format 15.5) once its handshake succeeded. Its owner (the link actor)
feeds it the peer's bytes as `port.Out`; it emits every frame for the
peer as one `port.Chunk`, and `net.NodeEvent{From, Kind, Node, Agent,
Name}` (48): `NodeUp` when it opens and, on a board, for every board the
server reports (NODEUP), with no door: the owner asks for a node's door
when it needs one (`NodeDoor`, sent to the port and answered with the
door, made on demand); `NodeDown` when the server reports a node gone
(NODEDOWN); `NodeCarried` (the carrier, below). The driver holds the frame MACs, the
codec, the proxy table, the export table, the remote links and monitors
("watches"), the Calls in flight, the relay and the frame reassembly.
The tables are sized by the VM's link cap *L* (`vm->max_links`: config
`node.max_links`, `gogo-sim --max-links`, `gogo_config.max_links`; 8 on a
board, 512 on a host): 48 + 2*L* proxies (and at most `port_base -
DIST_SLOT_BASE`, the slots between 0xF000 and the port PIDs), 48 + 2*L*
exports, 16 + 2*L* watches, 8 + *L* Calls, about 96 bytes per unit of *L*
on 32-bit, allocated from the VM's allocator at the first open and kept
for the VM's life; a Link (its MAC key state, ~300 bytes) is allocated
when first used and reused. A full Calls table makes a new remote Call
fail at once (it could not fail at once on node loss otherwise). A full
proxy table evicts the least recently used proxy no watch names (u16
use clock: after 65536 uses an old entry may look new, which only
changes the victim).

**Ports and the carrier.** The port table grows in chunks of 16 that
never move, up to the VM's cap (`vm_set_max_ports`, before the first
open: config `vm.max_ports`, `gogo-sim --max-ports`,
`gogo_config.max_ports`; 16 on a board, 1024 on a host, at most
`PORT_MAX_CEILING` 2048). Port PIDs take the top slots (`port_base =
0x10000 - cap`), remote PIDs the slots from 0xF000 below them, actors
the rest (`table_cap` must stay at or under 0xF000 for a node to open).
A board whose stream ports can hand over their connection offers a
`DistCarrier` (`VmBoard.dist_carrier`; host sockets under
`--host-net`): `net.NodeLink.Conn` names the link's tcp port, the node
port takes its socket and closes it, and reads and writes it itself, so
a link costs one port. `NodeLink.Hello` is sent first as it is (the
server's welcome). The node port tells its owner `NodeCarried` after the
Chunks the tcp port had already delivered, and reads nothing until the
owner, having forwarded those, sends `net.Resume`. The MCU stack has no
carrier: there the link actor pumps the tcp port's Chunks into the node
port as before (two ports per link). Routing: the link whose peer is the
destination, else the link opened with `Relay` (a board's link to the
server).

**Wire format.** Frames are `u16 length` (little-endian, at most
`DIST_FRAME_MAX`, 4096 bytes in all) + `u32 number` + `u8 type, u8 flags,
u16 dst node, u16 src node` + fields + a 16-byte MAC: HMAC-SHA-256 under
the link's session key over the number, the sender's id on the link (the
hop's, never the header's src) and the body (`runtime/dist/hmac.c`). Each
side numbers its frames from 1 up; the receiver accepts any number above
the last one it accepted (including gaps from older senders), while a
replayed or reordered frame is refused (counted as bad, the link stays).
A sender that has used 0xFFFFFFFE retires the link locally on its next
send, before assigning another number. Retirement disables routing at
once and schedules the link owner's exit; it does not depend on delivery
of a terminal frame. The receiver still closes on 0xFFFFFFFF from an
older peer. Reconnection handshakes with a new key; the counter never
wraps or resets within a session. A wrong MAC ends the link. Frames:
SEND (u32 dst PID, 0 = the door; term), REPLY (u32 dst PID, u64 Ref
serial; term), LINK/UNLINK (u32 from, u32 to), EXIT and KILL (from, to,
u32 code), MONITOR/DEMONITOR (u32 watcher, u32 target, u64 serial), DOWN
(watcher, target, serial, code), NODEDOWN (u16 node), NODEUP (u16 node,
name), GONE (u32 PID). Terms are a tag byte and a payload (LEB128 varints,
ints zigzag): nil, false, true, int, boxed int64, string, `Bytes`,
`[]byte`, slice of terms, nil slice, reserved struct (type id, field
count, fields), PID (node id, that node's term), zero PID, Ref (node id,
48-bit serial), zero Ref, empty string, empty `Bytes`, a module's own
struct (field count, qualified type name, fields; 0x11), the same with
its shape hash first (0x12), float32 (0x13, its 4 bytes) and float64
(0x14, its 8 bytes). Tags 0x15..0x3F are kept for later term kinds. Node ids are global (the server assigns them, 1 itself, a fresh
one per connection), so relayed frames keep their src and dst; the
server checks the MAC of each hop and makes a new one for the next.

**What crosses (strict).** The table above. A reserved struct must have
exactly this VM's field count for its id. An own struct is matched in
the receiving actor's module by qualified name, field count and shape: in
a program that imports `gogo/node` (only), the compiler stores a shape hash (FNV-1a over the fields' kinds) in one word
after the bytes of the type's name constant, which a VM reads by its
length and never sees, so no format change; a mismatch drops the message.
An interface box of a named non-struct type (`STRUCT_BOX`, 15.6) crosses
as an own struct; the receiver's row gives it its own box flag, so a 15.5
and a 15.6 image exchange them. Pointers' targets and maps (types with
`STRUCT_MUT`), closures,
`bytes.Buffer`, port PIDs, nesting deeper than 16 and frames over 4 KB
crash the sender with `R_BAD_MSG`, as at a module boundary; a stale module
value is `R_BAD_CODE`. The encoding is a tree: sharing inside one message
is not kept, and a cycle fails at depth 16. A Ref decodes as `node << 48 |
serial`; a peer may not send this node's own Refs (they could forge a
reply or a `DownMsg`). Decoding validates every length, tag, varint width
and field count before it allocates, and refuses a term that would take
more than two heap words per byte of its encoding (nested empty slices
expand twelvefold): it builds only well-formed terms (no handles, no const
refs, own types only of the receiver's module).

**Delivery.** At most once, in order per pair of actors (one TCP stream
per hop, FIFO mailboxes, synchronous decode into the receiver's mailbox).
Unlike a local send, a remote message over the receiver's quota is
dropped, never the receiver killed. Dropped (counted in `DistStats`): a
stale proxy, a full proxy or export table, an undecodable or unmatched
term, a destination that is not exported or dead. Failure to allocate or
enqueue an outgoing frame, a full 8 KB pump queue (256 KB for a host
carrier), a refused TCP Out or a carrier write failure ends that link.
Its route is disabled immediately when the codec detects failure; port
cleanup is deferred through the owner's pending exit to avoid recursive
close callbacks. A partly written frame can therefore never be followed
by another frame on the same session. The link actor paces frames into
`port.Out`s of up to 1400 bytes with TCP's `Done`s (two in flight).

Termination notifications are fail-stop under local memory pressure:
if a Down, trapped Exit, failed Call or Closed notification cannot be
allocated, its local recipient is marked for OutOfMemory exit. If a
Closed cannot fit the owner mailbox, the owner exits with NoConnection.
Thus exhaustion may take down the watcher itself; it cannot leave it
silently waiting after the corresponding watch/Call record is removed.

**Links, monitors, Kill.** A watch is `{kind, local actor, node, peer,
serial}`: MON_OUT (a local actor monitors a proxy), MON_IN (a remote
watcher monitors a local actor), LINK. Exits send DOWN or EXIT with the
code (remote reasons carry no function name); `Demonitor`/`Unlink` send
DEMONITOR/UNLINK; `Kill` sends KILL, which the target node applies as
`sig_kill` does, to an exported actor only, never to its door (nor LINK:
the door traps exits, and the agent monitors it rather than linking). EXIT and
DOWN are accepted only for a matching watch, LINK/MONITOR/KILL only for an
exported target. A remote link's exit signal reaches a trapping actor as
an `ExitMsg` whatever its code, as the VM's own link signals. When a link
closes every node routed through it is gone: MON_OUT entries deliver
`DownMsg{NoConnection}` (`actor.NoConnection`, 11), LINK entries an exit
signal `NoConnection`, the Calls in flight to it get a failed reply, the
node's proxies are freed, and the server sends NODEDOWN to its other
links. Monitoring or linking a proxy with no route (or with the watch
table full) answers at once with `NoConnection`. Remote notes are
allocated when they fire (local links reserve theirs in advance).

**`gogo/node`.** Two actors per node. The agent (locally registered
`node`, its PID never sent anywhere) holds the node table, the exported
names and the subscribers, and serves this package's calls; on the server
also id assignment. The door (`NodeLink.Agent`, a node's zero PID)
answers peers' `whereisReq` Calls only, asking the agent. Node news comes
from the links (`NodeEvent`, made in C), never from peers' messages. A
link actor per connection runs the handshake, then pumps.
`actor.Register` names are never visible remotely. The link actors and
the listener monitor the agent (a monitor is charged to its watcher, so
the agent pays nothing per board for it): if the agent dies they end,
their ports close, and when a VM's last node port closes
the driver forgets its exports, door and id, so the next `Listen` or
`Connect` (a new agent) starts a fresh node.

**Handshake and security.** A shared token (config `node.token`, or
`Options.Token`; none: no Listen or Connect). The server sends a 16-byte
nonce Ns; the client answers with its nonce Nc, its name and
HMAC-SHA-256(token, "gogo-node-c" Ns Nc name); the server checks it,
assigns the id, opens the node port, and only then answers with HMAC(token,
"gogo-node-s" Nc Ns ids serverName name), or rejects and closes. Both
derive the session key HMAC(token, "gogo-node-k" Ns Nc ids serverName
clientName). At most *L* / 32 connections (at least 2, at most 64: 16 on
a host, 2 on a board) may be in their handshake on a server; the listener
answers more with busy (0x44, version), shuts them down and closes them
once that went out (or after 500 ms; past as many again it closes at
once), and a handshake ends after 5 s. The board's `Connect` returns
`errors.Busy` for busy or a close before the challenge, so a caller can
tell it from a rejected token (`Refused`) and retry with backoff. The
library learns *L* from the platform's config key `"\x00links"` (gogo-sim:
the resolved `vm->max_links`; like `"\x00args"`, not settable), else
`node.max_links`, else 8. SHA-256
is written in the subset (`lib/node/sha.gg`) for the handshake and in C
(`runtime/dist/hmac.c`) for the frames. A peer reaches the door and the
PIDs this node gave out (to any peer); the server enforces src == the
link's peer on frames from boards. All token holders are trusted alike.
The links are not encrypted: readable on the path, but not changeable.

**Topology C (direction).** Direct LAN links between boards, the server as
directory and fallback relay: NODEUP gains a board's address; a board
dials the other board's `tcp_listen`, runs the same handshake with the ids
the server gave, and opens a second `node` port with `Peer` set and `Relay`
0. Routing already prefers a direct link and falls back to the relay; ids,
wire PIDs and Refs are already global. Two changes will be needed:
`n_close` must not fire monitors when a direct link closes while the
relay still routes to that node (only a NODEDOWN from the server means
the node is gone), and exact per-pair order across a switch from relay
to direct would need a FENCE frame (a new frame type, announced by the
protocol version in the handshake).

### 5.14 Server runtime: fixed shards and peers

A server runs gogo on many cores and talks to other servers directly
(book chapter 24, reference [peer-runtime.md](peer-runtime.md), guide
[runtime/server/PEER_SERVER.md](../runtime/server/PEER_SERVER.md)). It
is experimental and host-only: nothing in `runtime/server/` or
`runtime/dist/peer/` is linked into the firmware; the VM core gained
only the wide-identity hooks (`runtime/vm/wide.c`, +360 bytes in the
firmware's VM core).

**Fixed shards.** A server process runs 1..32 *domains*. A domain is one
ordinary VM owned by one OS thread (`gogo-dN`): only that thread
touches its actors, heaps, mailboxes, timers, ports and codec. Actors
never migrate and `actor.Spawn` creates in the caller's domain; another
domain is reached only by messages, which the sender's thread encodes
into a host buffer and the receiver's thread decodes (the dist codec's
value rules, frames of at most 4096 bytes), with no socket between
domains of one process. I/O threads own the sockets, TLS or HMAC,
framing and wire credit: one (`gogo-io`) by default, or K *shards* with
`--io-threads K` (below); a bounded pool (`gogo-blocking`) runs host calls
that block (`getaddrinfo` for `gogo/resolve`).
Background threads never touch a VM heap: cross-thread work is bounded
host buffers tagged with full incarnation/generation tokens, checked by
the owner before delivery.

The alternative, one VM whose actors run on several threads, was
rejected: the allocator, per-actor GC, the off-heap `Bytes` table,
modules, timers, ports and PID reuse are single-owner structures, and
making them concurrent would cost locks or atomics in every build,
boards included. Fixed shards keep the VM unchanged, at the price of
explicit placement (factories, `peer.Create`) and encoded messages
between domains; one actor never runs faster than one core.

**Identity.** Server images are built for target host, plain `gogo
build` (requirement `wide_identity`, image format 15.9). A wide PID is a
heap value naming PeerID (persistent, 128 bits) and PeerBoot (random per
process start), DomainID and DomainBoot (incremented on every domain
restart), and ActorID (`incarnation << 16 | slot`, 48-bit incarnations
that retire instead of wrapping). There are no proxy or origin tables,
so a PID of an earlier boot or incarnation can never reach a later one.
The compact identity of boards and the v1 star stays as it is; the two
profiles never share a session (`PEER_PROFILE`).

**Transport (peer v2).** One authenticated TCP connection per pair of
processes carries all their domains (lower PeerID dials; HMAC with a
shared key, or mutual TLS 1.3 with the PeerID in the certificate). A
domain is announced with DOMAIN_UP/DOWN; data needs wire credit
reserved in the receiving domain's inbox, so kernel buffers hold at most
the outstanding credit. Delivery is at most once and in order per pair,
never replayed. Sends never block: a queue that cannot take a frame
fences that connection or local domain pair (fail-close), and its Calls
and watches fail with `NoConnection`. Every host buffer is charged to a
budget tree (`--limit`) before allocation.

**Shared route state.** No lock is shared per message between domains
(scaling phase 2); the only locks a message takes are the destination
inbox's. Ownership:

| state | written by | read per message by | protection |
|---|---|---|---|
| route word: generation, active, fenced, retiring | the I/O shard of the route's connection (local pairs: shard 0), or a worker that fences, under the bridge mutex | sending and draining workers, the I/O shards | one atomic per route slot |
| connection word: generation, fenced | the same | the same | one atomic per connection; one store fences all its routes |
| endpoint word: the domain's boot while online | that domain's worker, under the mutex | workers sending to it | one atomic per domain |
| pending counts per route and per inbox | senders (charged before the check), consumers | cleanup | atomics |
| route values, the event journal, names, statistics | transitions, under the mutex | route installs, status ports | the bridge mutex (rare) |
| wire credit and flow tables | the I/O shard of the connection | that shard | single owner |

Words are seq_cst and stored before the UP, DOWN or CHANGED event of the
transition, so a program that saw DOWN cannot send on that connection.
A route slot is reused only after every domain has removed the route and
marked it cleaned. The protocol has a model check over all interleavings
and white-box ordering tests
([record](plans/2026-12-02-server-scaling.md#phase-2-the-bridge-split)).

**I/O shards** (scaling phase 3). With `--io-threads K`, each shard is a
whole peer network for the connections it owns, on its own thread: a
connection belongs to one shard from its first byte (shard 0's listener
hands each accepted socket over before reading it; a dialed peer belongs
to the shard its slot maps to), and nothing is handed over later, so one
peer's traffic stays on one core. Peer-keyed state (session leases,
candidates, identity diagnostics, membership, the handshake count) is
shared under a control lock that shards take at handshakes and failures,
not per frame; a lease is read without it only by the session holding
it. A worker queues a remote frame on the TX queue of the route's shard,
and the I/O side checks a route by its words, without the bridge mutex.
Peer p's routes keep the slots [64p, 64p+64), with generations shared
across shards, so a peer that reconnects on another shard reuses its
slots safely. Each shard's queues get the full budget limits under a
parent with the total. Shard 0 also runs discovery, diagnostics, local
pairs and the drain deadline
([record](plans/2026-12-02-server-scaling.md#phase-3-io-shards)).

**Lifecycle.** Stop and rebuild run a cooperative application drain
(stages, one deadline), then tear the VM down without running actor
code; a rebuilt domain is a new DomainBoot with empty names and
readiness, and nothing is replayed into it.

The design and its measurements are recorded in
[plans/2026-11-29-peer-runtime-design.md](plans/2026-11-29-peer-runtime-design.md)
and the `plans/2026-11-29-peer-*` and `plans/2026-11-30-peer-*` records.
`gogo-server --star` (the same workers with compact images and v1 networking,
no cross-domain PIDs) hosts the star of §5.13.

## 6. Status and roadmap

**Done:** actors and the VM (links, monitors, timers, `Call`, names,
supervisors, per-actor limits, strings, slices and `Bytes`); networking
(Ethernet to TCP, DHCP, DNS, the HTTP client and server, Wi-Fi and
`gogo config`); storage (`/flash`, `/sd`, `kv`, `ringlog`); input
(keyboard and battery); hot loading; optional firmware features; IMU and
infrared; audio; the wall clock and SNTP; HTTPS; the text screen
(`screen` port, `gogo/tui`); image format 15 with append-only reserved
types and named requirements (§5.6); one stream protocol for every byte
port with `port.Closed` and `From`; embed mode phase 1 (`libgogo`,
§5.11) and the Go binding with in-process compilation (`gogotools/embed`,
`libgogoc`); user packages with a `GOGOPATH` search and `#!` scripts; the
first language additions (expression `switch`, labels, `range` over int,
variadic functions, methods with value receivers, embedded fields,
arrays, static `defer`); floating point (`float32`, `float64`,
`gogo/math`, `strconv.FormatFloat` / `ParseFloat`; image format 15.2);
sized integers (`int8` .. `uint64`, `strconv.FormatUint` / `ParseUint` /
`ParseInt`; image format 15.3); `panic`, type assertions, interfaces and
`error`, `==` on structs, arrays and interfaces, and the library's Go
signatures (image format 15.4); pointers and pointer receivers, closures
that share what they capture, read-only package-level variables, maps
and `gogo/fmt`, which complete the language plan (image format 15.6);
distributed actors for boards (`gogo/node`, the star of §5.13); an
experimental server runtime of fixed VM shards that connect as peers
(§5.14).

**Next, in order:**
1. **API v0.2:** shared error codes, a versioned C ABI (`size`-first
   structs, a poster handle), CLI exit codes and commands, and a platform
   layer (driver instances with hardware hooks, portable LittleFS/FAT)
   that makes new boards cheap.
2. **Distributed actors:** direct LAN links between boards (the star
   and `gogo/node` are done, §5.13); hardening the server peer runtime
   (§5.14) from experimental.
3. **Hardware:** a `usb` port (the serial stream and connect events), the
   Arduino Nano ESP32, RP2040 boards, the BLE central role (the
   peripheral, `gogo/ble`, is done).
4. **Embedding bindings:** Rust, iOS and Android (Go is done).

Not planned: a JIT; USB device classes (HID, mass storage).

## 7. Design decisions

1. Built-in packages and libraries live under the `gogo/` import path and
   never pose as Go standard library paths.
2. `int` is always 32 bits, type-checked as 32 bits at compile time; run
   time overflow wraps.
3. Zero-copy large data goes only through `bytes.Buffer.Freeze()` ->
   `bytes.Bytes`.
4. Message copies preserve sharing and cycles; PIDs, Refs, ports and
   frozen `Bytes` pass as they are; closures can be sent.
5. Queued messages count against the receiver's limit, and a receiver
   over its limit exits; when the whole machine runs out of memory the
   allocating actor is killed, and the VM keeps an emergency reserve.
6. Exit reasons are integer codes plus a function name
   (`actor.Reason`), not error values.
7. Tests are mainly golden outputs, and example output depends only on
   the causal order of messages.
8. Per-actor budget: control block 48 bytes, initial heap and stack
   about 96 bytes, extra record on demand; idle target 160 bytes, hard
   limit 256 bytes on 32-bit, checked by a test.
9. Dependencies: the VM is plain C99 on libc and POSIX (board platform
   layers may use the chip SDK; TLS uses mbedTLS), built with a Makefile
   on Unix, with its own test framework; the compiler is Go with only the
   standard library.
