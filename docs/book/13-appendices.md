# 13. Appendices

## A. Library quick reference

The authoritative definitions are the package sources in the gogo tree,
one directory per package under `lib/` (`lib/actor/`, `lib/port/`,
`lib/bytes/`, `lib/net/` for `gogo/net`, and so on; `lib/README.md` lists
them all); their comments give every detail.

### gogo/actor

```go
type PID struct{ /* opaque; comparable */ }
type Ref struct{ /* opaque; comparable */ }
type Reason struct{ Code int; Func string }
type Options struct{ MaxMemory int }          // bytes; 0 = platform default
type ProcInfo struct{ Memory int }
type ExitMsg struct{ From PID; Reason Reason }
type DownMsg struct{ Ref Ref; From PID; Reason Reason }
type Request struct{ From PID; Ref Ref; Body any }

var NoPID PID   // the zero PID, also actor.PID{}: names no actor (read-only)

func Spawn(f func()) PID
func SpawnLink(f func()) PID
func SpawnOpt(f func(), opts Options) PID
func Self() PID
func Send(to PID, msg any)
func Receive() any
func ReceiveTimeout(ms int) (msg any, ok bool)
func Call(to PID, req any, timeoutMs int) (reply any, err error) // Timeout, NoProc, NoConnection
func Reply(req Request, reply any)
func Link(p PID)
func Unlink(p PID)
func Monitor(p PID) Ref
func Demonitor(r Ref)
func TrapExit(on bool)
func Exit(code int)
func Kill(p PID, code int)
func MakeRef() Ref
func Register(name string, p PID) error   // NoProc (p not alive), Exists (name taken)
func Whereis(name string) (PID, bool)     // a local table lookup: ok, no error
func Unregister(name string)
func SendAfter(to PID, msg any, ms int) Ref
func CancelTimer(r Ref) bool
func Sleep(ms int)
func Now() int64
func Info(p PID) ProcInfo
func Limit(p PID) int             // p's memory limit in bytes (image format 15.8)
func Fail(code errors.Code) int   // the exit reason Failed + int(code)
```

### gogo/supervisor

```go
const (Permanent = 0; Transient = 1)
type Spec struct{ Restart, MaxRestarts, PeriodMs int }
func Supervise(child func(), spec Spec) actor.PID
func SuperviseModule(m code.Module, entry string, arg any, spec Spec) actor.PID
type Upgrade struct{ Module code.Module }     // actor.Call(sup, Upgrade{m}, ms): 0 is ok
```

### gogo/code

```go
type Module struct{ H int; missing string }   // H == 0: none
type Err int                                  // OK, BadImage, Unsupported, NoMemory, NotFound, BadArg, TooMany, BadVersion

func Load(b bytes.Bytes) (Module, Err)
func Spawn(m Module, entry string, arg any) (actor.PID, Err)
func SpawnLink(m Module, entry string, arg any) (actor.PID, Err)
func SpawnOpt(m Module, entry string, arg any, opts actor.Options) (actor.PID, Err)
func Hold(m Module) Err
func Release(m Module)
func Missing(m Module) string                 // after Unsupported: the missing driver or mount
func MemUsed() int
```

Chapter 14 describes them.

### gogo/port

```go
// the stream protocol of every byte port (tcp, tls, imu, ir, mic, speaker, screen)
type Chunk struct{ From actor.PID; Seq, TimeMs, Dropped int; Data bytes.Bytes }  // event: input
type Out struct{ Data bytes.Bytes }                 // command: send Data (2 in flight)
type Done struct{ From actor.PID; Seq int }         // event: an Out finished (Seq -1: not sent)
type Closed struct{ From actor.PID; Reason int }    // event: the port ended by itself
// embed mode
type Host struct{ Arg int; Data bytes.Bytes }                  // cfg of a host-defined port
type Post struct{ From actor.PID; Kind int; Data bytes.Bytes }  // a message from the embedding host

func Open(driver string, cfg any) (p actor.PID, err error)
func Close(p actor.PID)
func Handoff(p actor.PID, to actor.PID) (ok bool)
```

### gogo/gpio

```go
type Config struct{ Pin, Mode, Edge, DebounceMs int }  // cfg of "gpio"
type Write struct{ Value int }                         // command
type Edge struct{ Pin, Value int }                     // event
const (Input = 0; InputPullUp = 1; InputPullDown = 2; Output = 3)
const (None = 0; Rising = 1; Falling = 2; Both = 3)
```

### gogo/errors

```go
type Code int   // OK (0), a shared code (1..35), or a package's own (>= 100)
const (OK = 0; NotFound = 1; Exists = 2; NoMemory = 3; TooMany = 4; Busy = 5; BadArg = 6;
	Closed = 7; IO = 8; Timeout = 9; Unsupported = 10; NoSpace = 11; BadPath = 12; IsDir = 13;
	NotDir = 14; NotEmpty = 15; NotMounted = 16; BadImage = 17; Refused = 18; Reset = 19;
	NoRoute = 20; BadCert = 21; NoTime = 22; TLS = 23; Overflow = 24; BadURL = 25;
	BadFormat = 26; BadVersion = 27; NoProc = 28; NoConnection = 29)
```

Appendix C lists who uses which. `gogo/http`'s `Upload` and
`ClientUpload` and `gogo/sound`'s `Recorded.Err` and `Played.Err` are
`errors.Code`.

### gogo/bytes

```go
func NewBuffer(capacity int) Buffer
func FromString(s string) Bytes
func FromSlice(p []byte) Bytes

func (b Buffer) WriteString(s string)
func (b Buffer) Write(p []byte)
func (b Buffer) WriteByte(c byte)
func (b Buffer) WriteBytes(x Bytes)
func (b Buffer) Len() int
func (b Buffer) Freeze() Bytes

func (x Bytes) Len() int
func (x Bytes) At(i int) byte
func (x Bytes) Slice(lo, hi int) Bytes
func (x Bytes) String() string
func (x Bytes) Equal(y Bytes) bool
func (x Bytes) CopyTo(p []byte) int
```

(These are the only methods in the subset: the compiler turns them into
VM builtins.)

### gogo/strings and gogo/strconv

```go
func strings.Index(s, sub string) int
func strings.IndexByte(s string, c byte) int
func strings.Cut(s, sep string) (before, after string, found bool)
func strings.HasPrefix(s, prefix string) bool
func strings.HasSuffix(s, suffix string) bool
func strings.TrimSpace(s string) string          // ASCII white space
func strings.ToLower(s string) string            // ASCII letters
func strings.EqualFold(s, t string) bool         // ASCII letters
func strings.Split(s, sep string) []string       // sep "" splits into bytes

func strconv.Itoa(i int) string
func strconv.Atoi(s string) (n int, err error) // errors.BadFormat, errors.Overflow (n clamped)
func strconv.FormatInt64(i int64, base int) string        // "" for a bad base
func strconv.ParseInt64(s string, base int) (n int64, ok bool) // no base 0, no _
func strconv.FormatUint(i uint64, base int) string          // "" for a bad base
func strconv.ParseUint(s string, base, bitSize int) (n uint64, err error) // bitSize 0: 32
func strconv.ParseInt(s string, base, bitSize int) (n int64, err error)   // bitSize 0: 32
```

### gogo/json

```go
type json.Kind int // KindInvalid, KindNull, KindBool, KindNumber, KindString, KindArray, KindObject
const json.MaxDepth = 64
func json.Parse(data bytes.Bytes) (Value, error)  // errors.BadFormat, errors.Overflow (depth)
func json.ParseString(s string) (Value, error)
func json.Get(data bytes.Bytes, path ...any) (Value, error) // Parse, then Value.Get
func (v Value) Get(path ...any) (Value, error)    // string: member, int: index; errors.NotFound
func (v Value) Key(name string) (Value, error)
func (v Value) Index(n int) (Value, error)
func (v Value) Elems(f func(i int, e Value) bool)
func (v Value) Members(f func(name string, m Value) bool)
func (v Value) Len() int
func (v Value) Kind() Kind
func (v Value) IsNull() bool
func (v Value) Str() (string, error)               // unescaped
func (v Value) Int() (int, error)                  // 0, errors.Overflow past 32 bits
func (v Value) Int64() (int64, error)
func (v Value) Bool() (bool, error)
func (v Value) Raw() string                        // the value's JSON text

type json.Field struct{ Name string; Value any }
type json.Object struct{ Fields []Field }
type json.Array struct{ Elems []any }
func json.Obj(fields ...Field) Object
func (o Object) With(name string, v any) Object
func json.Arr(elems ...any) Array
func (a Array) Append(v any) Array
func json.Encode(v any) (bytes.Bytes, error)       // nil, bool, int, int64, string, bytes.Bytes, Value, Object, Array
func json.Quote(s string) string
func json.NewWriter(capacity int) *Writer
func (w *Writer) BeginObject() / EndObject() / BeginArray() / EndArray()
func (w *Writer) Key(name string)
func (w *Writer) Str(s string) / Int(n int) / Int64(n int64) / Bool(b bool) / Null() / Raw(text string)
func (w *Writer) Value(v any)
func (w *Writer) Len() int
func (w *Writer) Bytes() (bytes.Bytes, error)      // BadArg on misuse, Overflow past MaxDepth, BadFormat if incomplete
```

### gogo/kbd and gogo/power

```go
type kbd.Config struct{ RepeatDelayMs, RepeatMs int }
type kbd.Key struct{ Code, Char, Mods int; Down bool }
const (kbd.ModCtrl = 1; ModShift = 2; ModAlt = 4; ModOpt = 8; ModFn = 16)
// key codes: Enter 0x28, Esc 0x29, Backspace 0x2A, Tab 0x2B, Space 0x2C,
// F1..F12 0x3A..0x45, Delete 0x4C, Right 0x4F, Left 0x50, Down 0x51,
// Up 0x52, LeftCtrl 0xE0, LeftShift 0xE1, LeftAlt 0xE2, Opt 0xE3, Fn 0xF0

type power.Config struct{ PeriodMs int }
type power.Battery struct{ MilliVolts, Pct, Charging, External int }
type power.Read struct{}
```

### gogo/fs, gogo/kv, gogo/ringlog, gogo/journal

```go
type fs.File actor.PID
type fs.Err = errors.Code
type fs.Info struct{ Size int; IsDir bool }
type fs.Space struct{ Used, Total int }
const (fs.Read = 0; fs.Write = 1; fs.Append = 2)

func fs.Open(path string, mode int) (File, Err)
func (f File) Read(max int) (bytes.Bytes, Err)
func (f File) Write(data any) Err   // string, bytes.Bytes or []byte
func (f File) WriteAt(off int, data any) Err // Write-mode files, inside the file only
func (f File) Sync() Err
func (f File) Size() (int, Err)
func (f File) Close()
func fs.ReadFile(path string, max int) (bytes.Bytes, Err)
func fs.WriteFile(path string, data any) Err
func fs.Stat(path string) (Info, Err)
func fs.ReadDir(path string) ([]string, Err)
func fs.Mkdir(path string) Err
func fs.Remove(path string) Err
func fs.Rename(from, to string) Err
func fs.Usage(prefix string) (Space, Err)

const kv.MaxValue = 4096
func kv.Get(key string) (bytes.Bytes, fs.Err)
func kv.Put(key string, v any) fs.Err  // string or bytes.Bytes
func kv.Delete(key string) fs.Err
func kv.Keys() ([]string, fs.Err)

func ringlog.Append(dir string, maxBytes int, line any) fs.Err
func ringlog.Read(dir string, max int) (bytes.Bytes, fs.Err)

type journal.Options struct{ MaxDelayMs, MaxBytes, MaxPending int; NoSync, Framed bool }
type journal.Info struct{ Records, Batches, Syncs, Bytes, Busy int }
type journal.ScanResult struct{ Records, Valid, Size int }
const journal.FrameHeader = 8
func journal.Open(path string, opt Options) (Journal, error)
func journal.Append(j Journal, rec any) error // string or bytes.Bytes; returns when durable
func journal.Post(j Journal, rec any) error   // returns when queued
func journal.Flush(j Journal) error
func journal.Close(j Journal) error
func journal.Stat(j Journal) (Info, error)
func journal.PID(j Journal) actor.PID
func journal.Scan(path string, max int, fn func(rec bytes.Bytes) bool) (ScanResult, error)
func journal.ReadAll(path string, max int) ([]bytes.Bytes, ScanResult, error)
```

### gogo/net, gogo/dhcp, gogo/dns, gogo/http

```go
// port configs
type net.IfConfig struct{}
type net.UDP struct{ Port int }
type net.Dial struct{ IP, Port, TimeoutMs int }
type net.DialTLS struct{ IP, Port, TimeoutMs int; Host string }  // "tls"
type net.Listen struct{ Port int }
// commands
type net.SetAddr struct{ IP, Mask, Gateway, DNS int }  // to "netif", owner only
type net.SendTo struct{ Addr Addr; Data bytes.Bytes }  // to "udp"
// to "tcp" or "tls": port.Out{Data}, answered by port.Done
type net.Shutdown struct{}
type net.Resume struct{}
// events
type net.Up struct{ IP, Gateway, DNS int }
type net.Down struct{}
type net.Datagram struct{ From Addr; Data bytes.Bytes }
type net.Connected struct{}
// from "tcp" or "tls": port.Chunk, port.Done, port.Closed{From, Reason}
type net.Accepted struct{ Conn actor.PID }
type net.Addr struct{ IP, Port int }
func net.Subscribe() (ok bool)

type dhcp.Config struct{ TimeoutMs int }
func dhcp.Start(cfg Config) error

func dns.Lookup(name string, timeoutMs int) (int, error)

type http.Header struct{ Name, Value string }
type http.Request struct{ Method, Path string; Headers []Header; Body bytes.Bytes }
type http.Response struct{ Status int; Headers []Header; Body bytes.Bytes; Truncated bool }
const (http.MaxBody = 8192; MaxBodyLimit = 65536; MaxHead = 2048;
	ReadTimeoutMs = 10000; DefaultTimeoutMs = 10000; ListenFailed = 69)   // actor.Fail(errors.Busy)
func http.Get(url string, timeoutMs int) (Response, error)
func http.Post(url, contentType string, body bytes.Bytes, timeoutMs int) (Response, error)
func http.Do(method, url, contentType string, body bytes.Bytes, maxBody, timeoutMs int) (Response, error)
func http.DoAuth(method, url, contentType, token string, body bytes.Bytes, maxBody, timeoutMs int) (Response, error) // Bearer token, https only
func http.HeaderValue(h []Header, name string) (string, bool)
func http.Serve(port int, handler func(Request) Response) actor.PID

// chapter 17: https://, keep-alive, upload
type http.Client struct{ PID actor.PID }
const (http.BadURL = errors.BadURL; TLSMemory = 26624;
	UploadChunk = 4096; LingerMs = 1000; MaxQueued = 4)
func http.NewClient() Client
func http.ClientDo(c Client, method, url, contentType string, body bytes.Bytes, timeoutMs int) (Response, error)
func http.ClientUpload(c Client, url, path, contentType, token string) (status int, err errors.Code)
func http.CloseClient(c Client)
func http.Upload(url, path, contentType, token string) (status int, err errors.Code)
```

### gogo/node

```go
type Options struct{ Name, Token string; TimeoutMs int }
type Up struct{ Node string }       // to Subscribe-rs
type Down struct{ Node string }
const DefaultPort = 4370

func node.Listen(port int, name string) error    // the server node (host VM: GOGO_NET=host)
func node.ListenOpt(port int, opts Options) error
func node.Connect(addr, name string) error       // "a.b.c.d[:port]"; token: config node.token
func node.ConnectOpt(addr string, opts Options) error
func node.Disconnect()
func node.Register(name string, p actor.PID) error // reachable from other nodes; errors.Exists
func node.Unregister(name string)
func node.Whereis(node, name string, timeoutMs int) (actor.PID, error) // NotFound, Closed, Timeout
func node.Nodes() []string
func node.Self() string
func node.Subscribe()
```

Chapter 20 describes it.

### gogo/peer and gogo/resolve (servers)

Only in images built for target `host` (plain `gogo build`), run by
`gogo-server` (chapter 24); a program for a board that uses them does not
compile. Domains are `uint32` here (an `int` in `Door`);
`timeoutMs` is 1..60000.

```go
func peer.Door(peerID string, domain, timeoutMs int) (actor.PID, error)            // a domain's door
func peer.WaitReady(peerID string, domain uint32, timeoutMs int) (actor.PID, error) // door once Ready
func peer.Resolve(name string, domain uint32, timeoutMs int) (actor.PID, error)    // by peer-name; Exists if ambiguous
func peer.ResolveReady(name string, domain uint32, timeoutMs int) (actor.PID, error)
func peer.SetReady(ready bool) error                                               // Closed once draining
func peer.Register(name string, p actor.PID) error                                 // public names; Exists, TooMany
func peer.Unregister(name string) error
func peer.Whereis(peerID string, domain uint32, name string, timeoutMs int) (actor.PID, error)
func peer.WhereisName(peerName string, domain uint32, name string, timeoutMs int) (actor.PID, error)
func peer.Status(peerID string, domain uint32) (DomainStatus, error)
func peer.Domains(cursor, limit int) ([]DomainStatus, int, error)                  // next == -1 at the end
func peer.Peers(cursor, limit int) ([]PeerStatus, int, error)
func peer.Diagnostics(cursor, limit int) ([]Diagnostic, int, error)
func peer.Subscribe() (actor.PID, error)                                           // peer.Event messages
func peer.Unsubscribe(subscription actor.PID)
func peer.WatchDrain(stage int) (actor.PID, error)                                 // peer.Drain{Watch, Stage, Deadline}
func peer.DrainDone(watch actor.PID) error
func peer.Draining() (bool, error)
func peer.StartFactory(name string, entries []FactoryEntry, options FactoryOptions) (actor.PID, error)
func peer.ChooseFactory(targets []FactoryTarget, service, entry string, options Placement, timeoutMs int) (FactoryChoice, error)
func peer.Create(choice FactoryChoice, argument any, timeoutMs int) (Creation, error) // Creation.Uncertain

func resolve.Lookup(name string, timeoutMs int) (int, error)      // the host's resolver, first IPv4 address
func resolve.LookupAll(name string, timeoutMs int) ([]int, error) // up to 8
```

Chapter 24 describes them; [docs/peer-runtime.md](../peer-runtime.md)
lists every error.

### gogo/ble

```go
type UUID string                    // "180f" (UUID16) or "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
type Characteristic struct{ UUID UUID; Flags int }   // Read | Write | WriteNoResp | Notify
type Service struct{ UUID UUID; Chars []Characteristic }
type Config struct{ Name string; Services []Service }
type Connected struct{ Peer string; MTU int }        // events: ble.Event(post)
type Disconnected struct{ Reason int }
type Written struct{ Char int; Data bytes.Bytes }
type Subscribed struct{ Char int; On bool }
type MTUChanged struct{ MTU int }

func ble.UUID16(v int) UUID
func ble.Open(cfg Config) (actor.PID, error)          // BadArg, TooMany, Busy, NotFound
func ble.SetValue(p actor.PID, char int, data bytes.Bytes)   // what a phone's read returns
func ble.SendNotify(p actor.PID, char int, data bytes.Bytes) // answered with port.Done
func ble.Event(m port.Post) (ev any, ok bool)
func ble.MaxNotify(mtu int) int                        // mtu - 3
```

Chapter 23 describes it.

### gogo/sys and gogo/sntp

```go
func sys.Config(key string) (value string, ok bool)   // the configuration store
func sys.Args() []string        // the program's arguments, without its name; empty on a board
func sys.Time() int64           // Unix time in ms (UTC); 0: unknown
func sys.SetTime(ms int64) bool // false: earlier than the build, refused; ms <= 0 forgets
func sys.Random() int           // 30 random bits

func sntp.Sync(server string, timeoutMs int) error // sets sys's clock; timeoutMs <= 0: 5000
func sntp.Now() int64                             // sys.Time()
```

Chapter 10.8 describes them. The packages for the motion sensor, infrared
and audio (`gogo/imu`, `gogo/ir`, `gogo/audio` and the libraries built on
them) are described in chapters 15 and 16.

## B. Exit reasons

| Code | Constant | Crash report | Cause |
|---|---|---|---|
| 0 | `actor.Normal` | (none) | the entry function returned |
| 1 | `actor.Killed` | `killed` | `actor.Kill(p, actor.Killed)`; cannot be trapped |
| 2 | `actor.OutOfMemory` | `oom` | over the actor's limit (also deep recursion), or the VM is out of memory |
| 3 | `actor.MailboxOverflow` | `mailbox_overflow` | queued messages took the receiver over its limit |
| 4 | `actor.NoProc` | `noproc` | linked to an actor that does not exist |
| 5 | `actor.DivZero` | `divzero` | `/` or `%` by zero |
| 6 | `actor.BadCode` | `badcode` | index or slice out of range, nil function value called, unusable zero `Buffer`, a bad image |
| 7 | `actor.Shutdown` | (none) | asked to stop; supervisors use it |
| 8 | `actor.BadShift` | `badshift` | negative shift count |
| 9 | `actor.BadMsg` | `badmsg` | sent a message holding a module's own struct or closure to an actor of another module (the sender exits; chapter 14) |
| 10 | `actor.Panic` | `panic` | `panic(v)` (which first prints `panic: v` on standard error) |
| 11 | `actor.NoConnection` | `noconnection` | the node of a linked or monitored remote actor became unreachable (chapter 20) |
| 12 | `actor.Nil` | `nil` | a nil pointer dereference: a field read or write, or `*p`, of a nil pointer; a write to a nil map |
| 13 | `actor.SystemLimit` | `system_limit` | a non-reusable identity namespace is exhausted; Ref-producing operations cannot allocate another serial |
| 14..63 | | | kept for the VM |
| 64..99 | `actor.Failed` + a shared code | `exit(<code>)` | a library's failure: `actor.Failed` (64) plus a shared code, 1..35 (appendix C); `actor.Fail(code)` gives it; `http.ListenFailed` is 69, `actor.Fail(errors.Busy)` |
| 100+ | (yours) | `exit(<code>)` | `actor.Exit(code)` or `actor.Kill(p, code)` |

The crash report is `gogo: actor <pid N> crashed: <kind>[ in <function>]`,
on standard error. The reason `main` exits with is also the exit status of
`gogo run`, `gogo-server APP.ggb` and `gogo-sim`: 0 for `Normal` and `Shutdown`, 4 for a VM reason
(1..63) or a negative code, the code itself for 64..255, and 255 above
that (chapter 12).

## C. Error codes

**The shared codes** (`gogo/errors`, `GOGO_E_*` in
`runtime/include/gogo_errors.h` on the C side): one numbering for every
meaning the packages share. An `errors.Code` is an `error`; its `Error()`
is the text `gogo_strerror` gives the same code on the C side (`"not
found"`, `"busy"`, ...), and `"error N"` for a code without one.

| Range | Codes |
|---|---|
| 0 | `OK` |
| 1..29 | `NotFound`=1 `Exists`=2 `NoMemory`=3 `TooMany`=4 `Busy`=5 `BadArg`=6 `Closed`=7 `IO`=8 `Timeout`=9 `Unsupported`=10 `NoSpace`=11 `BadPath`=12 `IsDir`=13 `NotDir`=14 `NotEmpty`=15 `NotMounted`=16 `BadImage`=17 `Refused`=18 `Reset`=19 `NoRoute`=20 `BadCert`=21 `NoTime`=22 `TLS`=23 `Overflow`=24 `BadURL`=25 `BadFormat`=26 `BadVersion`=27 `NoProc`=28 `NoConnection`=29 |
| 30..35 | free for later shared meanings; shared codes stop at 35 so that `actor.Failed` + a shared code stays below 100 (appendix B) |
| 36..99 | reserved, never shared codes |
| 100 and up | one block of 20 per package that needs its own codes: `gogo/http` 100..119, `gogo/sound` 120..139 (neither uses its block yet) |

**`fs.Err`** (also returned by `kv`, `ringlog`, `imulog` and `wav`):
`errors.Code` under another name, and these codes under the same names.
`kv.Put` also returns `errors.Overflow` (24) for a value over 4096 bytes
and `errors.BadArg` (6) for one that is neither a string nor `Bytes`;
`imulog.Append` returns `errors.Overflow` for a payload over 65535
bytes.

| 0 | 1 | 2 | 3 | 4 | 5 | 7 | 8 | 11 | 12 | 13 | 14 | 15 | 16 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| `OK` | `NotFound` | `Exists` | `NoMemory` | `TooMany` | `Busy` | `Closed` | `IO` | `NoSpace` | `BadPath` | `IsDir` | `NotDir` | `NotEmpty` | `NotMounted` |

**`port.Closed` reasons of `"tcp"` and `"tls"`** (the `net` constants, plain
`int`s): the shared codes, with `Normal` = `OK`.

| 0 | 9 | 18 | 19 | 20 | 21 | 22 | 23 |
|---|---|---|---|---|---|---|---|
| `Normal` (peer finished sending) | `Timeout` | `Refused` | `Reset` | `NoRoute` (address or link lost) | `BadCert` (the certificate failed verification) | `NoTime` (the wall clock is not set) | `TLS` (any other TLS failure) |

**`code.Err`** (the result of every `gogo/code` call): `errors.Code`
under another name, and these codes under the same names.

| 0 | 1 | 3 | 4 | 6 | 10 | 17 | 27 |
|---|---|---|---|---|---|---|---|
| `OK` | `NotFound` | `NoMemory` (over `code.mem`) | `TooMany` (module table or holders full) | `BadArg` | `Unsupported` (firmware lacks a driver or mount: see `Missing`) | `BadImage` | `BadVersion` (another image format) |

**`actor.Call`'s error** (chapter 4.3; remote PIDs, chapter 20.5):

| 9 | 28 | 29 |
|---|---|---|
| `Timeout` (no reply in time) | `NoProc` (no live local actor: exited, never existed, the zero PID, a port) | `NoConnection` (a remote PID this node cannot reach: its node is gone, or the PID names nothing here any more) |

**`actor.Register`'s error** (chapter 4.4): `NoProc` (28) if the PID is
not a live local actor (checked first), `Exists` (2) if the name is
taken.

## D. Limits

| Limit | Board (ESP32-S3) | Host |
|---|---|---|
| memory for all actors | 160 KB (`vm.memory`, at most that) | the computer's (`vm.memory`, `gogo run --memory`) |
| default memory limit per actor | 16 KB (`vm.actor_memory`) | 1 MB (`vm.actor_memory`, `gogo run --actor-memory`) |
| largest memory limit per actor | 256 KB | 1 GB |
| actors at once | 1024 (`vm.max_actors`) | 16384 (`vm.max_actors`, `gogo run --max-actors`; at most 61440, 65520 in libgogo) |
| idle actor | about 150 bytes | about 150 bytes (152 on a 64-bit computer) |
| reductions per time slice | 1000 | 1000 |
| open ports | 16 (`vm.max_ports`, up to 2048) | 1024 (`vm.max_ports` or `gogo run --max-ports`, up to 2048) |
| open files | 4 | 4 |
| off-heap `Bytes` per actor / in the VM | 16 / 64 (`vm.handles`, up to 1024 in the VM) | 256 / 4096 (`vm.handles`, `gogo run --bytes-handles`, up to 65535) |
| loaded module code | 64 KB (`code.mem`) | 16 MB (`code.mem`) |
| `Bytes` shared instead of copied | over 64 bytes, from `Freeze` | same |
| TCP connections | 4 | (no network; `GOGO_NET=host`: the host's sockets, up to the ports) |
| `net.Subscribe` subscribers | 4 | (no network) |
| HTTP head / body | 2 KB / 8 KB (client body up to 64 KB with `Do`) | (no network) |
| TLS connections | 1 (about 23 KB charged to its owner) | (no network) |
| Bluetooth LE | one `ble` port per board, one phone; 4 services, 16 characteristics (8 per service); values and writes up to 512 bytes; 2 notifications in flight | the same, over a local socket (`$GOGO_BLE`) |
| distributed actors: frame, links, remote PIDs, remote links and monitors | 4096 bytes, 8, 64, 32 | 4096 bytes, 512, 1072, 1040 (`GOGO_NET=host`; `node.max_links`, chapter 20.9) |
| config key / value | 15 chars / 1000 bytes | same |
| file name / path | 32 / 96 bytes | same |
| `kv` value | 4096 bytes | same |
| program image | 1 MB | |
| modules loaded at once (the main program included) | 8 | 8 |
| holders per module (`code.Hold`, the loader) | 4 | 4 |
| module code in memory (`code.mem`) | 64 KB (config key `code.mem`, `K`/`M` suffix) | 64 KB |

On a server (`gogo-server`, chapter 24), per process: 1 to 32 domains, 256
remote peers. Per domain: `--memory-mb` (64 MB by default), 16384 live
actors by default and at most 64512, 1024 ports, 1024 pending remote
Calls and 4096 remote monitors and links, 256 public names. An idle
actor there costs about 168 bytes (its 24-byte table slot included). A
message between domains is at most 4096 bytes encoded, as between
nodes.

## E. Differences from Go at a glance

| Go | gogo |
|---|---|
| goroutines, channels, `select` | actors: `actor.Spawn`, `Send`, `Receive` |
| shared memory between goroutines | none; every actor has its own heap |
| sending a slice shares it | `Send` deep-copies (large frozen `Bytes` are shared, read-only) |
| closures capture variables by reference | the same within an actor; a spawned closure takes copies of them |
| `int` is 64 bits on most machines | `int` is always 32 bits |
| `uint` is 64 bits on most machines | `uint` is 32 bits, like `int`; `int8` .. `uint64` as in Go, but not in an `any` |
| complex, `uintptr` | none |
| maps, random iteration order | maps in key order; sorted slices underneath (O(n) insert); copied when sent |
| pointers, `&s[i]` | pointers copied (with what they point to) when sent; no pointers into slices or fields |
| `goto` | labeled `break`/`continue` |
| generics | none |
| `error`, `panic`, `recover` | `bool`/code results; `actor.Exit`; supervisors; automatic cleanup |
| `defer` anywhere, run on panics too | `defer` outside loops only, run on normal returns only |
| package-level `var`, `init` | read-only package-level `var`s, set at build time; state in actors; no `init` |
| multiple packages, the standard library | one `package main`; `gogo/...` packages only |
| `fmt.Println` | `println` (prints slices' elements; Go's `println` prints an address) |
| UTF-8 aware `range` over strings | bytes |
| `go run` | `gogo run` (on this computer, or on a board with `--target`) |
| runtime panics crash the program | runtime errors end only the actor |

## F. Requirement names

The compiler records in every image and module, by name, the drivers and
mounts it needs from the firmware, and `float` when it uses floating
point (its requirements); a firmware that
lacks one refuses the image at boot, naming it, and `code.Load` returns
`Unsupported` with `code.Missing` naming it (chapter 14). `gogo firmware`
(chapter 12) picks the firmware switches from the names.

| Name | Required by | `gogo firmware` feature | Firmware switch |
|---|---|---|---|
| `gpio` | the `gpio` port | (always built) | |
| `/flash` | (never inferred: every firmware has it) | (always built) | |
| `netif`, `udp`, `tcp`, `tcp_listen` | the network ports, opened by `gogo/dhcp`, `dns`, `http`, `sntp` or directly with `gogo/net` | `net` | `CONFIG_GOGO_NET` |
| `kbd` | the `kbd` port (`gogo/kbd`); `gogo/tui` opens it but does not require it | `kbd` | `CONFIG_GOGO_KBD` |
| `power` | the `power` port (`gogo/power`) | `power` | `CONFIG_GOGO_BATTERY` |
| `/sd` | a constant `/sd` path in a `gogo/fs` call | `sd` | `CONFIG_GOGO_SD` |
| `imu` | the `imu` port (`gogo/imu`, `gogo/imulog`) | `imu` | `CONFIG_GOGO_IMU` |
| `ir_tx` | the `ir_tx` port | `irtx` | `CONFIG_GOGO_IR` |
| `ir_rx` | the `ir_rx` port | `irrx` | `CONFIG_GOGO_IR` |
| `mic` | the `mic` port opened directly; `gogo/sound` opens it for `Record` but does not require it (`//gogo:optional`, chapter 12) | `mic` | `CONFIG_GOGO_AUDIO` |
| `speaker` | the `speaker` port opened directly; `gogo/sound` opens it for `Play` but does not require it | `speaker` | `CONFIG_GOGO_AUDIO` |
| `tls` | the `tls` port opened directly (`net.DialTLS`); `gogo/http` opens it for `https://` URLs but does not require it (`//gogo:optional`, chapters 12 and 17) | `tls` | `CONFIG_GOGO_TLS` (needs `CONFIG_GOGO_NET`) |
| `screen` | the `screen` port (`gogo/screen`, `gogo/tui`; chapter 19) | `screen` | `CONFIG_GOGO_SCREEN` |
| `float` | floating point anywhere in the image: a float value, operation or constant, a `float32` / `float64` type switch case, `gogo/math`, `strconv.FormatFloat` / `ParseFloat` (not the rest of `gogo/strconv`) | `float` | `CONFIG_GOGO_FLOAT` |
| `node` | the `node` port opened directly; `gogo/node` opens it (and `tcp`, `tcp_listen`) but does not require it (chapter 20) | (with `net`) | `CONFIG_GOGO_DIST` (needs `CONFIG_GOGO_NET`) |
| `ble` | the `ble` port: any program that imports `gogo/ble` (its `Open`, chapter 23) | `ble` | `CONFIG_GOGO_BLE` (needs NimBLE: `sdkconfig.ble`) |
| a host port's name | `port.Open` of a port the embedding program defines (chapter 18) | (none: an embedded VM only) | |

An import of a system package alone requires nothing: `gogo/sys` (the wall clock and `Random`
work on every firmware), `gogo/fs` on `/flash`, and the type-only use of
`gogo/net` or `gogo/kbd` need no name. A port opened by a name known only
at run time requires nothing (with a compiler warning); the open just
fails on a firmware without the driver.

## G. Bytecode reference

For the instruction set itself (every opcode with its number, operands and
effect, the builtins table, the reserved types and the image file layout) see
the generated [bytecode reference](../bytecode.md). `gogo dis file.ggb`
prints the bytecode of a program, and the design behind it is in
[design.md](../design.md) section 5.6.

## H. Glossary

The words of the server runtime (chapter 24), with the ones they lean on.

**boot.** One run of something that has a lasting identity. A process
gets a new *PeerBoot* (random) every time it starts, a domain a new
*DomainBoot* (1, 2, ...) every time it is rebuilt. A PID carries both,
so a PID of an earlier boot never reaches the new one.

**budget.** A limit on the host memory the server uses for traffic
(queues, socket buffers, TLS sessions), set with `--limit`. Budgets form
a tree under one `process` node; a refused frame cuts its connection
rather than wait.

**compact identity.** The PID form of boards, `gogo-sim` and the star of
chapter 20: a small slot number, with a table of proxies for remote
actors. What `gogo build` makes for a board target.

**domain.** One VM inside a server process, run by one thread of its
own, with its own actors, heaps, timers and ports. Actors never move
between domains; domains talk only by messages.

**door.** A domain's main actor, the one other domains reach by the
domain's address alone (`peer.Door`, `peer.WaitReady`). Its ActorID is 0.

**drain.** The graceful part of a stop or rebuild: the domain withdraws
its readiness, tells its participants (`peer.WatchDrain`) stage by stage,
and waits for their `peer.DrainDone`, up to one deadline
(`app-drain-ms`).

**factory.** An actor that spawns named entry functions on request from
other domains (`peer.StartFactory`, `peer.Create`): the way to create an
actor in another domain, since `actor.Spawn` creates in its own.

**fence.** Cutting a connection (or a pair of local domains) because a
queue toward it is full: its Calls and watches fail with
`NoConnection`. Senders never block instead.

**peer.** One server process (`gogo-server`), named by its persistent
PeerID. Peers connect to each other directly, one connection per pair,
which carries every domain of both.

**readiness.** A domain's own statement that it can do its work
(`peer.SetReady`), false at every boot. Advice for others
(`peer.WaitReady`), not a lock.

**target.** Who a program is built for: `host` (this computer and a
server, the default), `sticks3` or `cardputer`; set in `gogo.toml` or with
`--target` (chapter 12). It decides the identity and what the program may
use, and what `gogo run` does.

**wide identity.** The PID form of servers: the full PeerID, PeerBoot,
DomainID, DomainBoot and ActorID in every PID, with no tables for
remote actors. What `gogo build` makes for target `host`, the default;
required by `gogo-server`.
