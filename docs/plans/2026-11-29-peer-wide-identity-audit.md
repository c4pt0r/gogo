# 06-W：宽身份表示与 VM 接口审计

依据：[开发计划](2026-11-29-peer-runtime-plan.md#06-w--服务器宽-pidref-与强实例身份生产准入)。

本次选择完整身份的不可变堆对象，保留 32-bit term 和现有 32-bit heap word。当前已实现值层、本地完整地址/生命周期基础、本地 PID/Ref 内建操作、PortEvent 代次、driver 消息输出、宿主 64-bit token 扩展及完整身份 codec，并核对当前内置 native 保存者的生命周期。镜像 capability、loader 和 C embedding 配置契约也已接入；peer 通信与完整跨 peer 验收尚未完成，不能据此打开 server 宽身份模式。

## 表示决策

| 方案 | 收益 | 成本/问题 | 决定 |
|---|---|---|---|
| 扩大紧凑 proxy/origin 表 | 沿用即时 PID 和现有 builtin | 远程 PID 只有至多 4096 个 slot；Ref origin 只有 16 bit；扩大数组不能扩大 term | 保留为紧凑实验模式 |
| 32-bit 即时值索引全 VM 身份池 | Self/相等便宜，身份可驻留一次 | 回收前必须覆盖 Actor heap、mailbox、native watch/timer、port、宿主队列等所有 root；遗漏会使旧 handle 别名。永不回收又把限制转为累计 churn 上限 | 不作为首个宽身份实现 |
| 全局改为 64-bit term | 内部 handle 和指针更宽 | 当前 heap、stack、Msg、常量、扫描器及 bytecode 大量使用 `uint32_t`，并非改一个 typedef；影响 MCU 和整个镜像格式 | 暂不采用 |
| 32-bit heap ref → 完整不可变身份对象 | 数据自包含，GC/消息复制可沿用 raw object 路径，没有 origin 表历史容量限制 | PID/Ref 对象各 56 B；Self/Spawn 等生产值时可能 GC/OOM；查找必须带所属 Actor 上下文 | 采用，优化以实测为依据 |

值层定义在 `runtime/vm/wide.{h,c}`，由默认关闭的 `GOGO_WIDE_IDENTITY` 构建开关控制。这是实验功能，**不表示完整 P2P Actor runtime 已可用**。MCU word-count profile 拒绝开启；现有 server/CLI 的构建尚未开启它。宽构建的 embedding VM 仍默认 compact，必须在加载前显式配置。

三个 runtime-only kind：

| kind | 语言类型 | 语义 |
|---|---|---|
| `K_PID` (13) | `actor.PID` | Actor 地址，ID 0 为 domain door |
| `K_PORT_PID` (14) | `actor.PID` | 本地 port 的独立身份空间；相同 bytes 也不等于 Actor PID；不进入 peer Actor wire |
| `K_WIDE_REF` (15) | `actor.Ref` | 完整来源实例和 64-bit 非零序号 |

每个对象为 `[header:u32][identity:52 bytes]`，共 14 words/56 B。identity 中依次是 PeerID 16 B、PeerBoot 16 B、DomainID u32、DomainBoot u64、Actor/port/Ref ID u64；数字为显式 little-endian，不复制有 padding 的 C struct。PeerID、PeerBoot、DomainBoot 非零；Ref/port ID 非零。零 PID/Ref 沿用原来的特殊值，不制造全零身份对象。

52 bytes 全是 raw data，不是 heap ref、模块 tag、Bytes handle 或 native pointer。GC 和 Msg relocation 只移动外部 term，不扫描身份内容。结构/切片中的重复引用仍由原扫描器去重。对象不能通过 SETFIELD 修改；.ggb 常量区在所有构建下拒绝这三个 kind，编译后的文件不能制造一个已有身份。

相等比较 kind 和全部 52 bytes，包括两个 boot；跨 heap 复制后的值按内容相等。`B_CMP` 对同种宽身份采用 bytes 字典序，只承诺稳定的全序，不把这个顺序当 boot 新旧或路由优先级。紧凑 PID/Ref 不隐式等于宽对象，避免遗漏实例检查。打印包含完整 PeerID/PeerBoot 和所有无符号数字字段。

## 接口审计与剩余工作

| 现有入口 | 当前假设 | 宽模式需要的改动 |
|---|---|---|
| `actor.c: actor_lookup(Vm *, term)` | 即时 PID 可以不带 heap 上下文解析 slot/gen | 保留给紧凑内部路径；新增带 `const Actor *owner` 的值解析入口，先读全身份，再按本地实例/远程路由分类。不能把 heap offset 交给旧 lookup |
| `Actor.id`、`actor_new_in`、`actor_free` | 16-bit slot + 12-bit generation；会回绕 | 建立完整生命周期的宽内部身份及索引，分配耗尽必须拒绝。不能仅把旧 id 包进宽对象，否则旧本地 PID 仍会别名 |
| `interp.c: Self/Spawn/SpawnOpt/Call` | native Actor.id 保持紧凑；语言值需要分配 | 已生成完整值并计入内存；Spawn 输出在 child 发布前 boxing，失败回滚；Request.From 与 Request 一次分配，Ref 保持为 root |
| `BI_PID`、`B_MEMORY/B_LIMIT`、其他显式 `term_is_pid` 检查 | native 与语言入口分开 | 已接入带上下文的 `pid_is_value` / `pid_native`；宽 profile 不回退到紧凑即时 PID |
| `msg_send/msg_send_reply` | native API 仍以紧凑句柄传参 | 解释器本地目标先解析完整身份；native 保存者须遵守生命周期；跨 domain peer 路由仍待完成 |
| `signals.c` Link/Monitor/Down/Exit 与 pending | native 双向链表以私有 PID 索引，在任一端释放前同步清理 | 完整 From/Ref 已预留并计费；dead/remote 值在 GC 前快照，通知保留原地址；远程 pending/session 待 dispatcher |
| `timer.c`、`names.c` | native 表仍保存 private term PID，目标退出时清理 | 本地值边界已接入；死目标 timer 固定无目标、names 退出清除注册权限，WhereIs 在读者 heap boxing；宿主相关生命周期仍需完整审计 |
| `ref_serial`、Demonitor/CancelTimer、Call/Reply | 紧凑模式的 high16 为来源；native 宽模式验证完整来源 | 本地 Ref 部分已转换，foreign Ref 不会取消/回复本地操作；跨 peer Reply 的 caller、pending、session 授权仍待 dispatcher 实现 |
| `port.h`、`port.c`、`PortEvent` | port/owner 仍为 private term；宽事件携带完整 incarnation | 本地值入口与消息输出已转换；事件代次由 owner 在 open 时捕获，宽模式不比较 12-bit private gen；GPIO 拒绝 4096 次复用后的旧事件 |
| embedding：`gogo_post`、poster、hostport/inbox | 原 32-bit ABI 保留；新增 `gogo_port64` / driver64 / emit64 / close64 / post64 | 宽 profile 只允许 driver64，队列保存完整代次与显式类型；旧 token 在完整代次核对时拒绝。token 必须配对所属 VM/poster；按名称 Post 在投递时解析当前名称，From 为零 PID |
| `module.c` holders、Bytes holder、native driver 字段 | 有的按 Actor slot 管理，有的保存 PID | 已按下方清单核对释放顺序；跨 Actor 寿命的 net 订阅改用完整代次，worker 入口判断改为实体内标记。HAL 仍需遵守 close/stop 生命周期契约 |
| `peer/value.c`、registry 与路由 | compact proxy slot/origin handle；native 宽路径无需该表 | 已直接生成/消费完整对象，要求可回滚的 `PeerValuePolicy` 和有界配额；生产实例/session/export 权限实现仍待 dispatcher，不能因为省去代理槽就接受任意第三方路由 |

公共 bytecode opcode 继续读写 32-bit term；`wide_identity` requirement 表示需要完整 PID/Ref 语义，已接入 compiler、boot/hot module loader、C embedding 和 build CLI。格式 15.9 单独阻止旧 loader 接受，同名 driver/mount 不能提供 capability。身份对象仍不得出现在常量区。该能力不表示 peer 会话可用。

## 已实现的值层检查

`runtime/dist/peer/test/test_wide.c` 使用实际 embedding VM 和跟踪 allocator：

- 非法身份与配额失败；构造输入指向一个即将被 GC 的源 heap 时仍正确复制。
- 实际 `EQ/NE/TYPEIS/B_CMP` 指令；逐字节改变 52-byte 身份都影响相等，PID/port/Ref 命名空间分离。
- 不同模块之间的 Msg、嵌套 slice、共享对象、源 Actor 退出、接收端 GC 和 reply 复制。payload 中故意放入形似 heap ref/Bytes handle 的数值，验证不被扫描。
- 同时存活的 5000 个 PID 值和 65537 个不同来源实例的 Ref 值，全部经 GC 后逐个核对；这些是值容量测试，不是 5000 个远程 Actor 的网络吞吐测试。
- 镜像常量不能伪造运行时宽身份。

仅对象及其 array 槽位的成本为 `N * (56 + 4) + 8` bytes；65537 个对象对应 3,932,228 B，不含 Actor stack、heap slack、GC 双 buffer、Msg 和其他 VM 状态。此成本显式计入 Actor/VM 配额，不能用紧凑单测宣称宽模式性能已经达标。后续可测量 domain interning、Self 缓存和批量复制，但优化必须保留来源实例及不别名约束。

## 本地完整地址与生命周期基础

`wide_vm_init` 安装 owner 独占的 `VmWide`，它借用既有 `Vm.identity`，不改变 Vm/Actor 的 MCU 字段布局。只有未运行、没有存活 Actor、已分配 port 或已发出 Ref 的 VM 可安装，既有 compact/v1 identity 禁止混用；安装失败不修改 identity 指针。元数据计入 VM 配额，并随 VM 的 tracked allocator 销毁；没有 detach 或断线重置入口。

本地完整 Actor/port ID 取 `incarnation << 16 | slot`。每槽保存 48-bit incarnation，Actor 成功创建时增加；port 在进入 driver.open 前增加，包括随后失败的 open，避免已发布的 completion 与下一次创建共享完整地址。计数达到 `2^48-1` 后，该槽在释放时永久退休。查找验证完整 44-byte domain 实例及 64-bit ID，时间为 O(1)，不依赖 12-bit 私有 PID 是否已经回绕。每 VM 的原 table 容量仍然保留；本方案扩大累计生命周期空间，并未宣称每 VM 可同时承载无限 Actor。

door 在任何本地地址发布前绑定一次，并仅以 ID 0 发布和解析，底层非零 ID 不成为第二个公开别名。door 退出后 ID 0 永久失效。`wide_actor_value` / `wide_port_value` 要求来自本 VM 的所属 Actor 上下文，不接受紧凑 PID fallback，也不把别的 Actor 的 heap offset 当成本地对象。

`wide_ref_new` 创建完整本地来源和 u64 serial；`wide_ref_local` 在提取序号前验证完整来源，foreign Ref 即使 serial 相同也不通过。最后一个 `UINT64_MAX` 序号可用，随后拒绝；OOM 不消耗。该 helper 已接入 `heap_new_ref`，Monitor/Down、Call/Reply、timer 的 Ref 生产与消费一起转换，见下节。

计数数组成本为 `8 * (max_actors + max_ports)` bytes，另加 `sizeof(VmWide)` 与 allocator 开销。默认 16384 Actor + 1024 port 的数组为 136 KiB。此状态独立于传输 session，不在 reconnect 时重新开始计数。

新增 5 组测试覆盖原子初始化、跨上下文查找、domain 逐字节不匹配、实际 Actor/port 12-bit 回绕、door 退出与拒绝重绑、失败 open、48-bit 最大值退休及 Ref64 来源/OOM/耗尽；含值层共 10 组，普通构建和 ASan/UBSan/LSan 均通过。Actor/port 回绕测试保留旧堆对象，经 GC 后仍拒绝旧地址。

这尚未解决所有 native 保存者：`Actor.id` 仍是私有紧凑辅助句柄，watch/timer/names/port events/poster 等字段的转换或生命周期证明仍是准入前置条件。本地 Send 等语言入口已转换，不代表异步 I/O 路径已使用完整身份。

## 本地 Ref64 操作与配额

native 宽 VM 的 MakeRef、Monitor、SendAfter、Call/CallErr 生成完整 Ref64；compact/v1 策略仍生成 K_REF。Demonitor/CancelTimer/本地 Reply 区分“完整本地来源的序号”和“合法 foreign Ref”：后者按无效果处理，不能仅凭同一 serial 取消或回复本地操作。普通值比较仍比较完整身份，不把 foreign Ref 当成零 Ref。发送给另一个本地 Actor 的真实 Ref 保留来源，可用于取消 timer。

Down 预留对象保持 Ref offset 11；Ref 宽化增加 11 words，From 宽化再增加 14 words，当前完整通知为 39 words，全部纳入 watcher 的资源 charge。Exit 同样包含完整 From，共 24 words。退出发送无需分配，即使 allocator 已满或 watcher 超配额也能投递既有预留块；收到后仍需正常申请接收 heap。

timer 保存同一 owner 分配 Ref 前的 serial，不依赖堆对象布局。创建时目标已不存在或待退出的 timer 固定为无目标，旧 PID 回绕后也不复活；本地已存活目标/owner 的 native 保存者仍依赖退出清理，须在完整 PID 接入时完成生命周期审计。

Ref 迁移新增 4 组测试运行真实内建指令，覆盖 Monitor/Down 预留和配额、foreign 取消与合法跨 Actor 取消、完整 Ref 的阻塞 Call/Reply/GC、五种 Ref 生产操作的最终序号与 `SystemLimit`。该阶段宽测试 14 组，host/MCU core 各 343 项（含死目标 timer 回绕回归）。这不是跨 peer Reply 的权限验证，网络 caller/pending/session 检查仍是后续工作。

## 本地 PID 内建边界

`pid_is_value` / `pid_native` / `pid_box` 连接语言 heap 值与 owner 本地的 native 句柄。宽模式拒绝紧凑即时 PID fallback，目标查找核对完整 domain、incarnation 和 Actor/port namespace；compact/v1 模式沿用原表示。Self/Spawn/WhereIs/port.Open 的输出属于调用者 heap；相应调用点在可能 GC 后重新加载寄存器。

Spawn 在 child 发布或建立 link 之前完成返回值 boxing；失败则释放 child，不改变输出。code.Spawn 复用同一路径，并重新读取 module builtin 的寄存器地址。Request.From 与 Request 一次分配，避免额外 Self 分配使 Ref root 丢失。port.Open 成功后若 PID boxing OOM，则先关闭 port 再报告错误。

完整 From 通知可保存死亡对象的地址；Monitor/Link 在 Ref 分配可能 GC 前快照目标，普通退出则在 native Actor 释放前填入预留区域。无远程路由时返回 NoConnection 通知，不能把完整地址误映射到同槽位的本地 Actor。名称表不保存任何 language heap offset；target 退出删除名称，registrant 退出清除注销权限，防止私有 PID 回绕后权限复活。

新增 5 组运行实际内建指令的测试覆盖投递/名称、Spawn/回滚、跨 module Spawn/GC、完整信号通知、port 内建入口/回滚。含此前测试共 19 组，普通构建及 ASan/UBSan/LSan 均通过；默认 host/MCU 与宽开关 core 各 344 项。测试实际回绕 4096 次，再验证旧宽 PID 的 Send/Call 和旧 registrant 的注销权限不会复活。I/O driver 事件、PortEvent/poster/embedding 异步输出尚未包含在这项验收中。

## I/O 事件与 driver 消息输出

`PortEvent.gen` 在宽构建中为 u64，默认/MCU 仍为 u16。owner 在 `driver.open` 时调用 `port_event_generation`，得到该 VM 的完整 48-bit incarnation；GPIO 把它存入 pin 的 producer 快照。producer 只复制快照，不读取 owner 的可变代次表。`port_drain` 比较完整代次；open 失败前发出的事件也不再可用。计数耗尽后槽位永久退休。HAL 关闭仍必须等待已有 handler 结束，完整代次并不替代这个生命周期契约。

`pid_msg_words` / `pid_msg_put` 在 owner 线程把当前 native PID 写成消息内完整对象，不分配 Actor heap，也不触发 GC。port 的 int 事件、stream Chunk/Done、hostnet Accepted/Closed、内置 TCP Accepted、BLE Post 和 embedding Post/预留 Closed 已接入。消息字数、mailbox 计费、BLE/TLS 的开端口余量和 TCP 的控制事件余量包含宽对象。预留 Closed 在 port 仍打开时构造，之后不再根据 private handle 重建 From。

inline Post 的长度在窄化为消息 u16 字数前验证；命名 Post 不携带宽 From，仍可接收公开的最大长度 262080 B，host port 的大 payload 沿用 Bytes handle。宽 inline Post 的额外身份不能使分配长度截断。

当前宽值测试共 22 组，新增 generic PortEvent、真实 GPIO、driver 消息三组，覆盖实际 4096 次复用、失败 open、代次耗尽、旧 Closed、GC、OOM、mailbox 额度与最大消息边界；正常和 ASan/UBSan/LSan 通过。另有 11 项 hostnet 回归（10 项既有紧凑 fixture、1 项新宽 fixture），新测试在两个完整 domain 间通过真实 TCP 验证 Accepted、Chunk、Done、Closed 的本地完整 port 身份，并拒绝另一 VM 解析。这里传的是 TCP 数据，尚未实现 peer Actor wire。

## 宿主完整代次与兼容 ABI

新增独立 `gogo_port64`、`gogo_port_driver64` 及 `gogo_register_port64` / `gogo_port_emit64` / `gogo_port_close64` / `gogo_poster_port_post64`。它们标记为 `GOGO_EXPERIMENTAL`，不修改旧 `gogo_port`、driver 结构体或函数签名。无宽支持的构建返回 Unsupported；宽构建允许预先注册，open 时要求 driver 与 VM 身份 profile 匹配。宽 VM 不调用旧式 driver，也不解析旧 token 为当前 port。

token 内部为完整 48-bit incarnation 与 16-bit index，最大代次可用，之后槽位退休。**token 是 VM 内的宿主句柄，不是跨 VM 地址**：调用者必须保存它与 issuing VM/poster 的配对；完整跨 domain 的语言 port PID 仍包含 52-byte 身份。poster 持有所属 VM shell 的引用，VM 销毁后只会返回 Closed，不能转而命中新 VM。producer 只保存 token，不读 owner 的 VM/port 表。

宽构建的 InboxNode 保存 u64 token 和显式 namespace 标记，不能用数值大小推断接口版本：例如 `0x80000000` 可以同时是合法的旧 token 与宽 token。owner 投递时先按标记选择解析路径，再验证完整 incarnation 和 driver 类别。默认/MCU 的节点字段宽度和 HostPort callback 存储大小不变。

宽 host port 的预留 Closed 在 open 时计入 Actor/VM 配额，临时预留一直保留到 callback 与 held-event 投递结束，随后交给通用 port 层持有；Handoff 转移，失败/关闭归还。这样 open 中的 emit 不能占用 terminal 的预留空间，导致 open 返回失败时却泄露已发送事件。Closed 仍在关闭时无需分配、在普通 mailbox 额度之外入队。

6 组宿主测试覆盖注册/profile 拒绝、inline/Bytes-handle 消息、Handoff、失败 open、OOM、关闭与嵌套关闭、4096 次实际复用、token 数值碰撞、最大代次退休、精确额度边界、24 轮 poster/free 并发，以及编译器生成的 gogo 程序的 Open/Send/Receive/Closed 全链路。普通、ASan/UBSan/LSan 和 Clang TSan 通过。现已改用公开的预加载配置，真实程序以宽模式编译，并重新通过普通与 ASan/UBSan/LSan。原 embedding 回归 53 项、稳定 C ABI 符号/链接、Go binding 普通/race、board-port 回归通过。Go binding 仍是原 compact API；本轮新增的是 C embedding 宽配置接口。

## 宽 codec 与 Ref 协商

native 宽 `PeerCodec` 不接受 compact registry，要求 begin/identity/finish 三个准入 hook。codec 做身份格式、完整本地 liveness、Ref 宽度及 self Ref 校验；真实 READY/session/第三方路由和 export 权限由 policy 提供。hook 只能在 owner 上运行，不得改 heap/entities 或 yield；begin 失败自行撤销，finish 不得失败/分配。VM 级 busy guard 覆盖同 VM 的所有 codec。重复的 kind/address 每值只准入一次，缓存最多 77 项，与帧字节上限对应，不限制累计来源。

native 宽模式可使用协商后的 Ref48 或 Ref64，值和 outer reply serial 都检查范围。最后一个 Ref64 发出后 VM 仍能转发旧值；普通 self Ref，包括 reply payload，始终拒绝。port PID、private compact PID/Ref 不进入宽 wire。外层 reply 的 caller、pending、instance/session 验证和 signal/transport 预算必须在调用 codec 前完成。

8 组真实 VM codec 测试与 ASan/UBSan/LSan 通过，包含 full PID round-trip/4096 次复用、Ref64/48、own struct/GC、失败回滚、重入、compact 互操作、帧预算，以及同时导入保留 5000 PID 和 65537 Ref 来源。宽 fuzz 在两种 Ref 宽度、reply 及 OOM/quota 注入下完成 390,931 次输入，无发现。测试 policy 只有 exact-domain allowlist 和事务计数，不是网络认证或生产权限系统。

## 现有 native 保存者的生命周期证明

private `Actor.id`/`Port.id` 仍是内部紧凑句柄，不能作为长期异步身份对外返回。核对范围是当前内置实现；新增 peer dispatcher 的存储不自动继承此结论。

| 保存者 | 有效寿命与释放位置 | 宽模式约束/证据 |
|---|---|---|
| Actor table/run queue | scheduler 先 pop 再执行/退出；失败 Spawn 尚未 push；shutdown 后不再调度旧 queue | `actor_free` 释放 heap/extra/module 后结束实体；新 Actor 清零 flags，公开地址用 sidecar incarnation |
| module holders 的 Actor slot | `module_actor_exit` 在 `actor_free` 内移除所有 holder 并减少 live；owner 中途不 yield/reenter | slot 可用于当前实体的占用记账；不是跨寿命授权 token |
| Bytes holder、port-held Bytes、StreamOut | holder 属于 `ActorExtra`；port close 先释放 pins，`actor_extra_free` 调用 `bytes_actor_exit`；Msg 独立持有 refcount | 无裸 Actor PID 跨寿命；Handoff 转移 pins/charge；TCP orphan 只保留 Bytes message refs，不保留已关闭 port |
| Link/Monitor 两侧 peer | `actor_exit` 在释放 slot 前 `unwind`，同步移除另一端 node；未发布 Actor 的 `actor_extra_free` 也 unwind | 完整通知预留后填入死亡对象地址；不存在仅靠 private gen 延迟发现的存活 peer 项 |
| Timer target/owner | 退出时 `timer_cancel_actor` 删除 wakeup/目标 timer；creator 退出则清 owner/charge，目标可继续收到消息 | 创建时死目标固定 nil；完整 Ref serial 不复用；已有回绕、取消、OOM 测试 |
| Names target/registrant | 目标退出删除项；registrant 退出清 `by`，不保留未来注销权限 | WhereIs 按当前存活目标 boxing 完整地址；实际回绕测试已覆盖 |
| Port owner、driver PCB/PortSource.ctx | owner 退出先 `port_close_owned`；close 清 PCB、source 或 port 指针；Handoff 先取得新 owner 资源 | UDP/listen 清 PCB；TCP orphan 将 port 置空；TLS close 先清上层连接；hostnet 清 HConn；输入/screen close 清状态或 source |
| GPIO/BLE/HAL producer | GPIO 捕获完整 PortEvent gen；HAL close/stop 完成后才复用输入状态；BLE stop 后锁内清队列 | 完整代次不替代停止/等待已有 callback；设备真实运行未作为本机已验收 |
| Embed host callback/poster | driver64/emit64/close64 完整代次；InboxNode 带 token namespace；poster 固定 VM shell | 迟到 post、32/64 token 数值碰撞、VM 销毁并发和完整 incarnation 退休已有测试 |
| NetState subscribers | 延迟清理，可跨 Actor 寿命；新增 `sub_generation[]` 在宽构建记录 48-bit incarnation | report、Subscribe、owed retry 都经完整校验；3 场景各实际回绕 4096 次并通过 ASan/UBSan/LSan |
| Worker main 判定 | 原来保存 private PID 会跨 main 寿命；现在标记初始实体 `AF_HOST_ENTRY` | 标记不继承，实体释放即结束；slot 0 实际复用 4095 次，child crash 不再使 domain 失败；7 组 worker 与 sanitizer/TSan 通过 |

NetState 默认四项在宽构建增加 32 B，固定状态由本机 3792 B 变为 3824 B，仍在 4096 B 预算内；compact/MCU 不增加字段。mic 的开端口预留也补上完整 From 的 14 words；独立 compact/wide fixture 验证 128/192-word 边界、拒绝 open 的回滚和实际 Chunk From。

网络订阅的新测试使用 tracked embedding allocator，完整释放 VM；既有 net 测试 harness 会遗留 arena，直接启用 LSan 的初次运行确实报告了泄漏，未将其算作通过或关闭泄漏检查。独立 fixture 的 3 场景、mic 的 2 场景最终 ASan/UBSan/LSan 均通过。

## 镜像与 C embedding 契约

`compiler.CompileWithOptions(..., CompileOptions{WideIdentity: true})` 与 `gogo build -actor-identity wide` 输出格式 15.9、`wide_identity` requirement 以及 own struct shape。默认 compile 和显式 compact 输出保持一致。宽编译拒绝 v1 `gogo/node`；配置好的宽 VM 的 boot/hot loader 也拒绝 `node` requirement。

能力名使用无点的 `wide_identity`，遵守项目将带点名称永久留给第三方驱动的既有保证。它与 `float` 一样保留为 runtime requirement，同名宿主 driver 注册被拒，board driver/mount 也不能绕过加载检查。VM 仅编译了宽支持还不够，必须已经安装 native profile。

独立 experimental `gogo_set_wide_identity` 接受 56-byte size-first 配置，复制 PeerID、PeerBoot、DomainID 和 DomainBoot；PeerID、PeerBoot 和 DomainBoot 非零，DomainID 可为零。调用方负责跨重启的实例唯一性。配置一次，须在成功 load 前，不能更换；OOM 不留下部分身份。VM shell 保存配置，在错误镜像或分配失败导致的 VM 重建后恢复；重建失败清空 VM/释放分配，避免下一次加载看到半配置的 table 而跳过初始化。

`gogo_config` 仍是 64-bit ABI 的 72 B / 32-bit ABI 的 64 B，旧函数和 driver 不变。宽构建增加配置存储，默认/MCU VM shell 不增加这些字段。默认构建对配置接口返回 Unsupported。该调用授权本地语义，端口仍按 grant 检查；网络信任、认证、READY 和路由不由身份字节赋予。

新增 profile 的 5 组宽测试和 3 组 compact 测试，覆盖配置参数/复制/不可变性/OOM、两个 loader、同名 driver/mount、24 个分配失败位置与重试，以及真实编译程序的 Spawn/Call/Reply。普通与 ASan/UBSan/LSan 通过。完整跨 peer 能力协商仍未验收。

## Peer pending / watch / export 保存者

原生宽 dispatcher 已接入消息和 Actor 信号。它在 VM owner 中持有有界 route/pending/watch/export 表；不会把 Actor、heap 或 table 指针交给 reactor。

| 保存者 | 准入与寿命边界 | 释放/迟到事件保护 |
|---|---|---|
| Call pending 的 `Actor *` | 只在 owner 访问，另存完整 caller ActorID、remote target ActorID、serial 和 route generation | reply、timeout、call_done、route down、released 清理；released 在 table/ActorExtra/free 前执行 |
| Watch 的 `Actor *` | 本地实体计费并持有预分配通知；完整 local/remote ActorID、serial、route generation | exited 先发送终止/取消，再删除元数据；released 兜底直接销毁。直接销毁先标 A_EXITED，避免控制失败清理另一关系时把待释放对象重新入 run queue |
| Route | 包含完整远端 DomainInstance、SessionID、connection incarnation；本地 token generation 不回绕 | 关闭先禁止准入，再清 pending/watch；旧 token 不能定位复用后的 route；关键控制失败清除同一准确连接承载的全部本 VM domain |
| Link edge serial | 每个 dispatcher 单调 u64，不占 language Ref；标明发起端，双方并发 Link 可各有一条 edge | Unlink/Exit 匹配具体 edge；旧 Exit 不能影响同 session 的新 Link；一侧死亡仅通知 pair 一次 |
| Export | 按 native slot 保存完整 incarnation；Call/Monitor/Link/Kill 的 From 或编码 PID 在完整 transport admission 后发布 | Actor released 撤销；断链不清本地身份；实际 4096 次 slot 复用测试继续拒绝旧地址 |
| Down/Exit / failed Reply | 在建立关系/调用时分配，计入相关 Actor 配额；Down Ref 使用本地完整来源，From 使用远端完整地址 | 断链无需分配 VM 内存；即使 host allocator/VM cap 拒绝分配仍可通知，消息成为 mailbox 自己的 charge |

原生宽 Ref64 最后序号、Ref48 拒绝、Demonitor 后迟到 Down、同 session Unlink/relink、双向 Link 去重、跨 session 控制、控制 OOM/Full、一个连接多个 domain、直接销毁和真实三 VM TCP 的对应路径均有单元/程序回归。共享连接跨 worker 的控制器、credit、生产监听/发现和大规模容量验收仍未完成。

## 接下来的实现顺序

1. 把已验证的 dispatcher/session 接入生产配置、listener/static dial 与 worker 控制器；补齐实际 peer 重启和跨 profile 能力边界的完整部署回归。
2. 完成共享连接跨 worker 的 domain multiplexing、credit、恢复，以及容量/churn/长期 OOM/GC 验收，才开启完整宽 server profile。

06-W 仍未完成，07–11 的网络、恢复、复用与最终性能验收也不因此缩减。
