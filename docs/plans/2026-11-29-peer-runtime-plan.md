# 固定分片与对等 Actor：开发拆分与进度

创建：2026-11-29。开发基线：`e3c625a`。设计依据：[对等 Actor 与多核运行时](2026-11-29-peer-runtime-design.md)。

## 已确定的边界

- 固定 VM 分片是长期架构。Actor 所有权固定，创建时的放置策略可优化，不做共享 VM work stealing。
- 一个 worker 独占一个 VM；所有跨线程访问通过有界、带 generation 的宿主消息。MCU 继续使用现有单线程路径。
- I/O 层和执行层分离。初始后端为独立 reactor，但接口不绑定线程数量、NUMA 布局或具体 poller。
- 服务器进程之间对等直连；物理连接按进程复用，domain 不组成 W×W socket 网格。
- v1 和 v2 独立版本、独立入口。P1 的 fail-close、OOM fail-stop 和 at-most-once 是回归基线。
- 每个任务交付可测试结果；底层组件通过不等于 peer/multicore 产品完成。API/CLI 只有实现后才进入使用手册。

## 依赖图

```mermaid
flowchart TD
    S00[00 架构与基线] --> S01[01 hostnet 每 VM 状态]
    S00 --> S02[02 性能与观测基线]
    S01 --> S03[03 宿主 buffer 与有界 inbox]
    S03 --> S04[04 异步 transport 与 reactor]
    S04 --> S05[05 固定分片执行器]
    S00 --> S06[06 v2 身份与帧 codec]
    S06 --> S07[07 静态 peer / 远程 Actor 操作]
    S07 --> S08[08 认证、发现与会话恢复]
    S05 --> S09[09 domain 复用与进程内 transport]
    S08 --> S09
    S09 --> S10[10 放置、配额与服务生命周期]
    S10 --> S11[11 故障、性能与兼容验收]
    S02 --> S11
```

两条依赖线可以独立验证，但每次只宣称已经完成的任务。实现顺序先 00/01，再推进 02 性能基线与 03 线程边界；两者均验收后接入 reactor。允许先完成一个最小垂直链路，避免长期维护尚未接入的底层框架。

## 工作包

### 00 — 架构冻结与已有修复验收

- [x] 固定分片定位为长期架构，更新设计文档。
- [x] 确认 P1 已提交为 `e3c625a`；[既有记录](2026-11-29-dist-p1.md)包含 host/MCU、sanitizer、Go 与 Cardputer 实测。
- [x] 确认仓库要求的 Go 1.27.1 本地可运行。
- [x] 建立本轮变更范围与验证记录，见文末。

已有记录是前序工作的证据；本轮不把它标成重新执行的测试。

### 01 — hostnet 每 VM 状态与生命周期（首个实现任务）

涉及 `platform/unix/hostnet.{c,h}`、CLI 的 wait adapter、hostnet/carrier 测试、Makefile。

- [x] 去掉连接表、poll scratch、accept handoff 与 VM 指针的进程级可变状态。
- [x] 状态通过 VM 的 source context 归属实例，不增加 MCU VM 字段。
- [x] 明确 install 失败、重复 install、shutdown 和资源释放契约。
- [x] 将单 CLI 的 `platform_wait` 适配留在 CLI；hostnet 提供显式 VM 参数的 fd 枚举。
- [x] 覆盖同进程两个 VM 同槽位 TCP/监听/carrier 不串数据、关闭互不影响。
- [x] 覆盖不同 owner 线程驱动各自 VM；保留现有 7 个 carrier 故障回归。

验收：实例隔离测试、分布式 C/Go 回归和内存检查通过；线程检查报告真实结果。此任务仍是同步 owner-thread hostnet，不能称为已经有 reactor 或多核 CLI。

### 02 — 可重复的性能与观测基线

涉及独立 benchmark fixture、运行脚本与结果格式，不修改语言行为。

- [x] 单 VM CPU/Actor 调度：均匀 runnable Actor、sleeper/timer、热点分布。
- [x] 本地 Send、远程 Request/Reply、codec、当前 star relay 分开测量；网络调用使用 Go 参考客户端，口径见记录。
- [x] 报告实际发起率、完成率、失败/超时、p50/p99/p99.9、RSS、每线程 CPU；不可区分的网络丢弃显式记为 unknown。
- [x] 明确样本硬件、工具链、编译参数、预热与测试时长；JSONL 结果与两轮样本已保存。

验收：同配置可重复运行，失败请求不被统计遗漏；只建立比较基线，不先承诺性能倍数。

### 03 — 宿主 buffer、有界 inbox 与关闭协议

拟新增 `runtime/server/` 的平台中立接口及 POSIX 实现；参考现有 embed inbox/poster。

- [x] buffer 生命周期不依赖 Actor heap、VM allocator 或 Bytes handle。
- [x] inbox 同时限制条目与字节，处理中 batch 仍计费。
- [x] 入队发布、失败回滚、消费归还完整定义；owner 不被外线程直接修改。
- [x] wake latch，无丢唤醒；SessionDown/Shutdown 预留可靠终止状态。
- [x] generation、停止接收、producer 引用归零与最终释放契约。

验收：多 producer 顺序、额度、OOM、publish/close 竞争、sleep/wake 竞争；TSan 与 ASan/UBSan；无无限等待。

### 04 — 异步 transport 与独立 reactor

涉及 host transport 接口、POSIX poller 与 carrier adapter。

- [x] worker 提交 TxFrame；reactor 返回 RxFrame/terminal，禁止直接调用 VM codec/heap/port_close。
- [x] fd、收发 buffer、partial write 与连接 generation 归 reactor。
- [x] 保留完整帧接收契约；队列拒收/partial write 后失败立即使 session 不可发送。
- [x] 初始一个 reactor + 一个 VM 的端到端链路；实现可替换的 poller 接口。
- [x] 实现 Linux epoll/macOS kqueue 与简单 poll 后端。epoll/poll 已在本机执行；kqueue 真机验证待 macOS CI，不计为已通过。

验收：真实 socket echo/Call、半关闭、慢读、短写、OOM、fd 复用与关闭竞态；测出额外线程交接成本。此阶段只完成 I/O 分离。

### 05 — 固定分片执行器

新增 `runtime/server/worker.h` / `worker_posix.c` 与 `platform/unix/server_main.c`，独立 `gogoserver` 启动模式。

- [x] N worker 独占 N VM；有限 vm_step budget，inbox/timer/Actor 时间片公平推进。
- [x] 每 domain 明确入口与配置，禁止无说明地重复执行原 main。
- [x] domain boot generation、启动成功/失败、局部退出与进程 shutdown。
- [x] CPU 软配额、可配置 worker 数、Linux 绑核/NUMA CPU 亲和性接口；不自动绑定，不承诺严格内存绑定。
- [x] 独立 domain 调度探针，区分 reactor 存活与 worker 进展。

验收：多个真实 VM 同时执行任务；一个 CPU 忙 domain 不阻止其他 domain；shutdown 与异常路径无串状态、悬空指针。

### 06 — v2 身份、能力与帧编解码

涉及 `runtime/dist/` 中独立 v2 模块与协议测试；v1 格式保持。

- [x] PeerID/PeerBoot、DomainID/DomainBoot、64 位 ActorID/RefSerial、SessionID 的 wire 类型与边界。
- [x] 独立 magic/version、双方能力交集、固定长度上限、64 位序号的 codec；认证与 READY 状态机仍属于 07/08。
- [x] 独立 VM codec 中完整实例贯穿嵌套 PID/Ref；door ActorID 0；registry 导出 ID 不复用。
- [x] 独立紧凑 proxy/origin 表的容量、generation 退休与耗尽行为。
- [x] 真实 VM 生命周期绑定：Actor 释放自动清 export/door、分配时 Ref48 耗尽保护、重连保留 origin；尚未接入 server 的 peer dispatcher。
- [x] 容量决策：大型、长期运行的 server 生产模式要求宽 PID/Ref；已拆出 06-W 对象/GC/ABI 子任务，紧凑模式只用于容量明确的实验。

验收：确定性 wire vectors、跨节点 PID round-trip、第三方引用、伪造 Ref、错版本、截断、超长与 fuzz；计数边界明确。

#### 06-W — 服务器宽 PID/Ref 与强实例身份（生产准入）

- [x] 审计现有 `actor_lookup(Vm *, term)`、Actor.id、消息系统和内建操作；选定完整身份的不可变堆对象，解析必须携带所属 Actor 上下文。见[表示决策与接口审计](2026-11-29-peer-wide-identity-audit.md)。
- [x] 宽 PID/port PID/Ref 值层：TYPEIS、EQ/NE、B_CMP、打印、raw 对象扫描、GC、跨模块 Msg/Reply 复制；默认关闭的实验构建开关，完整 server profile 未启用。
- [x] 本地完整地址与生命周期基础：Actor/port 每槽 48-bit incarnation、满额退休、上下文查找、door 不重绑；完整来源 Ref64 构造/校验。
- [x] 本地宽 Ref 消费链路：MakeRef、Monitor/Down、SendAfter/CancelTimer、Demonitor、Call/CallErr/Reply 的 Ref64 处理与来源检查。
- [x] 本地 PID 内建边界：Self/Spawn/code.Spawn、Send/Call、名称、信号、port 内建入口；Request/Down/Exit 的完整 From、GC 与 boxing OOM 回滚。
- [x] PortEvent/GPIO 完整代次与 driver 消息完整 PID：port int 事件、stream、hostnet/TCP、BLE、embedding Post/预留 Closed。
- [x] 公开宿主 token 兼容扩展：独立 experimental driver64 / emit64 / close64 / poster_post64；完整代次、队列 namespace、失败回滚、Handoff/预留 Closed 计费；编译器生成程序全链路和 poster/free 并发回归。
- [x] native 宽 codec：直接读写完整身份；可回滚的准入 policy、VM 级重入保护、Ref48/64 边界和 compact 互操作；真实网络认证与路由实现仍待 dispatcher。
- [x] 现有 native 保存者审计：module/Bytes/信号/timer/names/port/driver 的寿命约束；修复网络订阅和 worker main 判断的内部 PID 回绕，补齐 mic Chunk 的宽身份预算。硬件验证和新增 dispatcher 保存者另行验收。
- [x] 将宽值贯通 Actor/port 查找、内建操作、信号、timer、names 和 embedding 边界；完成 `wide_identity` / 格式 15.9 / build CLI / C embedding 预加载配置契约，默认与 MCU 保持 compact。
- [x] 对外本地 Actor/port 身份、Ref64 serial、导出 ID 有不回绕/耗尽策略；内部 private PID 仅在存活实体寿命内使用，需跨寿命保存的入口改用完整代次或实体内标记。
- [x] 与紧凑 profile 的显式能力协商和拒绝行为；MCU/v1 保留原表示和构建路径。见 [宽 profile 协商](2026-11-30-peer-wide-negotiation.md)。
- [x] 大量远程 Actor、来源 churn、counter 边界和跨 VM/跨 peer 回归；验证容量和新增内存成本（`test-peer-churn`，内存逐字节不变；单条目成本见 dist/peer README）。

该项不能以当前紧凑表单测通过代替。07 可以先验证容量受控的协议垂直链路；宽身份完成前不能宣布目标 server 生产模式或 11 最终验收完成。

### 07 — 静态 peer 垂直切片

先在单 VM host 上完成三节点真实直连，再接入异步后端。

- [x] 配置独立身份、监听地址和静态 peers；无中心 ID 分配。host 配置、持久身份与实际 listener/static-dial controller 已实现并验证。
- [x] 将 controller/domain mux、上下文和有界宿主收发队列接入固定 VM workers 与宽 profile；新增显式 `gogopeer --peer-config` 入口，保留 `gogoserver` v1。三独立 Linux 进程、每进程两 domain 的真实 TCP 部署验收通过；跨物理主机待验收。
- [x] 会话核心：规范方向、完整 nonce transcript、HMAC 双向证明/READY、单 outbound attempt、重复会话拒绝与精确 lease fencing；实际 controller 已接入。三 VM Actor 消息及固定 worker/真实多进程入口均已验证。
- [x] 原生宽 Send/Call/Reply：VM 指令 hooks、完整身份/实例/session 准入、export 和有界 pending；编译后的 gogo Actor 经真实 TCP 完成三节点收发。
- [x] Call 路径断链、超时、Actor 退出和提交失败清理；预分配失败通知在 OOM 时仍可唤醒调用者。
- [x] 原生宽 Send/Call/Reply/Monitor/Link/Unlink/Demonitor/Kill/GONE 与 export 权限；真实编译程序/TCP 已验证，`gogopeer` 入口已接通。
- [x] 原生宽路由、watch、pending 以精确实例和 session generation 索引；Link 另带不复用 edge serial。原生宽路径不分配 compact proxy。
- [x] 分发核心断链仅清理准确连接的相关 domain；其他 peer 正常，最后一个连接断开仍保留本地身份。共享连接跨 worker 的终止分发和清理 ACK 已通过队列饱和测试。

验收：A/B/C 业务直连，移除 B 后 A/C 正常；重启 B 不复活旧 PID；旧 reply/控制帧无法影响新实例。

### 08 — 认证、发现与会话恢复

- [x] 系统 CSPRNG、持久 PeerID、安全文件创建和进程独占锁：host 启动库及 `gogopeer` 配置入口已验证。
- [x] 证书 URI SAN 绑定 cluster/持久 PeerID；离线身份初始化、严格凭据加载及失败不更换身份。
- [x] host 双向 TLS 1.3，HELLO/READY 处于同一认证 channel，绑定 cluster/身份/版本/能力；独立 `gogopeer-tls` 入口与显式实验 HMAC，无降级。Linux 三进程 Actor 与 sanitizer/TSan 通过。
- [x] 基本自动发现直连：TLS join/bootstrap、多 seed、SELF/分页快照/提交 ACK、动态槽位、地址 CIDR 和状态输出；单 seed 周期同步、多 seed 的三进程双 domain Actor 基本测试通过。
- [x] 成员增量传播与反熵：有界 DELTA 广播、已发现 peer 的轮询快照同步已接通；四进程不同 seed 入口形成完整直连网格，Actor 调用和同步计数通过基本验证。元数据准入拒绝不会关闭健康直连。
- [x] owner LEAVE 广播与有界传输 shutdown drain：冻结源实例、关闭准入、排空已接受发送、按序 LEAVE、到期回收已接通；HMAC/mTLS 正常退出、动态 owner tombstone 和 credit 等待排空基本验证通过。业务停服和 native 回调强制终止不在此项承诺内。
- [x] owner revision、重复身份/名称冲突、候选地址与拨号额度。见 [身份诊断](2026-11-30-peer-identity-diagnostics.md)。核心、地址准入、动态槽位和拨号预算已接入；新增 active peer/domain 分页状态与名称冲突查询。Actor 名称服务与实例事件已接通；完整候选/重复身份诊断仍待实现。
- [x] 携带完整实例/session 的 domain 事件订阅：固定 512 条进程 journal、VM owner 等待式交付、明确的 EventsLost 缺口和 node Up/Down 投影；本地/远端重启、Ready/目录变化与订阅清理基本测试通过。
- [x] transport PING/PONG 心跳、有界退避+jitter 和静态连接清理 gate；心跳仅认可匹配的往返响应，有界本地 owner 停顿宽限，暴露超时/lag/RTT 指标。
- [x] domain 调度探针、跨 worker 清理 ACK 汇总与 channel credit；probe、真实 worker adapter、旧 route/宿主缓冲及未消费 grant 退役后的 ACK gate 已接通，wire credit 基本测试通过。

验收：冷启动、seed 全断、黑洞、分区恢复、误报、错证书/cluster、重连风暴与过载；任何状态都不暗示业务共识。

### 09 — domain 复用与进程内 transport

- [x] 一个服务器 peer 连接承载多个 domain，不产生 W×W 连接。每 peer 两个 domain 的三进程 Actor 测试确认每进程仅两条 peer 连接。
- [x] 同进程跨 VM 用内存 transport：直接预留目标 worker inbox、沿用宽值 codec/dispatcher，不经过 I/O owner 或 loopback TCP。三 VM 消息、信号、第三方 PID 传递及受控 domain 重启基本测试通过。
- [x] 宿主每 channel item/byte 额度、按帧轮转出队与有序 Actor 信号：进程 TX、worker RX 和本地直达均接入；预留/脱队 buffer 释放后才归还额度，基本测试通过。
- [x] 跨机器 ingress credit 协商/归还、发送端等额度及 wire 控制流预留预算：接收端先预留真实 buffer，再给最多 16 单位额度；普通/TLS 进程和暂停/恢复基本验证通过。发送端自身队列满、违规发送仍终止对应 peer 会话。
- [x] domain 重启/退出不清除其他 domain；连接失败精确终止全部相关关系。C 集成测试覆盖单 domain 重启、阻塞 owner、满队列和相邻 peer 持续工作。
- [x] worker 串行处理解码/邮箱；I/O owner 只处理边界、安全与传输。共享结构不含 VM/Actor/heap 指针；TSan 与 globals 检查通过。

验收：跨分片与跨主机执行相同语义测试；慢 domain、队列满与 domain 重启时故障范围符合文档。

### 10 — 放置、配额与服务生命周期

- [x] 保留 actor.Spawn 当前 domain 行为；factory 支持 key 哈希、VM run queue/子 Actor 占用和软/硬亲和性放置。目标本地 SpawnLink、有界容量、明确结果不明及旧实例隔离已接通；基本同 VM/跨 VM/跨进程验证通过。
- [x] node 名称明确到 domain；注册与业务 ready 分开，名称冲突不自动踢节点。peer 服务目录与 node wide Register/Unregister/Whereis/Self/Nodes 已接通；Listen/Connect 明确拒绝混用。08 的 peer 事件及 node Subscribe 投影已接通。
- [x] 全进程/peer/domain/inbox/codec/blocking pool 预算与可观察拒绝原因。见 [统一预算](2026-11-30-peer-budget.md)。
- [x] 代表性阻塞操作异步适配，任务输入/输出独立，不能后台访问 VM（主机名解析）。见 [blocking pool](2026-11-30-peer-blocking-pool.md)。
- [x] drain/shutdown/受控重建与应用级幂等恢复说明。见 [应用生命周期](2026-11-30-peer-lifecycle.md)。

验收：示例程序能按业务 key 分布工作，观测到热点；所有内存与等待有界；业务能区分执行结果不明与确定成功。

### 11 — 发布验收与基于证据的优化

- [x] v1 全量回归、MCU 编译/体积门槛、host 单 worker 回退。见 [兼容门槛](2026-11-30-peer-compat.md)。
- [x] 1/2/4/8/16 worker 与多 reactor 配置；同机/跨机、TLS、真实业务任务。见 [性能](2026-11-30-peer-performance.md)；多 reactor/多 I/O 线程未实现，列为后续。
- [ ] 24 小时混合负载、节点/domain churn、OOM、慢消费者、重连与 shutdown。
- [x] 容量审核：proxy、Ref origin、ActorID、channel 与内核 socket buffer。见 [容量与文档](2026-11-30-peer-capacity-docs.md)。
- [x] 根据 profile 做 hash 索引、batching、buffer pool、partial write offset 优化（profile 支持的 4 项已做；hash 索引、buffer pool、offset 经测量不需要）。
- [x] 更新已实现 API、配置、错误、运维指标和迁移说明。见 [peer runtime 参考](../peer-runtime.md)。

验收：发布说明给出实际验证环境和能力，不把短时微基准当作生产性能保证。

## 不纳入当前开发范围

共享 VM work stealing、透明 Actor 迁移、全局唯一 actor/自动状态复制、设备 v1↔v2 透明 PID/Ref 桥接、任意多跳路由、透明重放和 exactly-once。稀疏连接、多 lane、不可变大 buffer 共享由规模/性能证据单独立项。

## 当前执行记录

| 工作包 | 状态 | 本轮证据 |
|---|---|---|
| 00 | 完成 | `e3c625a`，Go 1.27.1，固定分片长期决策 |
| 01 | 完成，随消息闭环里程碑提交 | 7 个 hostnet 回归、ASan/UBSan/LSan、Clang TSan、C/Go 分布式回归通过 |
| 02 | 完成，随消息闭环里程碑提交 | 9 个场景，两轮 3 秒基线；JSONL 与测量口径已保存 |
| 03 | 完成，随消息闭环里程碑提交 | 10 个 inbox 测试；ASan/UBSan/LSan、Clang TSan、无可变全局状态检查通过 |
| 04 | Linux 验收完成并提交；macOS 待验证 | 单 VM reactor CLI、真实分布式回归、sanitizer、并发检查和四轮性能对照 |
| 05 | Linux 验收完成并提交；macOS 待验证 | 独立多 VM server、共享 reactor；7 组 worker / 2 组 Go 集成测试及 ASan/UBSan/LSan/TSan 通过，含 main 退出后槽位复用 |
| 06 | 进行中：wire/identity、VM codec、生命周期绑定已验证；06-W 的宽值、本地 PID/Ref、I/O、宿主接口、宽 codec、native 审计和镜像/C embedding 契约已完成 | 协议 9、紧凑 VM 10；宽值 22、hostnet 11、宿主 6、codec 8、订阅 3、mic 2；profile 宽 5 / compact 3；dispatcher/同机三进程链路已接通；大规模身份 churn 和容量验收尚未完成 |
| 07 | Linux 同机多进程静态切片验收完成；跨物理主机待验收 | `gogopeer`、`gogo/peer.Door`；C worker 集成 3 组、Go 进程/CLI 2 组；ASan/UBSan/LSan/TSan 及 v1/MCU 回归；Cardputer 真机 16 个 C 用例、64 次 Wi-Fi RPC 与 pump 2 项通过 |
| 08–11 | 进行中：08/09 基本链路与完整实例事件已接通，10 已接通 domain 名称、业务 Ready、分页状态、Actor 服务目录、node wide facade 和 factory 放置；按最新优先级先功能、后异常/稳定性测试 | 成员传播/直连、内存 transport、credit/公平调度、正常离开、名称冲突/Ready、服务目录、事件订阅及 factory 均通过基本验证；候选/重复身份诊断、统一预算、阻塞池、业务生命周期及最终跨物理主机/异常/性能/稳定性验收待完成 |

本文件随代码更新实际进度、执行命令、结果与限制，不仅记录计划。

### 01 实现与验证记录（2026-11-29）

实现：`HostNet` 私有状态挂在现有 `PortSource.ctx`，所有 carrier 操作由显式 VM 找到自己的连接表。`hostnet_install` 幂等并返回失败；`hostnet_uninstall` 拒绝释放仍有活跃连接的实例，关闭端口后移除 source 并释放宿主内存。`hostnet_pollfds(vm, ...)` 提供 owner-thread fd 枚举，进程级 wait hook 由单 VM CLI 安装和清理。

先运行双 VM 同槽位 TCP 回归，旧实现出现两次数据归属断言失败（`0 passed, 1 failed`）；重构后通过。最终 7 个测试覆盖 TCP/监听/carrier 隔离、一个 VM 关闭后另一 VM 继续收发、重复安装/卸载、source 槽位耗尽后的恢复、连接表增长、poll 输出边界，以及 4 个 owner 线程各 32 轮真实 socket/VM 生命周期。

| 本轮执行 | 结果 |
|---|---|
| `make BUILD=build/peer-runtime test-hostnet` | 7 passed，0 failed |
| `make BUILD=build/peer-runtime test-dist-c` | HMAC vectors；host 15、MCU 配置 15、carrier 7 全部通过 |
| `make test-hostnet-san` | 7 passed；ASan/UBSan，`detect_leaks=1` |
| `make test-hostnet-tsan`（GCC 13） | 编译通过，运行时启动失败：`unexpected memory mapping`，不能记为测试通过 |
| Clang 18 TSan，命令见下 | 7 passed，无 TSan 报告 |
| host 与 MCU 配置 `gogovm` 构建 | `-Wall -Wextra -Werror` 通过 |
| `go test -count=1 ./tests/dist/`，显式使用本轮两种 VM | 通过，42.265 秒；未启用 `GOGO_DIST_SCALE=1` 的可选容量极限测试 |

本轮发现原 Makefile 的 `TSAN_WNO` 位于 mbedTLS 条件分支内，无 TLS 构建无法使用已有的 GCC 原子栅栏警告兼容选项；已将该定义移到条件外。没有禁用数据竞争报告，也未改动 VM 栅栏。TSan 不建模独立原子栅栏，本测试的跨线程同步由 pthread mutex/condition/join 完成，各 VM 的事件状态由各自 owner 独占。

复现线程检查与 CLI 回归：

```sh
make CC=clang-18 BUILD=build/hostnet-tsan-clang \
  EXTRA_CFLAGS='-fsanitize=thread -fno-omit-frame-pointer' \
  build/hostnet-tsan-clang/test_hostnet
TSAN_OPTIONS=halt_on_error=1 build/hostnet-tsan-clang/test_hostnet

make -j2 BUILD=build/peer-runtime vm build/peer-runtime/gogovm_mcu
GOTOOLCHAIN=go1.27.1 \
  GOGO_VM="$PWD/build/peer-runtime/gogovm" \
  GOGO_VM_MCU="$PWD/build/peer-runtime/gogovm_mcu" \
  go test -count=1 ./tests/dist/
```

范围限制：这里只验证独立 VM 的 hostnet 实例可由不同线程驱动；同一个 VM 仍必须单线程访问。reactor、多分片 CLI、v2 peer 协议和 TLS 连接尚未实现。本轮 MCU 配置验证在 Unix 上运行，没有重新烧录硬件，也没有把既有 P1 的硬件记录算成本轮结果。

### 02 实现与验证记录（2026-11-29）

`make bench-runtime` 编译实际 gogo 字节码，运行 7 个 C 核心场景与 2 个真实 TCP 网络场景；`tools/runtimebench` 统一生成 JSONL。统计代码在 `internal/runtimebench`，网络基线在 `tests/dist/baseline_test.go`，普通回归默认跳过性能运行。每个失败或超时都计入尝试数和延迟分布，测试/子进程出错会使工具失败并保留已经产生的结果。

首批样本环境：Linux amd64、AMD Ryzen 9 9950X、GCC 13、Go 1.27.1、`-O2 -g`、32 个调度 Actor，每场景预热 500 ms、测量 3 s。连续两轮每轮 9 个场景全部执行，无失败/超时。数据与解释见[基线记录](../benchmarks/2026-11-29-runtime-baseline.md)，原始 JSONL 包含硬件、内核、编译 flags、二进制和字节码 hash、内存和 CPU。

验证：统计的失败计数与直方图边界单测、Go race 检查和相关包 `go vet` 通过；C 基准在 ASan/UBSan/LSan 下完成全部 7 个核心场景；正常构建完成 500 ms smoke 和两轮正式样本。

口径限制：这些是 closed-loop 基线，不把发起率当独立输入到达率，不用于证明过载 SLO。网络场景由 Go wire client 向真实 gogo echo Actor 发起 Request/Reply，包含参考客户端开销，不包含 gogo 调用端 `actor.Call` 的库开销。无法从超时判断请求/回复是否丢弃，因此网络 drop 数为 unknown。Linux 提供按线程 CPU tick 差值，其他平台缺失的观测明确标记 unavailable。第 11 项仍须覆盖多分片、真实应用、TLS、负载与长时间验证；没有删去这些要求。

### 03 实现与验证记录（2026-11-29）

新增 `runtime/server/inbox.h` 与 POSIX 实现，接口不包含 VM 指针。采用每实例 mutex 保护发布/关闭和计费，非阻塞 pipe 提供 poller 可用的唤醒；没有共享 VM 加锁或 work stealing。为什么不用现有 embed inbox：后者批量取出就归还额度，新队列必须覆盖 detached/in-flight buffer 的整个寿命。

约束已落实：

- 数据按 header+payload 和条目双重计费，先预留再分配；失败回滚、消费后释放都归还额度，free 完成前不归还。
- producer 和 reservation 独立持有宿主引用；owner 退出后拒收新发布，最后一个引用释放时销毁 shell，不等待/取消正在运行的线程。
- 每 session 预分配 terminal，队列满/OOM 仍可设置；首次原因保留，旧 generation 不能关闭新会话。
- slot 复用要求旧 terminal 已取出且所有旧 buffer 已释放，generation 严格增加；`UINT64_MAX` 耗尽不回绕。
- 有界 batch 之后 ack readiness，若仍有数据/terminal/关闭标记则重新唤醒；发布与 ack 共用锁，避免空检查与休眠之间丢唤醒。

10 个测试包含 6 producer × 2000 条消息的顺序与完整性验证，100 轮多 producer 关闭竞争，以及在 allocator 回调处用条件变量精确停住的分配/关闭和释放/归还额度竞争。结果：

```text
make BUILD=build/peer-runtime test-server                10 passed
ASAN_OPTIONS=detect_leaks=1 make test-server-san         10 passed
make CC=clang-18 test-server-tsan                        10 passed
tools/globals.sh --allow /dev/null runtime/server/inbox_posix.c
                                                       0 mutable globals
make BUILD=build/peer-runtime test-hostnet test-dist-c   既有回归通过
```

本轮再次用 `build/peer-runtime/gogovm` 和 `gogovm_mcu` 运行 `GOTOOLCHAIN=go1.27.1 go test -count=1 ./tests/dist/`：通过，42.296 秒。性能基线测试默认 skip，单独显式运行的两轮基线记录在 02；没有把 skip 计为性能验收。

完整接口契约、消费循环、资源边界和复现命令见 [`runtime/server/README.md`](../../runtime/server/README.md)。这一步仅建立宿主传输所需的队列/关闭原语，没有宣称 VM/reactor 的整体关闭流程已经接通。

后续工作包继续在目标范围内；下面记录 04 的实际接入。

### 04 实现与验证记录（2026-11-29）

实现位于 `runtime/server/reactor.h`、`reactor_posix.c`、`poller.h`、`poller_posix.c`和 Unix hostnet adapter。`--host-reactor` 隐含 `--host-net`，使一个 VM 使用一个独立 reactor；原来的同步 `--host-net` 仍可用。v1 listen/dial/握手留在 owner，连接接管后 fd 与 partial read/write 仅由 reactor 操作。此阶段没有多核 Actor 执行器、peer v2 或 TLS offload。

接入时补齐了两处时序边界：

- 旧 pump 可能已经读到下一帧的一部分。owner 在 resume 时取出并清空 VM 的半帧，复制到计费的宿主 reservation，reactor 先消费这些字节再读取 socket。2/4 字节长度前缀的逐位置切分、整帧 seed、1-byte I/O budget 均覆盖。
- `attach` 可能恰好落在 reactor 本轮 control 扫描之后。PENDING 状态下接受的发送必须保留到激活，不能当作已关闭连接丢弃。多 owner 压测发现并修复此问题，随后 reactor+hostnet 连续 50 轮通过。

完整帧接收前先预留 header+payload 额度，满则暂停读，释放后显式 kick；发送在全局和每连接两级计费，detached buffer 到最后释放仍占额度。正常 EOF 在 owner 消费既有完整帧后交付；错误、OOM、队列满立即禁用发送并产生预留 terminal。fd readiness token 和会话 generation 分开，均不回绕；外部控制 wake 在检查状态前 ack，防止丢唤醒。

| 本轮执行 | 结果 |
|---|---|
| C inbox / reactor / hostnet | 10 / 13 / 9 组通过；包括 attach 拒收时 fd/producer 所有权保留 |
| `test-dist-c` | HMAC；host 16、MCU 配置 16、carrier 7 通过 |
| reactor + hostnet 重复运行 | 50 轮通过，包含 4 owner × 32 轮/组的实例创建、收发、关闭 |
| `test-server-san test-hostnet-san` | ASan/UBSan/LSan，`detect_leaks=1`，通过 |
| `CC=clang-18 test-server-tsan test-hostnet-tsan` | 通过，无 TSan 报告 |
| 新 CLI，reactor `tests/dist` | 41.992 秒，通过，host 与 MCU 配置；包括 512 连接、70/300 节点场景 |
| 新 CLI，ASan/UBSan `tests/dist` | 45.749 秒，通过 |
| 新 CLI，Clang 18 TSan `tests/dist` | 47.894 秒，通过；未提供 MCU TSan 二进制，对应项跳过 |
| 同步 carrier `tests/dist` | 42.626 秒，通过 |
| 三个 server 实现的 global-state guard | 0 mutable globals，0 weak symbols |

检查范围说明：完整 CLI 沿用现有 `detect_leaks=0`，因为现有 board CLI 退出时保留 VM actor table/module 等进程寿命分配；先以 `detect_leaks=1` 实跑确认，non-carrier pump 也报告该已存在路径。新 inbox/reactor/hostnet 生命周期在 C fixture 中使用 `detect_leaks=1` 验证，不把 CLI 的 LSan 关闭说成无泄漏。Go launcher 现在会把子进程 sanitizer 诊断判为失败；pump 测试失败时也输出 stderr。

构建依赖已显式覆盖 server 源文件与头文件，防止只修改 reactor 后复用旧 VM 二进制。CI 新增 `make test-dist-reactor` 及 server/hostnet sanitizer 步骤，覆盖 Linux/macOS；本地只有 Linux，macOS 不能提前记为通过。

四轮同二进制性能对照已完成，见[交接成本记录](../benchmarks/2026-11-29-reactor-comparison.md)：direct 同步约 99k 次/秒、reactor 约 35k 次/秒；单请求 p50 从 9.47 μs 增至 28.67 μs，server CPU/完成数也明显上升。保留 opt-in，不宣称性能提升；后续需 profile 与多分片/并发负载验证。本地仍是工作树变更，未提交。

### 05 实现与验证记录（2026-11-29）

`worker_posix.c` 复用 embedding 层的分配跟踪和 VM 生命周期，由各 owner 创建、加载、执行、停止和释放自己的 VM。controller 只读宿主统计、发布 stop/probe；有限 `gogo_step` 默认每批 32 passes。空闲 worker 在 control wake、hostnet readiness 和 timer deadline 上等待；CPU 限额按每线程 CPU 时间的 100 ms 窗口计费，达到预算时仍可响应 stop/probe。它是协作式软配额，不能抢占阻塞的 native callback。

`hostnet_share_reactor` 为各 VM 建立独立 RX inbox、domain/boot 标签，并借用进程级 reactor。释放一个 VM 不停止共享 I/O；整体退出先关闭并 join 全部 owner，再 join/free reactor。新增真实 socket 测试释放第一个 owner 后继续通过第二个 owner 的连接发送。boot 严格递增；C API 支持终态 domain 用相同入口和配置重启，旧 stop/probe 返回 stale。

`make server` 构建独立 `gogoserver`。通过重复 `--domain ID:IMAGE.ggb` 明确入口，`--workers` 必须匹配显式 domain 数；`--config` / `--set` 配置各自业务，保留只读 `domain.id` / `domain.boot`。支持 CPU 限额、step budget、VM 内存上限、Linux CPU/NUMA CPU 亲和性；默认不绑核。NUMA 接口仅在 VM 分配前限制 CPU 集合、利用普通 first-touch，不设置严格内存策略。无效亲和性只使对应 domain 失败，非 Linux 显式绑定返回 `ENOTSUP`。

独立 probe 验证了“reactor 存活，但某个 worker 的宿主回调停住”的情况。worker ACK 代表控制循环响应，与业务 ready、Actor 进展分开；step 次数、最近 step 时间、CPU 时间、VM 内存峰值单独观测。CLI 输出带 domain/boot，并响应 SIGINT/SIGTERM。一个 domain 启动失败或 main crash 不会结束其他 domain。

| 本轮执行 | 结果 |
|---|---|
| `make BUILD=build/peer-runtime test-server-workers` | 6 组 C 测试、2 组 Go 集成测试通过；包含 Linux 显式 CPU 绑定 |
| `make test-workers-san` | 相同 C/Go 路径通过 ASan/UBSan/LSan，完整新 server 使用 `detect_leaks=1` |
| `make CC=clang-18 test-workers-tsan` | 相同 C/Go 路径通过，无 TSan 报告 |
| `test-hostnet`、`test-hostnet-san`、Clang 18 `test-hostnet-tsan` | 10 组均通过，包含共享 reactor 局部 owner 退出 |
| C dist / carrier / inbox / reactor | host 16、MCU 配置 16、carrier 7、inbox 10、reactor 13 通过 |
| classic `tests/dist`，同时提供新 server | 42.302 秒，通过 |
| reactor `tests/dist`，同时提供新 server | 43.051 秒，通过 |
| worker global-state guard / Go vet / diff whitespace | 通过；worker 无可变全局状态、无 weak symbols |

Go 集成在同一进程启动两个真实 TCP Actor 服务和一个 CPU 忙循环 VM，两个服务经共享 reactor 分别完成 Request/Reply；关闭一个连接后另一个继续服务，整体关闭没有悬空引用。C 测试覆盖 busy/timer/idle、公平性与配置隔离、boot 重启、局部坏字节码/绑核失败/main crash、20% CPU 限额、停滞 owner 探针，以及 32 轮快速启动/退出。CI 已增加 worker 正常/sanitizer/TSan 步骤；macOS 尚未实际执行。

另做了无网络、每 VM 一个忙 Actor 的 1/2/4 worker 短时测量：每秒 step 调用 2075/4219/8029，对应 owner 合计约 1/2/4 核 CPU 时间，证明独立 VM 确实可并行执行。它不包含 TLS、网络、跨分片消息或业务吞吐，不能替代 11 的性能验收；[测量口径和原始数据](../benchmarks/2026-11-29-worker-smoke.md)已保存。

构建与使用命令见 [`runtime/server/README.md`](../../runtime/server/README.md)。这一阶段实现多 VM 执行，但通信仍是 v1；跨 domain Actor 地址、进程内消息 transport、单 peer 连接承载多 domain 仍属于 06–09。CLI 输出回调可能受慢管道阻塞，异步 blocking pool 与全进程综合预算属于 10。代码仍在工作树中，未提交。

### 06 当前实现与验证（2026-11-29，未完成整阶段）

新增 `runtime/dist/peer/protocol.{c,h}`：显式 little-endian 44-byte DomainInstance、52-byte PID/Ref 身份，固定 112-byte `GGP2` HELLO、能力交集、Ref48/64 协商、4096-byte 最大整帧、40-byte 帧头和 64 位连续序号。SessionID 绑定按拨号/接受角色排序的完整 HELLO transcript。HMAC 模式绑定长度、session、方向、序号和全部内容；TLS 模式留给已认证 TLS 的 application data，不再叠加 MAC。此模块不提供握手认证、证书或 READY，不把 transcript hash 当身份认证。

新增 `registry.{c,h}`：worker 单 owner、调用方预分配有界数组。导出 ID 从 1 单调增加，0 仅表示 door；proxy 绑定完整实例和 session，不做 LRU，generation 4095 后永久退休；Ref origin handle 在整个 VM 生命周期内不复用，普通值禁止导入本 domain 的 Ref。第三方 PID 需要自身精确实例的已认证 direct route。返回本地的 PID 必须有存活 export；未知/已退出 export 不变成另一个 Actor。

新增 `value.{c,h}`，读取真实 Actor heap/模块常量，解码为真实 Msg 并按邮箱配额入队；嵌套 PID/Ref 使用完整 52-byte 身份，支持整数、float、字符串、Bytes、切片和 struct。own struct 必须匹配编译器的名字、字段数和 shape；不接受旧的无 shape 表示，fixture 显式导入 `gogo/node` 以启用现有编译器的 shape 元数据。Bytes handle 转成独立字节，源 VM 释放后目标仍能读取。跨 VM 接收、GC、再转交均已验证。

新增有界 `PeerTransaction`，最多记录 77 个新身份对应的旧槽内容。大小/语法/类型检查期间只保留 owner 内的暂存状态，整条值成功编码或 Msg 成功入队才提交；截断、尾随字节、代理/origin 满额、内存失败和邮箱拒收均恢复 slot、generation 与 counter。事务期间普通变更 API 拒绝重入。既不复制整张表，也不为每个身份单独分配；失败输入不消耗永久 origin handle 或退休代理槽。

新增 `vm.{c,h}` 与 core 的可选 `VmIdentity` 生命周期策略。`peer_vm_attach` 在接收 peer 值之前绑定新 registry，codec 拒绝未绑定/错配的 VM。Actor 正常退出及低层释放都会在槽位可复用之前清 export；door 一旦退出，其 ActorID 0 在该 domain 实例内永久失效。实测真实 VM 槽位完整回绕 4096 次（slot 0 为 4095 次）后，旧 wire ID 仍不能返回新 Actor。绑定不可随 node agent/session 重建或替换，断线保留 Ref origin；它必须与 VM 一起存活和销毁。

`heap_new_ref` 在分配前检查 Ref48 上限，最后一个有效序号可用，之后返回 `actor.SystemLimit`（13、`system_limit`），不递增、不侵入 origin handle。MakeRef、Call 两个 builtin、Monitor 和 SendAfter 均传播该原因；OOM 不消耗序号。未绑定的普通 VM 在 u64 用尽后也永久停止，不重用 0/1。绑定与 v1 node 打开互斥，并冻结 port cap，防止 proxy/port 槽范围改变。只增加每 VM 一个可选策略指针，不增加每 Actor 字段，不改变现有 term/字节码对象格式；MCU 真正固件的体积门槛仍待工具链验证。

容量审计结果：默认 1024 ports 时，当前 term 仅剩 3072 个远程 proxy 槽；即使没有 ports 也无法超过 4096。Ref 高 16 位最多容纳 65535 个历史来源；以 1024 个远程 domain 每日重建且持续导入 Ref 为例，约 64 天耗尽。Ref48 分配边界已经修复，但当前 VM 本地 PID 的 12 位 generation 仍可回绕，旧本地 PID 仍可能别名。因此宽身份仍是 server 生产准入的 06-W 子任务；紧凑生命周期保护没有解决全部容量与本地身份问题。

| 本轮执行 | 结果 |
|---|---|
| `make BUILD=build/peer-runtime test-peer-c` | 9 组通过，增加事务 commit/abort、重入拒绝和 journal 上限 |
| `make BUILD=build/peer-lifetime-values test-peer-value` | 10 组通过，新增真实 Actor 退出/槽回绕、Ref48 耗尽与绑定/重连边界 |
| `make test-peer-san` | 9 + 10 组通过，ASan/UBSan/LSan，`detect_leaks=1` |
| `make BUILD=build/peer-lifetime test-c test-c-mcu` | host/MCU 配置各 342 项通过；含 u64 耗尽、OOM 不消耗序号、5 种实际 builtin 传播 SystemLimit |
| `make test-c-asan` | host/MCU 配置各 342 项通过；沿用 core 测试现有 `detect_leaks=0`，不等同于全 VM LSan |
| Python stdlib 独立 golden vectors | HELLO、SessionID、HMAC frame 与 C 固定预期一致，可重复生成 fuzz seeds |
| Clang 18 `fuzz-peer`，30 s 配置 | 实际 31 s，6,590,762 输入，无 sanitizer/fuzzer finding；cov 174、feature 322 |
| Clang 18 `fuzz-peer-value`，30 s 配置 | 实际 31 s，1,116,665 输入；每次创建/释放真实 VM，拒收状态回滚、接收/GC/编解码往返；cov 599、feature 1671，无 finding |
| 生命周期绑定后的 `fuzz-peer-value`，10 s 配置 | 实际 11 s，394,918 输入；cov 605、feature 1477，无 finding；短时回归不能代替长期验收 |
| protocol/registry/value/vm global-state guard、全 runtime globals、check32 | 通过；无可变全局状态、无 weak symbols；32 位语法/结构检查通过 |
| v1 `test-dist-c` | HMAC、host 16、MCU 配置 16、carrier 7 通过 |
| `test-server-workers` | 6 组 C + 2 组 Go 通过 |
| 全量 `make test-go`，无 TLS / 带 mbedTLS 两种构建 | 均通过；带 TLS 构建 `tests/net` 6.743 s、`tests/dist` 42.436 s；独立确认 `--has-tls` 成功 |
| `distsize` | 跳过：当前 PATH 无 `xtensa-esp32s3-elf-gcc`；没有记为体积验收通过 |

新文件在独立子目录，未加入现有 v1/MCU 的源文件 wildcard，也未接入 `gogoserver`。当前已验证真实 VM 值、邮箱和 GC 路径，但还没有真实 peer 网络会话；reply Msg 的构造测试不代表已经验证远端 reply 的权限和 pending/session 匹配。协议字段、约束与复现命令见 [peer README](../../runtime/dist/peer/README.md)。新增测试加入标准 `make test`，sanitizer/global guard 及 Linux 短时 codec fuzz 已加入 CI；远程 CI/macOS 尚未执行。

全量回归同时补齐了新 reason 的编译器常量一致性检查，并修复 `TestTLSEchoECDSA` 的跳过顺序：无 TLS 构建先检查能力，再注册握手结果的 defer 断言，避免 Skip 后被断言误报失败。带 TLS 回归使用仓库已有的 `build/p1-deps/mbedtls` 源码，实际握手测试通过；这仍是既有 TLS 的回归，不代表 v2 peer 认证已经实现。

下一步依次推进：

1. **06-W 宽身份**：完成上述表示审计和对象/GC/ABI 改动，验证生产容量门槛。
2. **07 垂直链路**：把已验证的 wire/registry/codec/VM 生命周期策略接入静态 peer 会话状态机和真实 Actor 操作；双向 READY、reply/watch 权限与旧 session fencing 均需实际实现。

### 06-W 当前实现与验证（值层完成，完整宽 runtime 未完成）

已记录[宽身份表示与接口审计](2026-11-29-peer-wide-identity-audit.md)，选择 32-bit heap ref 指向 56-byte 的完整身份对象。新增 `runtime/vm/wide.{c,h}`，PID、port PID 和 Ref 分别使用 runtime-only kind 13/14/15。身份 raw bytes 不参与 GC 扫描，也不保存 origin/proxy 索引；比较包含完整实例，打印保留全部数字位。compiler 的 kind 常量同步，但不生成这些镜像常量；loader 在宽/普通构建下仍拒绝它们。

`GOGO_WIDE_IDENTITY` 默认关闭，只有专门测试显式打开；MCU word-count profile 拒绝开启。当前 `Actor.id`、native lookup/port/watch/timer、Self/Spawn/Send/Call 及 codec 仍有紧凑路径，`gogoserver` 没有启用宽模式。这个中间状态只证明值层可正确保存和搬运完整身份，不能宣称已解决完整 Actor 生命周期、宿主句柄或远程投递。

| 本轮执行 | 结果 |
|---|---|
| `make BUILD=build/wide-values test-wide-values` | 5 组通过：验证/GC 源视图/OOM、实际 EQ/NE/TYPEIS/B_CMP/打印、跨模块 Msg/Reply/GC、容量、镜像拒绝 |
| `make test-wide-values-san` | 5 组通过，ASan/UBSan/LSan，`detect_leaks=1` |
| 宽值容量 | 5000 个同时存活 PID 值、65537 个不同来源实例 Ref 值；GC 后逐个核对，均不消耗 compact registry 的槽位/origin；不是网络吞吐测试 |
| `make BUILD=build/wide-core EXTRA_CFLAGS=-DGOGO_WIDE_IDENTITY=1 test-c test-peer-value` | 宽值开关打开时，342 项原 VM core 和 10 组既有 compact peer VM 测试通过 |
| 默认 host / MCU 配置 `test-c test-c-mcu` | 各 342 项通过 |
| `check32`、全 runtime globals、开启宽开关的 wide/interp/strs objects guard | 通过；无新增可变全局状态或 weak symbols |
| `go test ./compiler ./tools/bcdoc ./tools/mdbooklinks` | 通过；新增 kind 的 C/Go 常量一致性检查已覆盖 |

CI 已增加宽值 sanitizer，标准 `make test` 包含宽值测试；远程 CI/macOS 未执行。接下来贯通稳定内部身份、完整目标解析及所有 PID/Ref 生产和消费入口，再启用宽 server profile。

### 06-W 本地完整地址与生命周期基础（继续推进）

`wide_vm_init` 现在可在尚未启动应用、没有存活 Actor/已分配 port/已发出 Ref 的 VM 中安装 owner 独占的身份状态。domain 实例固定，借用已有 `Vm.identity`，不新增 MCU 的 Vm/Actor 字段。初始化分配失败不安装半成品；与紧凑 peer/v1 identity 策略互斥，安装后冻结 port 槽位范围。状态随 VM 存活，不随网络断线重置。

本地 Actor/port 的完整 64-bit ID 使用 `incarnation << 16 | slot`，incarnation 为每槽保留的 48-bit 单调计数，达到最大值后永久退休。完整地址查找先检查全部 domain 字段，再以 slot 和完整 incarnation 做 O(1) 验证；语言值入口还要带所属 Actor 的 heap 上下文。紧凑 PID 不会作为解析失败后的 fallback。door 必须在任何本地地址发布前绑定，只能发布为 ID 0；退出后同实例不再绑定新 Actor。

Actor 分配失败不消耗 incarnation；port 在调用 driver.open 前消耗 incarnation，因为 open 失败前也可能发布异步 completion。耗尽时 Actor 创建/Spawn helper 返回 `SystemLimit`，port 返回 `TooMany`。Ref64 helper 验证完整本地来源，最后一个 `UINT64_MAX` 序号有效，随后拒绝创建；GC/OOM 不消耗序号。

额外 native 元数据为 `sizeof(VmWide) + 8 * (max_actors + max_ports)` bytes，计入 VM allocator 配额；默认 16384 Actor + 1024 port 配置的计数数组为 136 KiB，不含头和 allocator 开销。每槽计数与活动 Actor 数量无关；现有每 VM table 上限仍然存在。

**仍未贯通：** `Actor.id`、watch/timer/names、port owner/events、宿主保存的紧凑 PID 仍须转换或证明生命周期。完整地址查找通过不代表所有异步消费者已经安全。本地 Ref 和 PID 内建边界随后接入，见下两节；I/O event/宿主边界、宽 codec 和 server profile 尚未完成。

| 本轮执行 | 结果 |
|---|---|
| `make BUILD=build/wide-native test-wide-values` | 10 组通过（原 5 组值层 + 初始化/Actor churn/Actor 耗尽/port churn/Ref64 来源与耗尽） |
| `make test-wide-values-san` | 10 组通过，ASan/UBSan/LSan，`detect_leaks=1` |
| 实际创建/销毁循环 | Actor 4095 次、port 4096 次后紧凑 PID 确实相等，但保留并 GC 后的旧宽 PID 仍无法解析；计数最大值用故障注入覆盖 |
| 默认 `test-c test-c-mcu check32` | host / MCU 配置各 342 项通过，32-bit 编译检查通过 |
| 宽开关 `test-c test-peer-value` | 342 项 core + 10 组紧凑 peer VM 通过；首次 peer image 编译因裸 `go1.27` 工具链不可用中止，显式 `GOTOOLCHAIN=go1.27.1` 重跑 peer 目标通过 |
| 宽开关 actor/port/wide/interp object globals guard | 通过，无新增可变全局状态或 weak symbols |

验证日志：`/tmp/gogo-wide-native{,-san,-default,-core,-peer,-globals}.log`。代码和文档仍在工作树，尚未提交；这一步不改变 07–11 未完成的状态。

### 06-W 本地 Ref64 操作（已贯通 Ref 部分）

`heap_new_ref` 在安装 native 宽身份策略的 VM 中生成完整来源 Ref64；未安装该策略的 compact/v1 VM 继续用原表示。MakeRef、Monitor、SendAfter、Call/CallErr 统一经过此入口。timer 保存分配前的单调 serial，不再从返回对象的固定 word 偏移读取。

Ref 迁移使 Down 通知从 14 words 扩为 25 words，完整 Ref 仍在 offset 11。增加的 11 words 在建立 Monitor 时一起预留并计入 watcher 配额，Demonitor/退出/投递时对应释放；该 VM 的身份策略不可替换，所以建立和释放的计费一致。随后 From PID 迁移再增加 14 words，当前 Down 共 39 words，详见下节。退出发送通知不需要分配宽对象。

本地 Demonitor、CancelTimer 和 Reply 提取 serial 前验证完整来源。合法 foreign Ref 是无效果的操作：不会取消本地 Monitor，CancelTimer 返回 false，Reply 不投递本地回复；本地真实 Ref 可以复制给另一个 Actor 后取消 timer。Call 等待期间保留完整 Ref，恢复时再次校验来源；MSG_REPLY 内部仍保存 u64 serial，因为这里只处理同一 VM 的本地调用。跨 peer 的 caller/pending/session 授权尚未实现，不能把这项本地验证当作网络准入。

同时修复一个原有 timer 生命周期边界：SendAfter 创建时目标已死亡、stale 或 exit-pending，就固定保存无目标，消息按发送者自身模块检查。不能等待旧紧凑 PID 回绕后再命中新 Actor。新 core 回归实际复用了同一槽位 4096 次，确认 PID 相等后仍不投递。

| 本轮执行 | 结果 |
|---|---|
| `make BUILD=build/wide-refs test-wide-values` | 14 组通过；新增 Monitor/Down、timer、实际 Call/Reply 指令及五种 Ref 生产操作的耗尽测试 |
| `make test-wide-values-san` | 同 14 组通过，ASan/UBSan/LSan，`detect_leaks=1` |
| `make BUILD=build/wide-refs-default test-c test-c-mcu check32` | host / MCU 配置各 343 项；32-bit 编译检查通过 |
| `make test-c-asan` | host / MCU core 各 343 项，ASan/UBSan；沿用 core harness 的 `detect_leaks=0`，独立宽测试启用 LSan |
| `GOTOOLCHAIN=go1.27.1 make BUILD=build/wide-refs-core EXTRA_CFLAGS=-DGOGO_WIDE_IDENTITY=1 test-c test-peer-value` | 343 项 core + 10 组紧凑 peer VM 通过 |
| 宽开关 heap/signals/timer/wide/interp object globals guard | 通过 |

测试包含：高 64-bit serial、最后一个 `UINT64_MAX`、GC 后的 Ref 与 Request、阻塞 Call 不重复发送、完整来源不匹配的取消/回复、allocator 无空余且 watcher 超配额时的预留 Down 投递、失败 timer 的配额回滚。MakeRef/Monitor/SendAfter/Call/CallErr 耗尽后的 `system_limit` crash 输出是预期断言，共五次，最终 0 failed。

日志：`/tmp/gogo-wide-refs{,-san,-default,-core,-core-san,-globals}.log`。下一步贯通宽 PID 值、目标投递和 native 异步边界；完整 server profile 及 07–11 仍未完成。

### 06-W 本地 PID 内建边界（已接入，I/O/宿主仍待完成）

`pid_is_value` / `pid_native` / `pid_box` 将语言值与 owner 本地的 native 句柄分开。native 宽 VM 接受完整 PID/port PID 或零 PID，拒绝把紧凑即时 PID 当成语言地址；完整 domain、incarnation 和 namespace 都参与目标解析。非宽 VM 沿用原行为。未知本地实例按 NoProc 处理，外部 domain 暂无路由时 Call 返回 NoConnection；不暗中导入紧凑 proxy 或自动拨号。

Self、Spawn/SpawnLink/SpawnOpt 以及 code.Spawn 的共同创建路径返回调用者 heap 上的 PID。Spawn 先复制参数、构造 child 和返回 PID，再建立 link/发布 run queue；boxing OOM 则销毁尚未发布的 child，输出不变。调用者 heap 可能 GC，解释器及 module builtin 都重新加载寄存器指针。没有 caller 的 native bootstrap 保留私有 native 返回句柄，不能把它传给语言。

Send、Call/Reply、SendAfter、Memory/Limit、Register/WhereIs、Link/Unlink/Monitor/Kill 和 port.Open/Close/Handoff 已接入本地值解析。Request.From 与 Request 一次分配，Ref 作为 root 跨分配保留；port.Open 在 driver 成功后构造 PID，若 boxing 失败则关闭已打开的 port。这里验证的是 port 内建入口，driver 产生的事件与宿主队列尚未转换。

Exit 通知预留 24 words（From 在 10），Down 预留 39 words（Ref 在 11、From 在 25），均包含完整身份及对应配额。目标已死亡或不可路由时，Monitor/Link 在可能 GC 前复制目标对象到栈上，再构造携带原地址的 NoProc/NoConnection 通知；普通退出在释放 Actor 前填充预留 From。零 PID 不制造伪造的全零身份对象。

名称表继续保存 native 句柄、复制 name bytes；WhereIs 在读取者 heap 上重新构造值。修复注册者退出后的权限回绕：注册者为其他存活 Actor 创建的名称继续存在，但退出时清掉其注销权限，后来复用同一紧凑 PID 的 Actor 无权注销。

| 本轮执行 | 结果 |
|---|---|
| `make BUILD=build/wide-pids test-wide-values` | 19 组通过；新增投递/名称、Spawn/回滚、跨 module Spawn/GC、完整信号通知、port 内建入口/回滚 |
| `make test-wide-values-san` | 同 19 组通过，ASan/UBSan/LSan，`detect_leaks=1` |
| 默认 `test-c test-c-mcu check32` | host / MCU core 各 344 项；32-bit 编译检查通过 |
| `make test-c-asan` | host / MCU core 各 344 项，ASan/UBSan（core harness `detect_leaks=0`） |
| 宽开关 `test-c test-peer-value`，`GOTOOLCHAIN=go1.27.1` | 344 项 core + 10 组 compact peer VM 通过 |
| 宽开关 wide/interp/module/signals/names object globals guard | 通过 |

旧语言 PID 经 GC 和 4096 次实际槽位复用后 Send 不投递、Call 返回 NoProc；跨 domain 地址返回 NoConnection；同数值 native PID 也不会成为宽值 fallback。新名称回归实际回绕 4096 次，确认旧注册者权限不复活。预期 OOM/SystemLimit crash 的测试均验证对应通知与资源清理，不计为失败。

日志：`/tmp/gogo-wide-pids{,-san,-default,-core,-core-san,-globals}.log`。接下来处理 PortEvent/driver 输出、poster/embedding 的异步身份边界，再接宽 codec、能力契约与真实 peer 会话。完整 server profile 仍默认关闭，07–11 尚未完成，工作树尚未提交。

### 06-W I/O 事件与 driver 消息（公开宿主 token 待扩展）

`PortEvent` 在宽构建中携带 u64 generation，native 宽 VM 使用完整 48-bit port incarnation。GPIO 在 owner 的 open 回调中捕获代次，producer 只复制快照；drain 核对完整值。默认/MCU 仍是 16-byte 事件，`Port.gen` 和私有 PID 布局未改。真实 GPIO 与通用事件测试复用同一槽位 4096 次后，旧 completion 仍被拒绝；也验证失败 open、最后一个 incarnation 和退休槽位。HAL 的 close/ISR 排空约定仍适用。

消息构造公共 helper 在 owner 上将当前 native PID 写成自包含对象，接入 port int 事件、stream Chunk/Done、hostnet/TCP Accepted/Closed、BLE Post 和 embedding Post/预留 Closed。身份所占字数进入消息/Actor 额度及 TCP/TLS/BLE 的余量。预留 Closed 即使在私有 handle 回绕后投递，From 也仍指向旧实例。inline Post 在分配前检查完整长度，避免超过消息 u16 字数；命名 Post 的公开最大 payload 不变，host port 大 payload 继续使用 Bytes handle。

新增 `test-wide-hostnet` 与 sanitizer target，并加入标准 test 和 CI。新宽 fixture 用两个不同 domain 的真实 TCP 连接检查 Accepted、Chunk、Done 和 Closed；这是本地 port 事件验证，不是 v2 peer Actor transport。

| 检查 | 结果 |
|---|---|
| `make BUILD=build/wide-io test-wide-values`、`make test-wide-values-san` | 22 组通过；ASan/UBSan/LSan，包含最大消息边界、GC、OOM、quota 与迟到事件 |
| `make BUILD=build/wide-io test-wide-hostnet`、`make test-wide-hostnet-san` | 11 项通过；含 1 项 native wide TCP fixture，其余保持 compact fixture；泄漏检查开启 |
| 默认 host/MCU core、stream、net、BLE、GPIO、hostnet、check32 | core 各 344；stream 各 19；net 各 63；BLE 各 19；GPIO 9；hostnet 10；均通过 |
| embedding 默认回归 | 52 项通过 |
| 宽构建中的 core / compact peer codec / net / BLE | 344 / 10 / 63 / 19 项通过；后两项现有 fixture 仍为 compact VM |
| 宽构建 + 本地 mbedTLS 依赖，`test-tls-c` | 1 项通过：端口初始化/状态隔离测试，未执行 native wide TLS 握手 |
| 变更对象 globals guard | 无新增可变全局或 weak symbol |

最终成功日志为 `/tmp/gogo-wide-io{,-san,-hostnet,-hostnet-san,-default-final,-embed,-core-final,-net,-ble,-tls,-globals}.log`。默认 TLS 路径最初未找到依赖，随后使用已有 `build/p1-deps/mbedtls` 完成上述编译和 C 测试。宽构建明确拒绝 MCU word-count profile，相关回归使用独立 host 目标；未放宽该限制。

**下一步是公开宿主接口**：`gogo_port`、driver callback 和 poster/inbox 中的 32-bit token 仍会随 private generation 回绕。完整 From 输出不修复目标 token 的查找，需要兼容 ABI 扩展和迟到 post/close 回归。随后继续 native 保存者审计、完整宽 codec、capability、peer 会话和 07–11。宽 server profile 保持默认关闭。

### 06-W 宿主 64-bit token 与 poster（兼容扩展已接入）

在 `gogo.h` 增加独立 experimental `gogo_port64` / `gogo_port_driver64`，以及 `gogo_register_port64`、`gogo_port_emit64`、`gogo_port_close64`、`gogo_poster_port_post64`。保留旧 32-bit 类型、结构体大小及函数签名，默认/MCU 构建对新接口返回 Unsupported。宽 VM 拒绝旧式 driver 打开；64-bit driver 在 compact VM 也拒绝打开，不能静默降级。

token 保存完整 48-bit incarnation 和 port index，在所属 VM/poster 内解析。它不是跨 VM 地址；caller 必须保持配对，poster 则引用固定 VM shell，旧 shell 销毁后不会指向新 VM。宽 InboxNode 保存完整 token 和显式 namespace：宽 token 可能恰好等于 `0x80000000`，不能凭数值大小判断是否为旧 token。producer 不读取 VM/port 表，owner 按类型、完整代次及 driver 类别查找。

宽宿主端口的预留 Closed 计入 Actor/VM 额度，open callback 与 held-event 投递期间先占住预留空间，再交给通用 port 层记账。这样普通事件不能挤占 terminal 预算；Handoff 转移，失败/关闭归还。保留 open 失败丢弃 held events、迟到 post 丢弃、外部 close 先 drain 后发 Closed、嵌套 close 只调用一次 callback 等既有语义。

新增 6 组测试与 `test-wide-host-api{,-san,-tsan}`，覆盖注册/profile、inline/Bytes handle、Handoff、失败 open、OOM、普通与嵌套 close、4096 次复用、32/64 token 数值相同、最大代次入队/退休、精确额度、24 轮 poster/free 并发，以及旧 poster 与新 VM 的相同数值 token 隔离。真实编译器生成的 `wide_host/main.gg` 通过 Open/Send/Receive/Closed，验证语言 PID 与事件 From 相等。

| 检查 | 结果 |
|---|---|
| `test-wide-host-api` / `test-wide-host-api-san` / Clang `test-wide-host-api-tsan` | 6 组通过；ASan/UBSan/LSan/TSan，无泄漏或数据竞争报告 |
| 既有 `test-wide-values` | 22 组通过 |
| 默认 embedding | 53 项通过，新增默认构建拒绝宽 API 的检查 |
| 默认及宽构建的 libgogo | 33 个符号与声明/allowlist 一致；无可变全局、无 weak symbol |
| 稳定 C API 链接冲突测试、Go binding vet/test/race、board ports | 通过；Go binding 保持 compact API，尚无完整宽 profile 配置 |
| check32、lint | 通过；lint 的 shellcheck 因未安装而跳过 |

日志：`/tmp/gogo-wide-host-api-{native,san,tsan,default,compat,lib,globals,lint}.log`。lint 同时整理了此前两个测试程序的 gofmt 格式，未改变语义。新接口仍是开发扩展，没有提供启用完整宽 VM 的公开配置；不据此启用 server profile，也不缩减 07–11。下一步完成剩余 native 保存者生命周期审计并实现宽 codec，然后接 capability、真实 peer 会话和跨 domain 路由。

### 06-W 完整身份 codec 与事务准入（已接入）

`peer/value.c` 在 native 宽 VM 中直接读取/生成 52-byte 身份对象，不再分配 compact proxy/origin 槽。compact codec 和 v1 表示保持原路径。宽路径要求 `registry == NULL` 和完整 `PeerValuePolicy` 三个 hook；身份准入可暂存 export/route 权限，成功编码/入队后提交，解析、长度、能力、OOM、配额或权限失败时回滚。相同 kind/address 每条值仅检查一次，77 项缓存受 4096 B 帧大小约束，不积累来源历史。`VmWide.codec_busy` 防止通过另一个 codec 实例绕过重入保护。

完整本地 PID 在 policy 前验证实例和当前 Actor incarnation；死亡 Actor、非 canonical door 和 private compact PID 不可绕过。port PID 保持本地。Ref64 与 Ref48 按协商宽度检查，过大值及 reply serial 明确拒绝，不截断。Ref 分配器耗尽不妨碍转发已有值；普通 self Ref 仍拒绝，包含显式 reply 的 payload。外层 reply 必须先由 dispatcher 验证 caller/pending/session。

policy hook 是后续 dispatcher 的接口，当前只有测试替身，**没有实现网络认证、READY 或生产权限表**。dispatcher 必须先预留 signal/transport 预算；成功编码不等于 socket 发送成功。此阶段仍不打开 server 宽模式。

| 检查 | 结果 |
|---|---|
| `make BUILD=build/wide-codec test-wide-codec` / `make test-wide-codec-san` | 8 组通过；ASan/UBSan/LSan，无报告 |
| PID 与 Ref 边界 | A→B→C→A、实际 4096 次槽位复用、door 退出、Ref64 最后序号、Ref48 拒绝、compact 双向转发 |
| 事务与预算 | 编译器 own struct/GC、重复身份只准入一次、截断/尾随/OOM/quota/policy 失败回滚、跨 codec 重入、77 项和较小帧预算 |
| 容量 | 经 codec 导入并同时保留 5000 PID / 65537 来源 Ref，经 GC 后逐个重新编码，无 proxy/origin 表；不代表网络吞吐 |
| 宽构建的 compact 回归与宿主 API | 协议 9、compact VM 10、host API 6 组通过；默认 check32 通过 |
| `fuzz-wide-codec` | Clang ASan/UBSan，21 秒 390,931 次输入，无发现；coverage 608 / features 1706 |
| globals guard | 无新增可变全局或 weak symbol |

正常测试已加入 `make test`；sanitizer 和宽 codec fuzz 已加入 CI。日志为 `/tmp/gogo-wide-codec-{base,native,san,compat,fuzz,globals}.log`。剩余 native 保存者审计、公开能力契约以及 07–11 继续执行，完整 P2P 链路和最终性能验收尚未完成。

### 06-W 现有 native 保存者审计与补漏

逐项核对 core、module/Bytes、信号、timer、名称、port、网络/Input/BLE/GPIO、embedding 与 worker 保存的 Actor/port 身份。具体释放顺序和异步边界见[审计清单](2026-11-29-peer-wide-identity-audit.md#现有-native-保存者的生命周期证明)。没有把 private 12-bit PID 当成永久身份。

修复两项实际复现的回绕错误：

- 网络订阅延迟清理，旧 PID 可跨 Actor 寿命。native 宽 NetState 现在为每项保留完整 48-bit incarnation；通知、重复 Subscribe 和 OOM 重试都先验证。失效项同时清除 owed 位。默认四项增加 32 B，仅宽构建，固定状态仍小于 4096 B；默认/MCU 布局不变。
- worker 不再保存 main 的 private PID 判断崩溃。改为初始 Actor 自身的 `AF_HOST_ENTRY` 标记，随实体释放，Spawn 不继承。真实程序在 main 正常返回后复用 slot 0 共 4095 次，最后一个 child 崩溃仍允许其余 Actor 完成。原 main 崩溃继续使 domain Failed。原有文本 crash-report 适配仍在使用，后续生命周期/观测接口可替换它。

另补齐 mic open 的 Chunk 预算：完整 From 多 14 words，计入 `room_64w`。27 ms/8 kHz 的用例验证 compact 的 128-word 余量不足以承载宽 Chunk，宽模式须有 192 words；拒绝 open 会关闭 HAL、释放 buffer/charge，成功路径收到完整 From。

| 检查 | 结果 |
|---|---|
| 订阅修复前回归 | 实际 4096 次复用后，通知/重试误投递、重新订阅漏初始 Up；`63 passed, 1 failed` |
| `test-wide-net` / `test-wide-net-san` | 3 场景通过；跟踪 embedding allocator，ASan/UBSan/LSan |
| main 修复前 worker 回归 | 新复用程序被误判为 Failed，期望 Done 的断言失败 |
| `test-server-workers` / `test-workers-san` / Clang `test-workers-tsan` | worker 7 组及 Go 集成通过，无 sanitizer/TSan 报告 |
| `test-wide-input` / `test-wide-input-san` | compact/native wide 两场景通过，ASan/UBSan/LSan |
| 默认 host/MCU 回归 | net 各 63、input 各 112、core 各 344，通过；check32 通过 |
| 宽构建对象 globals guard / diff 检查 | value/wide/net ports/audio/worker 无可变全局或 weak symbol；通过 |

最初直接对旧 net 测试 harness 启用 LSan，发现它有意遗留 test arena 的既有泄漏，不能据此记为通过。随后把新增 native 订阅场景放入独立、计数并释放全部分配的 embedding fixture；保留泄漏检测，最终 3 场景干净通过。旧全套 net 回归单独执行。

日志：`/tmp/gogo-wide-native-net-before.log`、`/tmp/gogo-wide-native-net.log`、`/tmp/gogo-wide-native-net-san-final.log`、`/tmp/gogo-native-main{,-before,-san,-tsan}.log`、`/tmp/gogo-wide-native-input{,-san}.log`、`/tmp/gogo-wide-native-{default,final-regress,globals}.log`。新增普通/sanitizer 目标已加入 test/CI。此审计覆盖当前内置保存者；07–09 的 peer pending/watch/export/session 字段仍需按完整实例新增并验证。下一步是 capability/loader/embedding 契约与真实 peer 垂直链路，未开启生产宽 server profile。

### 06-W 镜像 capability 与 C embedding 预加载配置（已接入）

新增 `compiler.CompileWithOptions` 和 `gogo build -actor-identity compact|wide`，默认输出不变。宽编译声明 `wide_identity`，最低格式 15.9，始终带 own struct shape，并拒绝 v1 `gogo/node`。提升 minor 用于让旧 loader 明确拒绝新语义；新 boot/hot loader 验证实际安装的 native profile，同名 driver/mount 无法绕过。最初草拟的 `actor.wide` 违反项目对第三方 dotted 名称的保留保证，已改为无点的 `wide_identity`，保留原命名兼容性检查。

新增独立 experimental `gogo_set_wide_identity`，不改 `gogo_config` ABI。host 在成功加载前一次性提供 PeerID/PeerBoot/DomainID/DomainBoot；PeerID、PeerBoot 和 DomainBoot 必须非零，DomainID 可为零。身份配置复制到 VM shell，分配失败不安装部分状态，加载失败重建 VM 时恢复，不能替换或降级。`vm_setup` 的失败路径清理分配并清空 VM，防止重试误把半初始化 table 当作已配置。实例唯一性仍由 caller 负责；这不提供认证、发现或 peer READY。

宿主 64-bit API 的 6 组测试也改用公开预加载配置，实际程序以宽模式编译。默认/MCU 继续 compact，默认库中的新增函数返回 Unsupported。`gogoserver` 尚未开启宽 profile，Go VM binding 仍是 compact 配置。

| 检查 | 结果 |
|---|---|
| `test-wide-profile` / `test-wide-profile-san` | 宽 5 组、compact 3 组；配置/两个 loader/driver 与 mount 绕过/24 个分配失败位置/恢复/真实 Spawn-Call-Reply；ASan/UBSan/LSan 无报告 |
| 已有路径 | 宿主 6、宽 codec 8、compact VM codec 10，通过；宿主 ASan/UBSan/LSan 6 组重验通过 |
| 默认 embedding / core | 53 项、host/MCU 各 344，通过；check32 的 ARM/i386 ABI 与布局检查通过 |
| 编译器、CLI、镜像/保留名称契约 | 通过；compact 默认输出相同、宽 own struct shape、格式上限和固件拒绝检查 |
| `make BUILD=build/wide-profile-default test-go` | 配套 host/MCU/nofloat VM 构建后 `go test ./...` 通过；含 golden、分布式和网络回归；可选容量/TLS 依赖仍按现有规则跳过 |
| 默认与宽 libgogo | 34 个公开符号匹配 header/allowlist；无新增可变全局或 weak symbol；默认库链接冲突回归通过 |

初次直接执行 `go test ./tests` 未设置必需的 VM 环境，且命名检查指出 dotted capability 冲突，不能记为通过；改正命名、补齐文档列表后，使用 Makefile 提供完整 VM 环境，最终全套 Go 检查通过。测试/CI 已加入 profile 目标，生成的 bytecode 文档已同步到 15.9。

日志：`/tmp/gogo-wide-profile-{go,contracts,native,san-final,compat-final,default,go-full,lib}.log`。当前 06-W 还欠真实 dispatcher、跨 peer 宽度协商/权限与容量验收；07–11 保持原范围，下一步进入静态 peer 会话和远程消息闭环。

### 07 认证会话核心与三 peer TCP/reactor 验证

新增 `runtime/dist/peer/session.{h,c}`，无 VM 指针或动态分配。按 PeerID 固定方向，同一 peer 的 dialer 在认证前即保留唯一 outbound attempt；acceptor 在完整证明通过后竞争业务 lease，CLAIMED/ACTIVE 存在时拒绝其他连接，不按 boot 大小替换。完整 HELLO 通过 HKDF-SHA256 派生独立 auth/frame key，AUTH 验证双方角色/会话，READY 是第一个序号帧。只有本地 READY 已交给 transport 且远端 READY 验证通过才 ACTIVE；准备 output 不算提交，失败不能回滚序号重发。

该后端仅为显式 HMAC 实验模式，不加密、没有前向保密，共享密钥成员可冒充身份。拒绝把 TLS 模式标记直接当作已认证 channel。host 仍需提供每次新 CSPRNG nonce、随机 PSK 与独立持久身份；这些配置和 mTLS 按 08 继续实现。HKDF/HMAC 规范与准确 wire/KDF 公式见 [peer README](../../runtime/dist/peer/README.md#authenticated-session-lifecycle)。

每个远端 PeerID 的 `PeerSessionLease` 在 controller 生命周期内保留。session generation 和 outbound attempt counter 不回绕；故障立即 fence 精确 session，只有显式、匹配的 cleanup ack 可释放。新的 socket 可以先认证，但旧状态未清理不能发 READY。旧 close/ack 不影响新 session。本轮实现的是清理屏障 API；VM pending/watch/export 的实际清理尚待 dispatcher，不能把网络测试当作 Actor 语义完成。

| 检查 | 结果 |
|---|---|
| `test_peer_session` | 6 组：独立 Python AUTH/READY 向量、HELLO/AUTH 每字节篡改、reflection/replay、提前业务帧、重复 READY、双向提交、重复拨号/boot 冲突、清理屏障、deadline、计数耗尽、Ref48 协商、序号与重放拒绝 |
| `test_peer_session_net` | 2 后端组，Linux epoll/poll；真实 loopback TCP、7-byte partial writes 和 17-byte I/O budgets，A/B/C 直接收发帧、B 断开后 A-C 正常、B 新 boot 等待旧清理、迟到回调、重复连接和错误 key 不替换健康连接 |
| `test-peer-session-san` | 两个测试通过；ASan/UBSan/LSan，无报告 |
| Clang 18 `test-peer-session-tsan` | 两个测试通过，无线程报告 |
| 既有协议/registry、global guard、diff | 原 9 组通过；session 无 mutable global/weak symbol；diff 检查通过 |

新目标纳入 `make test` 和 CI。网络测试的 session/controller 在 owner 上处理，reactor 只负责真实 socket、partial I/O 和有界全帧队列；最终将安全处理和 domain 分发接入 reactor 的工作仍在 09。没有新增独立旁路调度器或共享 VM。

日志：`/tmp/gogo-peer-session-{unit,native,san,tsan,compat,globals}.log`，独立向量 `/tmp/gogo-peer-session-vectors.json`（源码为 `session_vectors.py`）。下一步安装宽 VM 的远程 Actor hooks，增加精确实例/session 的路由、export、Call pending 与 watch，再接实际配置/监听/拨号入口。07–11 整体验收保持未完成。

### 07 原生宽 Actor 消息闭环里程碑

新增 `peer/dispatch.{h,c}`，VM 通过宽身份 sidecar 安装 owner-local Send/Call/Reply、call_done 和 released hooks，默认/MCU/v1 不安装这些 hook。Call 指令显式传入原始 body 与新 serial，接收端 `peer_value_request` 一次构建包含完整 From/Ref 的 Request，避免从普通 Send 的任意 Request 外形猜测调用权限。Reply 指令验证 From/Ref 来源一致；接收端在 codec 前匹配完整 caller incarnation、serial 和 route generation，后者绑定准确远端 DomainInstance、connection incarnation、SessionID。跨远端 domain 转交 Request 不授予第三方 reply 权限。

路由、pending 和 export 数量有界，所有长期内存走 VM allocator；slot 的 route generation 不回绕，晚到事件不能指向重连后的替代 route。发送先取得 transport reservation，再编码并暂存 export，完整 frame 被有界 transport 接受才提交。发送 Call 时为失败 Reply 预分配消息并向 caller 计费，断链即使无内存仍可返回 NoConnection；reply、超时、非正 timeout、actor 退出及提交失败及时释放 pending，不依赖之后的 Call 懒清理。

native export 的权限沿用可转交的 cluster 内 Actor 能力：发布本地 PID 或 Call.From 后，其他已认证节点可经准确直连使用它；单纯猜测或返回本地原始 PID 不形成授权。export 随 Actor release 撤销，保留完整 incarnation；无连接期间不清空本地身份。native PID 本身没有 SessionID：同一个仍存活的 domain 实例重连可再次路由原 PID，但旧 pending 不恢复；新 boot 不能匹配旧 PID。compact proxy 的 session 失效规则继续独立适用。该差异已写回设计与 peer README。

真实程序测试发现所有 Actor 等待网络时 VM 会提前 Done。dispatcher 现在注册外部输入源，在仍有 Actor 且 controller 接受流量时保持 VM Idle；`peer_dispatch_stop` 终止准入、清理 pending，并释放 keepalive，让 VM 正常结束。不存在后台共享 VM 或新调度线程。

| 检查 | 结果 |
|---|---|
| `test_peer_dispatch` | 5 组：完整 caller/Ref64、返回 PID、未发布目标/返回 PID 拒绝、第三方 PID、4096 次真实 slot 复用、预算/OOM/quota/提交失败回滚、pending 耗尽、自身 Ref reply 拒绝、精确路由清理、无分配断链通知 |
| `test_peer_dispatch_net` | 2 后端组，Linux epoll/poll；3 VM 加载真实宽 gogo 程序，认证会话与真实 TCP，7-byte partial writes/17-byte I/O budgets；door→worker Call、PID round trip、结构体 Send、正/零 timeout、B 断链 NoConnection、A-C 继续收发、stop 后 Done |
| `test-peer-dispatch-san` | 5+2 组通过；ASan/UBSan/LSan，无报告 |
| Clang 18 `test-peer-dispatch-tsan` | 5+2 组通过，无线程报告 |
| 默认 core / MCU / check32 | host 344、MCU 344，通过；ARM/i386 ABI 和 core 布局检查通过 |
| 宽与 compact 兼容 | 宽值 22、宽 codec 8、compact VM codec 10；profile 宽 5 / compact 3，通过 |
| embedding / v1 分布式 | embedding 53；HMAC known answers、host/MCU failure 各 16、carrier 7，通过 |
| 默认全套 Go | `make BUILD=build/peer-milestone-default test-go`，配套 host/MCU/nofloat VM 后 `go test ./...` 通过；dist 43.414 秒，未开启可选容量/TLS 依赖 |
| lint / globals / diff | gofmt 146 个 `.go` / 482 个 `.gg`；go vet；wide dispatcher 无 mutable global/weak symbol；diff 通过。shellcheck 未安装，按原规则跳过 |

日志：`/tmp/gogo-peer-dispatch-{unit,net,san,tsan,compat,globals,lint,embed-dist}.log`、`/tmp/gogo-peer-milestone-go.log`。普通、内存和线程检查均已加入 Makefile/CI。

这个里程碑完成 Send/Call/Reply 的真实 Actor 垂直链路，不代表 07 整体完成。网络测试中 controller/transport adapter 是测试 glue；生产配置、listener/static dial、远程 Monitor/Link/Unlink/Demonitor/Kill/GONE、共享连接下的 domain control/credit 仍未接入。HMAC 为实验认证，测试 nonce/PSK 固定，仅测试使用；mTLS、CSPRNG、发现恢复按 08 继续。现有 `gogoserver` 仍运行 v1。09–11 以及此前记录的性能退化和 macOS/硬件验证维持原验收要求。

用户已要求此后每个验收里程碑完成即提交。本次提交包含此前累积的固定分片、独立 I/O、宽身份/codec/会话基础与消息闭环；后续 watch/control 和生产 peer controller 分阶段提交，不再长期积压整个计划。

### 07 远程 Actor 信号里程碑

在 `284d023` 消息闭环基础上接入 Monitor/Demonitor、Link/Unlink/Exit、Kill、Down 和 GONE。VM 的 signal hooks 只在 native 宽 profile 安装；本地/compact/v1 仍走已有路径。新 Watch 表有显式容量，保存完整双端 ActorID、Ref/edge serial 和准确 route generation，metadata 与预分配通知计入本地 Actor。普通目标必须已 export，door 可 Monitor，但不能作为 Link/Kill 目标。

每次新 Link 分配独立、不复用的 u64 edge serial，并在 wire 标明发起端。解决了仅匹配 Actor pair 无法拒绝同一 session 内 Unlink/relink 后旧 Exit 的问题。并发双向 Link 可保留双方各一条 edge；重复 Link 不新增状态，一侧死亡仅向 pair 通知一次。Monitor 用完整本地 Ref，Demonitor 先移除本地关系；已入邮箱的 Down 保留，尚未入队的迟到 Down 不再交付。

正常返回、TrapExit、direct Kill(Killed) 与 linked Killed 的区别按本地语义实现；remote Reason.Func 为空，32-bit reason code 完整保留，包括需要 K_INT 装箱的值。GONE 只作用于准确 domain/session 的对应 Actor，不积累无界 tombstone。Call 终止仍使用 NoConnection，monitor/link 对已死亡目标返回 NoProc。

关键控制帧不能悄悄丢弃。新增 mandatory transport fail hook；reserve、ready 或 publish 失败时关闭准确连接，本 dispatcher 清理该 peer boot/session/connection 承载的所有 domain，而保留其他 peer。预留的 Down/Exit/failed Reply 在 OOM 时仍能结束等待。Unlink 即使 transport 已不 ready、terminal 还未消费，也先取消本地关系。Actor direct destruction 在任何控制提交前标为 exited，避免失败清理另一关系时重新唤醒即将释放的 Actor。

| 检查 | 结果 |
|---|---|
| dispatcher 既有消息回归 | 5 组继续通过 |
| `test_peer_signals` | 10 组：monitor 寿命/顺序/取消、Ref64 最后值与 Ref48 拒绝、quota/OOM/32 项容量、无分配断链、Unlink/relink 迟到 Exit、双向 Link 去重、旧 session、unready Unlink、direct free、Kill/Reason/door/export/GONE、关键控制失败的多 domain 清理 |
| 三 VM compiled Actor TCP | epoll/poll 两组；各 peer 实际执行 Monitor/Link/Kill、Demonitor/Unlink、NoProc/GONE、door 防护、Normal linked exit；断开 B 后 A 收到 Down/Exit NoConnection，B 的非 TrapExit linked worker 正常按语义退出，A-C 消息/信号继续正常 |
| ASan/UBSan/LSan / Clang 18 TSan | 5+10+2 组通过；无内存、泄漏、未定义行为或线程报告 |
| 默认 host / MCU / check32 | core 各 344 通过；ARM/i386 ABI/layout 通过 |
| 兼容回归 | 宽值 22，profile 宽 5 / compact 3，embedding 53；v1 failure host/MCU 各 16、carrier 7、HMAC vectors，通过 |
| lint / globals | gofmt/vet 通过，shellcheck 未安装仍按原规则跳过；wide dispatcher/signals/identity 无 mutable global 或 weak symbol |

真实网络测试原先把所有 stderr 当作失败，加入 Link 后，故意断开 B 会使 B 上非 TrapExit 的 linked worker 以 NoConnection 退出。测试现只在该故障阶段允许并要求 B 精确发生一次预期退出，其他 crash 仍失败；没有关闭错误检测。跨 domain 的失败通知测试不假定全局交付顺序。

日志：`/tmp/gogo-peer-signals-{base,unit,net,final-san,final-tsan,compat,lint,globals}.log`。新信号测试加入既有 `test-peer-dispatch` 普通/sanitizer/TSan 目标，因此 CI 同步覆盖。接口契约、控制 payload 和 native 保存者审计已更新。

本里程碑之后，07 剩余生产配置、身份/监听/静态拨号与 server controller 接线，以及真实进程重启的部署验收；当前网络 adapter 仍在测试中，`gogoserver` 仍使用 v1。08–11、macOS/设备验证及性能退化项保持原范围，不以这个信号里程碑代替完整 P2P server 验收。

### 07/08 host 配置与身份启动库里程碑

在 `0c5e5d4` 之后，新增 `runtime/server/peer_config.{h,...}` 与 `peer_host.{h,...}`，作为实际 listener/controller 的启动依赖。现有测试节点使用固定 nonce，不能直接成为实际入口；因此把 08 的系统随机源和持久身份部分先接入 host 启动库。没有改变 07–11 的整体范围。

配置解析最多 64 KiB、每行 2047 字节、256 个静态 peer。cluster、state-dir、listen、advertise、显式 `experimental-hmac` 和 psk-file 必填；重复 ID/地址、未知键、重复单值、错误边界和自身 advertise 地址拒绝。数值 IPv4 是本轮明确支持的地址适配；无 DNS/IPv6 或静默解析降级。路径必须绝对且不含空、dot、dot-dot 分量。解析无文件写入或网络行为，失败保留输出原值；文件加载还检查 owner/权限、regular file 和最终分量 symlink。诊断只含固定字段名、行号和 errno，不打印输入/密钥。

host 在 worker/reactor 启动前打开预置的私有 0700 state-dir，持有 `peer.lock` 的非阻塞独占锁直到 close。同一目录并发创建只有一个成功；进程死亡释放锁，exec 的 CLOEXEC 也释放锁。文件存在本身不被当作存活标志。锁只解决本地实例所有权，不把它当作分布式共识；复制目录必须重建身份，后续还需证书绑定。

`peer.id` 在独占锁内原子发布：0600 独占临时文件、完整写入及 fsync、linkat 不覆盖发布、unlink 临时名、fsync 目录。中途失败拒绝启动；若已发布有效 ID，下次保留同一 inode/ID。发布后清理前崩溃的多余 hardlink 不使身份更换。已有损坏或不安全文件始终拒绝，不自动重新生成。每个 host 启动生成新的 PeerBoot，每次握手都用系统 getentropy 生成新 nonce；失败或异常全零值拒绝，绝不回退到时钟/VM PRNG。PSK 是单独的 owner-only 0600 文件，严格 64 hex + newline，读取缓冲和 host 中的密钥会清零。

host 会话工厂核对静态允许列表与真实 capabilities，从 PeerID 推导唯一拨号方向，并进入原有 HELLO/AUTH/READY 状态机；不会因为配置加载成功就报告 authenticated/ready。所有状态由实例保存，无可变全局，不访问 VM，也未新增调度线程。

| 检查 | 结果 |
|---|---|
| `test_peer_host` | 8 组通过：配置边界/256 peers、错误与文件权限、ID 持久性、损坏状态拒绝、8 线程首次启动竞争、真实子进程 SIGKILL 后重开、exec 后锁释放、64 轮新 nonce 的完整双向认证 |
| `test_peer_host_fault` | 2 组通过：逐一注入随机源、写入、文件/目录同步、原子发布/清理错误；失败后可重试且已发布 ID/inode 不变；short write/EINTR、随机失败和全零 nonce 不修改 session/lease |
| ASan/UBSan/LSan / Clang 18 TSan | 上述 8+2 组通过，无报告 |
| 已有 session 回归 | 协议 6 组、真实 TCP/reactor epoll/poll 2 组通过 |
| 默认 server 构建 | `make server` 通过；新 host 库未链接到现有 v1 默认入口 |
| globals / diff | 新 host 模块无 mutable global/weak symbol；diff 检查通过 |

日志：`/tmp/gogo-peer-host-{native,san,tsan,globals,legacy-build}.log`。`make test-peer-host` 已加入 `make test`，两个 sanitizer 目标纳入 Linux/macOS CI；本机执行是 Linux，macOS 结果仍待 CI。此轮没有重新宣称此前的全量 VM/Go/MCU 检查。

该里程碑完成启动库，不代表完整 peer server 可用：配置中的 listen/connect/pending 参数目前仅校验，真实 socket/controller 的额度和生命周期接线仍须实现；`gogoserver` 仍为 v1。下一步是有界 listener/static-dial 状态机、认证后 domain 宣告与 worker adapter；随后完成 mTLS、发现恢复、进程连接复用和既定验收。

### 07 实际静态网络 controller 里程碑

在 `df8b2d4` 的配置/身份基础上新增 `peer_network.{h,c}`。实际 bind/listen、非阻塞 connect/SO_ERROR、canonical dialer、accept HELLO 准入、HMAC/双向 READY、精确会话发送/断开/清理和有限退避均由进程 I/O owner 驱动。它直接消费真实 host 身份和系统 nonce；无需外部测试先建 TCP pair 或预设 remote boot。构造失败撤销整个网络 setup，后续可重新创建。

为保持 socket 与安全处理同一线程，将现有 reactor 的循环提取为共享 engine，增加 `new_owned/watch/poll/retired`。owned 模式不创建额外线程，复用原有帧缓冲、预算、partial write、可靠 terminal 与 epoll/poll/kqueue；legacy threaded 构造器继续使用同一个 engine。额外 fd watch 带完整 generation，供 listener、connect 和 controller inbox 使用，caller 保留 fd 所有权。kqueue 可能分别返回同一 watch 的 READ/WRITE，返回前合并，避免写超过按 watch 数量分配的数组；macOS 仍等待实际 CI 执行。

endpoint 总槽位为 peer_count + max_pending，unready 尝试受 max_pending 限制。每 pass 最多启动 8 个拨号和接受 16 个 socket，拨号轮转；未知/半帧握手也计入 timeout。connect 与握手分别限时，失败 socket 不复用；重试有 250 ms 至 30 s 的指数 cap 与 boot/peer 派生的 phase jitter，该调度 hash 不用于安全字段。fd/内存压力暂时撤下 listener readiness，避免持久在线程忙转。

`up/frame/down` 回调只处理宿主 buffer/control，禁止访问 VM。完整帧只在 mutual READY 后交付；提交失败会 fence 精确连接。公开 token 包含 peer 索引、非回绕 lease generation 与完整 SessionID。down 先关闭准入再可靠通知；调用方完成所有旧 worker 关系清理后回 ACK，controller 还需等待 raw inbox 缓冲归还和 reactor fd/TX/RX 退休，才能释放 lease。新 incoming socket 可在旧 lease fenced 时完成认证，但没有 READY/业务流量；迟到 fail/send/ACK 不能操作新会话。

| 检查 | 结果 |
|---|---|
| `test-peer-network` | 9 组：真实监听/非阻塞拨号；同一测试进程内 3 个独立 host、3 个 I/O owner 线程组成 TCP mesh；双方 cleanup gate、host 重建新 boot、stale token、unknown/duplicate/wrong-key、慢/半帧握手、pending cap、connect refusal、bind 回滚及发送 OOM；A-C 不受 B 故障影响 |
| 普通 inbox/reactor | 10/15 组；新增 owned engine 的真实收发、借用 watch、完整 generation、retired 和停止；保留 threaded 模式全部故障回归 |
| ASan/UBSan/LSan / Clang 18 TSan | network 9、inbox 10、reactor 15 组通过，无报告 |
| 固定 workers | 独立 build 下 7 组 C 与既有 Go server integration 通过 |
| Actor 回归 | `test-peer-dispatch`：消息 5、信号 10、真实 compiled Actor TCP/reactor 2 组通过；覆盖共享 engine 的 threaded v2 路径 |
| v1 reactor 分布式回归 | `GOGO_DIST_REACTOR=1`、host/MCU 配置 VM，`go test -count=1 ./tests/dist/` 通过，43.062 秒；未启用可选 scale/TLS 依赖 |
| globals / diff | 新 controller 与共享 reactor 无 mutable global/weak symbol；diff 检查通过 |

第一轮 UBSan 指出测试 harness 将 inbox 字节缓冲直接强转为含 u64 的 Command，违反其对齐要求。已改成 memcpy 到对齐的局部结构，并补明 inbox payload 的字节存储契约；随后全部内存检查通过。没有压制 sanitizer 报告。

日志：`/tmp/gogo-peer-network-{native,final-native,san,final-san,tsan,final-tsan,compat,globals,actor-regression}.log`。新增 target 加入 `make test` 和 CI。此次验证的是认证 transport record，未把任意字节帧当作已完成 Actor 编解码。host 重建测试在同一进程中进行，不能代替真实多进程部署与 PID 重启验收。

下一步完成 DOMAIN_UP/DOWN、worker inbox/发送准入、真实宽 VM 的 route/dispatcher adapter，以及独立 peer server 配置入口。现有 `gogoserver` 仍是 v1。多 domain channel credit、公平预算、in-memory transport、mTLS、发现/心跳、24h 稳定性、性能回归与 macOS/设备验证保持原范围。

### 07/09 domain mux 与精确路由里程碑

新增 `runtime/server/peer_mux.{h,c}`，由同一 I/O owner 驱动静态 controller。多个 domain 共用一个认证 peer 连接；local-up 在 VM 可接收后发布，重新连接重发当前本地 catalog。DOMAIN_UP/DOWN 的四个 header domain 字段保持 v2 既有约束（全零），payload 严格为 12 字节 DomainID:u32/DomainBoot:u64 LE，完整 peer 身份来自已认证 session。新增网络 `required` 配置和 host session 工厂扩展，DOMAIN_MUX 在 HELLO 中成为必需能力，在 READY 前拒绝不兼容端点。

路由核对精确 source/target domain boot；旧实例的 DOWN、数据和 token 不得影响新实例。boot 作为不透明值处理，不按数值大小选择更新者。相同 UP 幂等，未 DOWN 就替换 live instance 冲突；已结束实例不能通过重复 UP 复活。local ID 和每 session 的 remote ID 均有固定上限，退出后保留 ID 槽位；active 与 retiring route 共用显式总预算，route slot generation 不回绕并绑定 SessionID。

route DOWN 先 fence 准入，再调用可靠 terminal 回调。旧 route 必须等所有消费者完成 VM 关系清理并归还宿主缓冲后 ACK，才允许复用槽位。新 domain 可以使用另一个槽位推进，worker adapter 必须先处理旧 terminal 再安装新 route。整个 peer 失败时，mux 汇总所有 route ACK，最后一个 ACK 才释放 controller 的清理 gate；域重启不清掉兄弟域，连接失败不清掉其他 peer。所有回调仍仅处理宿主数据，VM worker 队列/codec 接入不在此轮已完成声明中。

| 检查 | 结果 |
|---|---|
| `test-peer-mux` | 27 组通过；3 host / 3 I/O-owner 线程、每 peer 2 domain、真实 TCP 7-byte 短写，epoll/poll 两后端 |
| 隔离/恢复 | domain 重启时延迟旧 route ACK；兄弟域继续发送；B host 重建新 boot，A-C 继续；所有旧 route ACK 完成前不恢复 A-B；新实例、复用槽位与新 session 的旧 token 不生效 |
| 准入/故障 | 错 source/target boot、未知域、迟到 DOWN、重复/冲突 UP、boot 零、截断/加长控制 payload、能力不匹配、catalog/route 满额、up/frame 回调失败、宣布新域时 OOM 后重连恢复 |
| ASan/UBSan/LSan / Clang 18 TSan | 同一 27 组全部通过，无报告 |
| 已有启动/网络回归 | host 8+2、static network 9 组通过 |
| globals / diff | mux、network、host 无 mutable global/weak symbol；diff 检查通过 |

复查修正了新 route 发布回调返回 STALE 时的错误分类：它必须终止会话并清理已部分发布的 route，不能沿用普通迟到 frame 的无害丢弃规则；回归同时覆盖 NOMEM 与 STALE 的 up 失败。

日志：`/tmp/gogo-peer-mux-{native,san,tsan,compat,globals}.log`。target 已加入 `make test` 与 Linux/macOS CI；实际执行为 Linux，本轮没有 macOS、真实多进程 Actor、跨机器或硬件验收。当前仍须完成 VM owner adapter、语言可用的 domain door 寻址与 server 入口；channel credits、公平性、同进程传输、mTLS、发现/心跳、性能与 24h 验证继续保留。

### 08 传输心跳与黑洞检测里程碑

`heartbeat.{h,c}` 实现无分配的会话内探测状态，`peer_network_posix.c` 在现有 I/O owner 上处理 PING/PONG 和截止时间。新增 HEARTBEAT capability（bit 5）；低层 network 默认提供、可与未提供该能力的实验 peer 互通并在指标中显示未启用，domain mux 默认将其设为 HELLO 必需能力。控制 payload 严格为 8-byte 非零递增 serial，header domain 字段全零，沿用认证/序号校验。应用不能通过 network send 注入 controller 的 PING/PONG。

每个 session 最多一个未确认探测，只有对应 PONG 才清除 pending；旧/错误/重复 PONG 不改变它，乱序/重复 PING 或畸形控制帧断开会话。业务流量和对端 PING 不替代往返确认，因此忙连接和单向故障也能被探测。默认就绪或上次匹配 PONG 后 1 s 发起探测，提交后 5 s 未响应超时；`heartbeat-ms` / `heartbeat-timeout-ms` 可配置（1 <= interval < timeout <= 60000）。配置文件给默认值；程序构造的零/零配置沿用默认，部分零拒绝。

在一次 poll/接收推进之后判定超时，先消费已到达的响应。检测到 owner 调度间隙或超出 poll 截止时间的延迟时，给当前探测至多一个 timeout 的总宽限；反复停顿无法无限延后。指标含探测/PONG、stale PONG、timeout、启用心跳的 active 连接数、最大观察 RTT、owner lag 次数和时长。RTT 包含本地编码、排队与调度；这不是网络 RTT 保证，也不能代替 worker 调度探针。

| 检查 | 结果 |
|---|---|
| 心跳状态机 | 5 组通过：计时/单 pending、错误/重复响应、有限宽限、畸形控制、serial 与时间饱和边界 |
| 真实 TCP | 34 组通过，epoll/poll、7-byte 写与 17-byte I/O budget；双向丢弃、单向丢弃且反向业务仍活动、长期 EAGAIN、A-C 不受 B 失联影响、清理 ACK 后新 session 恢复、owner 暂停、兼容能力协商、认证后的异常控制、探测提交 OOM |
| 调度证据 | 网络测试使用 `step(-1)`，无测试调用方定时轮询；controller 自行安排下一心跳/超时 deadline |
| ASan/UBSan/LSan / Clang 18 TSan | 状态 5 + 网络 34 组通过，无报告 |
| 既有回归 | host 8+2、network 9、mux 27、wire/registry 9、session 6 和 TCP session 2 组通过 |
| globals / diff | heartbeat、network、config 无 mutable global/weak symbol；diff 检查通过 |

日志：`/tmp/gogo-peer-heartbeat-{native,san,tsan,compat,protocol,globals}.log`。新测试加入标准目标与 Linux/macOS CI，本机证据仍仅为 Linux。控制流当前共享有界 TCP TX 队列，OOM/满额会 fence 整个精确会话；预留 channel/control credit、公平性和阻塞 domain 的独立健康判断仍在 09/10。长时间 owner 停顿或 TCP HOL 仍可能终止健康远端会话，不把超时当业务共识。成员发现、mTLS、跨主机/设备、性能和 24h 验收继续保持待完成。

### 07/09 固定 worker 与可运行入口里程碑

实现、详细验收结果与剩余边界见 [peer server integration](2026-11-29-peer-server-integration.md)；运行方法见 [PEER_SERVER.md](../../runtime/server/PEER_SERVER.md)。本轮完成同机三进程应用链路、单 domain/整进程重启、旧 PID 拒绝、Call/Monitor/Link 清理和队列饱和隔离。未把该功能性验收计作跨三台 Linux、高吞吐或 24 小时验收。

### 08 mTLS 传输组件里程碑（`3460251` 时的边界，接线见下节）

新增独立 host OpenSSL 3 适配：TLS 1.3、双向证书、固定 ALPN、证书 URI SAN
绑定 cluster/PeerID，禁用 session resumption/0-RTT。凭据在启动时有界读取并
校验权限、链、用途、有效期和私钥；连接由同一 I/O owner 操作，无新增线程
或 VM 访问。默认 v1/MCU 不链接 OpenSSL。

reactor 增加可选 readiness 映射与 decrypted-pending 回调，并保留失败写入的
原始长度，满足 TLS 在跨 pass 重试时的缓冲契约。无 fd 可读事件时仍能消费
已解密字节，继续遵守收件配额；裸 TCP EOF 不能冒充 TLS close_notify。

9 组真实 TLS/权限/身份/协议拒绝/短写/背压/并发 owner 测试通过，Linux
ASan/UBSan/LSan、Clang 18 TSan 无报告；普通 inbox/reactor、heartbeat、mux、
peer worker 和三进程 Actor 回归通过，adapter/reactor 无 mutable globals。
详细契约、官方 API 依据及验证范围见 [peer-tls.md](2026-11-29-peer-tls.md)。

该提交只完成 TLS transport 组件。当时配置及身份签发流程、TLS 到 HELLO/READY 的绑定、
controller 握手/退休接线和 server 端到端测试仍必须完成；`gogopeer` 尚不能
通过配置启用 mTLS。08/09 及后续工作包保持未完成，未降低原验收范围。

### 08 mTLS server 接线里程碑

`peer-server-tls` 构建独立 `gogopeer-tls`；`--init-peer-id` 在无网络/VM 的情况下
锁定并原子生成身份，再由 CA 为该持久身份签发证书。`security=mutual-tls` 严格
要求证书/私钥/CA，拒绝 PSK 混用；未构建 TLS 的入口拒绝该配置。证书或身份
损坏、缺失、不匹配都不会替换 `peer.id`。

controller 在同一个 I/O owner/poller 上推进非阻塞 TLS，验证完成后按证书
PeerID 检查静态允许列表和拨号方向，再进入 HELLO/READY；会话工厂验证 TLS
连接来自本 host 的凭据上下文。握手与 HELLO/READY 共用一个截止时间；不新增
认证线程、不接受明文回退、不改变旧 lease/boot/worker ACK 的清理边界。

Linux 验证：session 8、host 9+2；TLS network 4 组（poll/epoll）、TLS server
2 组（3 进程 × 2 domain）通过；网络及 server 的 ASan/UBSan/LSan、Clang 18
TSan 无报告。HMAC network 9、mux 27、heartbeat 5+34、worker 3、process/CLI 2
组回归通过。握手超时/额度测试使用 `step(-1)`，不靠调用方定时轮询。
配置、运行方法、证书轮换边界及日志见 [TLS 记录](2026-11-29-peer-tls.md) 和
[server 手册](../../runtime/server/PEER_SERVER.md#mutual-tls)。

该里程碑完成静态 peer 的 mTLS 功能闭环。动态成员发现、channel credit/公平性、
进程内 transport、统一预算/生命周期和跨主机性能/24h 验收仍未完成，08–11
保持原范围。证书热加载、CRL/OCSP 不在此适配器实现中；macOS TLS 结果待 CI。

### 08 成员记录与事务分页核心里程碑

新增 `runtime/dist/peer/members.{h,c}`：512 条有界候选记录、每身份最多两个
opaque boot；owner revision、TTL、活连接 pin、精确 owner LEAVE/tombstone，
冲突感知的连接名称查询。转发 revision 不能覆盖已验证 owner，批量容量/冲突
失败完整回滚；核心没有 socket、VM、线程或业务路由回调。

新增 64-byte header/512-byte record 的严格 codec、TTL 无关 SHA-256 摘要、
冻结快照与分页组装。发送端扣除冻结耗时，接收端先应用本地 TTL 上限再扣除
组装耗时；整份排序/摘要/期限校验通过才原子合并，缺席记录不表示删除。
记录到期改变快照内容时推进 epoch；旧 epoch 和同 epoch 异内容被拒绝。

Linux 12 组 native 与 ASan/UBSan/LSan 通过，包含 512 条/74 页完整传输；
Clang 静态分析、无可变 globals 检查通过；fuzz 2,971,703 次/46 秒无发现。
协议 9、session 8、TCP/reactor 2 组回归通过。目标加入标准测试和 CI；
可复现的独立 Python vectors/corpus、内存成本与 wire 布局见
[发现实现记录](2026-11-29-peer-discovery.md)。

该里程碑只交付发现核心；多 seed TLS 通道、动态 peer 槽位与退役 gate、
地址准入和拨号额度、join/bootstrap 状态、周期反熵以及真实冷启动/seed 退出
尚待接入与验收。08 两项发现 checkbox 保持未完成；同进程 transport、
channel credit、公平性、配额/生命周期和 11 最终验收均保持原范围。

### 08 seed TLS 通道隔离里程碑

内部 TLS 配置新增显式 `allow_discovery`，默认关闭。seed 连接单独使用
`gogo-discovery/1`，可在不知道目标 PeerID 时用 cluster CA 与 canonical SAN
验证并学习身份；已知 ID 可继续 pin。Actor 拨号仍必须指定 ID，且只允许
`gogo-peer/2`；两类 typed channel 检查互斥，发现连接不能进入旧 Actor 会话
工厂。规范 Actor 拨号方向、lease 与 worker 清理规则不变，seed 可双向拨号。

Linux TLS 组件扩展为 14 组，native、ASan/UBSan/LSan、Clang TSan 通过；
涵盖协议/身份/cluster 拒绝、共享连接额度、并发 owner、短写和 poll/epoll
背压。静态 TLS network 4 组、TLS-enabled server 4 个 Go 测试的内存与线程
检查通过，Go race 下连续 20 轮通过。修正进程测试的时序假设：等待实际两条
连接的完整 stats 行后再注入下一次故障或关闭，不把 A-B 应用恢复当作 B-C
已完成重连。Clang 静态分析、globals、Go vet 与 diff 检查通过。

host/CLI 尚不启用该内部发现选项；SELF/boot 绑定、成员交换、多个 seed 的
join/bootstrap、地址策略和动态 peer 槽位仍待接入。[TLS 记录](2026-11-29-peer-tls.md#discovery-transport-boundary-implemented-internal-api)
说明当前契约和测试证据；08–11 原范围及未完成 checkbox 保持。


### 08 基本自动发现直连里程碑（2026-11-29）

按最新要求，先完成基本功能测试并推进实现，扩展异常和稳定性测试后补。
本次接通 `gogopeer-tls` 的 `discovery=join|bootstrap`、多个 seed（可选 PeerID
pin）、显式地址 CIDR、有界成员快照、动态 peer 槽位和 `--stats-ms` 状态。
SELF → SUMMARY → REQUEST/PAGE → ACK 在真实 TLS 上完成；只有完整快照提交后
才报告 joined。普通 peer 也可服务 seed 请求；业务仍由认证后的 peer 直连承载。

动态容量贯通 TLS、network、mux 和 worker bridge；槽位等完整会话/worker/buffer
退役后才能复用，lease generation/dial serial 保留。直接会话交换 owner SELF，
固定住准确的活跃实例；成员信息不建立业务路由，也不因第三方 TTL/准入拒绝踢掉健康连接。

本轮基本验证（`GOTOOLCHAIN=go1.27.1`）：

- `make test-peer-discovery test-peer-members`：真实 TLS 交换 2 组（双向身份排序、两页快照、DELTA、ACK），成员核心 12 组通过。
- `make test-peer-server-discovery`：单 seed 周期发现后加入节点、多 seed 两个场景；三进程各两个 VM，两个 leaf 的 Actor PID/整数 Call/Reply 双向通过。
- `make test-peer-server-tls test-peer-network test-peer-tls-network test-peer-mux`：5 个 Go 顶层测试（包含新 discovery 子场景）、原静态网络 9、TLS 网络 4、mux 27 组通过。

尚未完成：对已发现 peers 的 gossip/反熵、owner LEAVE 广播、名称服务与冲突诊断、
同进程内存 transport、channel credit、公平调度及 10/11 后续工作。本次不新增
sanitizer/fuzz/长稳轮次，不把基础三进程验证称为最终生产验收。


### 08 增量成员传播与已发现 peer 反熵里程碑（2026-11-29）

新增 owner 内有界 DELTA 广播和已发现 peer 的轮询快照拉取。配置中的 seed 和
已发现地址共享 discovery 额度；每次同步都校验 TLS 身份，临时连接不占 Actor lease。
活跃连接的 owner SELF 可更新其已验证地址，供其他节点主动同步。成员内容 digest
排除 TTL，避免刷新过期时间引起反复广播；每 peer 的发送版本在新会话重置。

为成员广播增加 reactor reserve/commit/cancel：先预留全局和连接队列额度，再编码
并分配协议序号。预留失败只计入 `delta_dropped`，不会关闭业务连接；已经入队的
帧维持原有顺序和失败语义。广播限速，每 tick 最多 3 批，单批最多 7 条且遵守协商帧长。

基本测试：`TestPeerWorkersDiscovery` 的单 seed、多 seed、gossip 三个子场景通过；
新场景是 A→B←C←D 四进程、每进程两 VM，最终每节点 3 条直连；A/D 双向 Actor
PID/整数 Call 成功。没有配置 seed 的 B 完成已发现 peer 的快照拉取，并观察到 DELTA
收发计数。reactor 15 组通过，其中两个 owner backend 直接验证预留、取消、提交和额度拒收。

下一步继续同进程跨 VM 内存 transport；owner LEAVE 与有界 drain 保留为生命周期任务。
按当前要求，扩展异常、重连风暴、sanitizer/fuzz 和长稳验收仍在功能完成后补。


### 09 同进程跨 VM 内存 transport 里程碑（2026-11-29）

同一个 `gogopeer` 进程内可使用 `peer.Door(自身 PeerID, domain, timeout)`，
通过原 Actor API 调用另一个固定分片。源 worker 先预留目标 worker 的有界 inbox，
随后直接编码进宿主 buffer；目标 owner 解码/投递。数据不经过 I/O owner、TLS、
loopback TCP 或额外宿主复制，VM/Actor/heap 指针不跨线程。

每两个 domain 一条独立双向通道，session 绑定进程身份、双方 domain 实例和不回绕
代次。共享 route 槽位与网络 mux 分区；旧双方 pending/watch、预留和队列 buffer
清完后才允许重建。离线准入立即关闭，一个 domain 重启不更换其他本地 pair 的通道。
控制面沿用 I/O owner，有界目标队列同时承载普通消息与 Actor 信号。

本轮基本验证（`GOTOOLCHAIN=go1.27.1`）：

- `make test-peer-worker`：4 组通过。新增三 VM 单进程场景：本域 door、跨 VM
  Send/Call/Reply、第三域 PID 传递、Monitor/Link/Kill/Demonitor/Unlink；受控重启
  domain 2 清理旧 Call/Down/Exit，旧 PID/door 失效，domain 1↔3 保持通信。
- 整个新增 C 场景中 `io.active / io.rx_frames / io.tx_bytes` 均为 0，明确未走 loopback。
- `make test-peer-server test-peer-server-tls`：HMAC 3 个、TLS-enabled 6 个 Go 顶层测试
  通过，包含新增真实 CLI 的三分片内存收发及已有远端/发现场景。
- CLI 新增独立 `local_channels / local_frames / local_bytes / local_rejected` 计数。

每 pair 两个预分配路由槽，N≤32，共 N*(N-1)；接收预算仍是每 worker 256 条/2 MiB，
预留和脱队处理中 buffer 持续计费。每 channel credit、公平性和统一进程预算尚待完成。
本次按要求不扩展 sanitizer、故障注入或长稳测试；原有回归仍执行以确认兼容。

### 09 宿主通道额度与公平出队里程碑（2026-11-29）

宿主 inbox 增加可选通道表、每通道 item/byte 额度和按帧 round-robin。默认关闭，
现有 reactor/v1 使用原全局 FIFO。通道表在启动时预分配，槽位按实际有 buffer 的
流分配；预留、已发布和脱队解码中的 buffer 都持续计费，最后一个释放后才回收槽位。
调度 key 包含路由槽/代次与双方 domain boot；Actor 消息和信号共用同一通道 FIFO。

peer bridge 的 process TX 和各 worker RX 已全部接入，包含网络和同进程内存传输。
每 inbox 总额度仍为 256 条 / 2 MiB，每通道另限 64 条 / 256 KiB；最多 256 个有
buffer 的通道槽。按帧轮转并保留跨 batch 游标，不承诺按字节等分带宽。64-bit Linux
上每 inbox 新增固定通道表 16 KiB；32 个 worker 加 process TX 共 528 KiB。
CLI 和宿主 API 增加持有 buffer 数/字节、占用通道槽数以及通道拒收次数。

基本检查：`make test-server` 的 inbox 13 组和 reactor 15 组通过；新增 3 组验证
多通道轮转、通道内顺序、跨 batch 公平性、独立 item/byte 额度以及预留/脱队期间
额度不提前归还。`make test-peer-worker` 4 组通过；普通/TLS 两个真实进程测试目标
分别 3/6 个顶层测试通过，TLS seed 交换 2 组通过。均使用 `GOTOOLCHAIN=go1.27.1`。

此里程碑只完成宿主 channel credit 和公平出队。跨机器尚未交换 ingress credit，
没有发送端等待额度或 wire 控制流预留，网络接收过载仍终止整条精确 peer 会话；
普通 Send 保持非阻塞，未引入隐式重试/交付 ACK。下一步接入 wire credit，再继续
owner LEAVE/drain 和 10 的服务 API。扩展异常、sanitizer、性能和稳定性验收按要求后补。

### 09 wire credit 与控制流预留里程碑（2026-11-29）

新增必需能力 `CREDIT=128` 和域定向的 REQUEST/GRANT 控制帧；旧 peer 缺少能力会
在握手阶段被明确拒绝。I/O owner 为有界发送队列按需申请最多 16 个 credit，接收端
先预留真实 worker inbox buffer，再发 grant。这样所有 peer、本地直达、预留与脱队
buffer 都受目标队列的真实总额度限制。释放容量唤醒 I/O owner 处理待授权请求；
接收过载不再因合规发送而直接断链。发送端自身队列满及违规数据仍按精确 peer
会话失败。所有 Actor 信号继续在数据通道 FIFO 中；credit 不是交付或执行 ACK。

发送暂存与接收需求表固定有界、按需占槽，退役时取消旧实例未消费 grant 并释放
暂存 buffer；旧 worker/route ACK 仍等待这些存储释放。网络 TX 全局条数/字节及
单连接字节预算预留八分之一给控制流，Actor 和可选 gossip 使用剩余额度。
`try_send` 在协议序号分配前预留网络存储，暂时满额时等待原 buffer，提交后不重试。

基本证据（`GOTOOLCHAIN=go1.27.1`）：

- `make test-peer-worker`：5 组。新增暂停/恢复消费：48 条已到接收入口，再排队
  32 条，出现 credit 等待时同一 peer 连接另一 domain 的 RPC 继续；恢复后按序
  完成 80 条，连接未重建。原本地、domain/peer 重启、Call/watch 与队列检查通过。
- `make test-peer-server test-peer-server-tls`：普通 4 / TLS-enabled 7 个顶层测试，
  新增 HMAC/mTLS CREDIT 真实进程子场景，原静态和动态发现回归通过；TLS seed 2 组通过。
- `make test-server test-peer-c test-peer-mux`：inbox 13、reactor 15、协议 9、mux 27
  组通过。reactor 增补数据额度用满后仍可预留控制帧，cancel 正确归还计费。

协议、内存上界、观测字段与成本见 [流控设计记录](2026-11-29-peer-flow-control.md)。
按需请求会增加空通道的往返延迟，最大帧 reservation 对小消息占用偏大；不将本次
功能验收当作性能验收。09 基本功能已接通，下一步继续 08 的 owner LEAVE/有界
drain 和 10 服务生命周期。跨物理主机、扩展异常、性能与稳定性验收按原范围后补。

### 08 owner LEAVE 与有界传输 drain 里程碑（2026-11-29）

进程 stop 先关闭发送准入并冻结在线源 DomainBoot，再协作式停止 VM。I/O owner
关闭 listener、拨号和 discovery，保留已接受的远端发送及所需 credit；源 worker
detach 不会提前丢弃这些数据。队列排空后按序发送精确 owner LEAVE，继续读取直到
peer 关闭或绝对期限到达。`drain-ms` 默认 1000、文本范围 1..60000；重复 stop 不延期。
到期直接回收剩余宿主/网络存储，不跨 session 重试。

LEAVE 必须协商能力 256；payload 的 PeerID/PeerBoot 必须与认证 session 完全匹配。
接收端先终止该 session，再写该 owner 实例 tombstone，不能代退其他 peer/boot。
CLI 和 C API 暴露 drain 结果、未排空存储及 LEAVE 收发/tombstone 计数。保持读端
直到对端关闭，修正了立即 close 导致最终 LEAVE 被 EOF 优先清理吞掉的基本时序问题。

基本验证（`GOTOOLCHAIN=go1.27.1`）：worker 7 组、network 11 组、host 9+2 组；
普通/TLS 进程目标各 4/7 个顶层测试及 seed TLS 2 组通过；协议 9、mux 27、成员
12 组通过。新增 credit 等待中 stop 后正常排空、200 ms 到期回收、重复 stop 不延期、
最后数据与 LEAVE 顺序，以及 HMAC/mTLS SIGTERM 和动态 seed 正常离开后的 tombstone。

细节见 [退出设计记录](2026-11-29-peer-shutdown.md)。完成不代表业务执行或持久化
确认；本地/RX 消息可在 stop 时丢弃，native 回调仍须及时返回。10 的名称与 readiness、
factory 放置、统一预算、阻塞池和业务生命周期继续开发；扩展异常与长稳验证后补。

### 10 domain 名称与独立业务 Ready 里程碑（2026-11-29）

新增 `DOMAIN_STATUS=512` 必需能力及精确 domain 实例的名称/Ready 控制帧。
静态 HMAC/mTLS 与动态发现均可配置 peer-name；进程名不可在生命周期内更改。
`peer.Resolve` 显式选择 name/domain；不同 PeerID/PeerBoot 同名返回 Exists，
不踢节点、不自动选赢家。一个 peer 的 domain 全部离线后仍保留其名称，直到会话结束。

`SetReady`、`ResolveReady`、`WaitReady` 区分 transport 与业务可用性；每 domain
新 boot 都从 false 开始，重连重新发布当前状态。Ready 是应用声明，不撤销既有
PID，也不代表健康、共识或执行 ACK。I/O owner 只处理宿主状态，语言值在 VM owner
上构造。`Peers` / `Domains` 和对应 C API 提供有界分页、完整身份及冲突诊断，
单页最多 64 项；它们是实时观察，不是原子成员快照。新查询保留 uint32 DomainID
和 uint64 DomainBoot，UINT32_MAX 的本地查询/解析基本测试通过。

本轮 `GOTOOLCHAIN=go1.27.1`：worker 10、mux 29、host 9+2、协议 9 组通过；
普通/TLS 进程目标分别 5/8 个 Go 顶层测试，包含新名称/Ready HMAC/mTLS 子场景，
原 discovery 和 Actor 用例通过。compact/v1 worker 7 组及 CLI/进程回归通过。
基本测试包括冲突不中断连接、全 domain 下线仍冲突、LEAVE 清除冲突、重连发布
Ready、domain 重启重置，以及分页查询。

详细契约见 [domain 状态设计记录](2026-11-29-peer-domain-status.md)。此项不替代
Actor 服务名目录：`gogo/node` 的 wide 适配、Register/Whereis、factory、统一预算
和 blocking pool 仍继续实现；08 的完整候选/重复身份诊断及 11 扩展验收保留。


### 10 Actor 服务目录里程碑（2026-11-29）

`peer.Register/Unregister/Whereis/WhereisName` 已接通。每 VM 使用独立、VM 计费的
256 项固定表，保存完整 ActorID，名称上限 128 字节；死亡绑定在表操作时回收。
私有 actor.Register 表不公开。注册/注销只接受本地 host port 命令，远端通过独立
查询 Actor 获取 PID，Reply 继续走既有 codec/export 规则；应用 main door 不被替换。
注册不设置 Ready，注销不撤销已经发出的 PID。

私有 supervisor 使用 Monitor/Link 管理查询 Actor，目录重建保留名称，domain
重启清空。新增必需能力 DIRECTORY=1024 和固定 20-byte 控制帧，仅发布精确 domain
实例的目录 ActorID；服务名称不进入 gossip。同进程查询走现有内存通道，远端查询
走普通 Actor Call；名称解析和查询共享总期限，只有只读查询可重查已退出的目录。
详见[服务目录设计记录](2026-11-29-peer-services.md)。

基本验证（`GOTOOLCHAIN=go1.27.1`）：worker 11、mux 31、协议 9 组通过；
普通/TLS 进程目标分别 6/9 个执行的顶层测试，seed TLS 2 组通过；compact/v1 worker
7 组和 CLI/进程 2 项通过。最终 supervisor 关联退出及并发首次注册调整后，重新
通过 worker 11 组与 Services 的 HMAC/mTLS 两个真实进程子场景。新增覆盖查名后
Call、私有名称隔离、只读查询、冲突、Ready 独立、注销后旧 PID 可用、目标退出清理、
目录重建、VM 重启、主 Actor 注册、有界容量以及含 NUL 的完整长度名称。

此次完成服务目录切片。node wide 适配、factory 放置、统一预算、blocking pool 和
应用生命周期仍继续开发；完整工作包未标为完成。扩展异常、长稳、性能和跨物理主机
验收按要求后补。本轮日志：`/tmp/gogo-peer-services-{basic,feature,process,final,process-final}.log`。

### 10 node wide 服务 facade 里程碑（2026-11-29）

`node.Register/Unregister/Whereis/Self/Nodes` 已接入 peer 服务目录。目标名称要求显式
`peer-name/domain` 或 `PeerID/domain`，完整 uint32 DomainID，不把同进程的其他 VM
当作当前 VM。Self/Nodes 支持匿名 peer 的 ID 回退，Nodes 对冲突名称使用显式 ID；
实际名称查找仍返回 Exists，连接保持。注册与 Ready 独立，注销不撤销已发出的 PID。

新增编译时 `sys.WideIdentity()`，直接条件只生成对应实现，同时裁剪按需函数和
镜像 driver requirements。默认 compact 不编入 peer 函数，wide 不编入 v1 agent/
握手；同一 Program 可交替编译两个 profile。peer port 为 optional，API 处理其缺失。
compact 最低格式保持，三个样例增加 164–172 B 类型元数据。新 profile 判断没有
新增 VM opcode 或内存字段。迁移契约见 [node facade 记录](2026-11-29-node-peer-facade.md)。

基本验证（Go 1.27.1）：compiler/cmd/gogo 通过；identity_profile golden 在 host 和
MCU 配置 VM 通过；peer worker 13 组、普通/TLS 进程目标 7/10 个执行的顶层用例、
TLS seed 2 组通过；compact server worker 7 组与进程/CLI 2 项通过。v1 host 的
Star/NoNetwork/NodeHello 和 MCU 配置的 Star/NoNetwork 均通过。

wide Listen/Connect 及 Opt 变体明确返回 Unsupported。Disconnect 是 v1-only，
Subscribe 的 peer 事件尚未实现，两个入口仍在 wide 编译时明确拒绝。08 的完整实例
事件/候选诊断、10 的 factory/统一预算/阻塞池/应用生命周期以及 11 的完整验收均
继续保留；本次只勾选 10 的 domain 名称与服务注册项。扩展异常与长稳验证后补。

日志：`/tmp/gogo-node-profile-{compiler-final,final,golden,v1,mcu}.log`。

### 08 完整实例事件订阅里程碑（2026-11-29）

新增 peer.Subscribe/Unsubscribe 与 Event。Up/Down/Changed 保留完整 peer/domain
实例；远端事件额外保留认证 SessionID、连接及路由代次。本地生命周期事件不重复
报告本地 VM pair；Ready/目录变化独立于 Up，Down 保留实例最后观察状态。

bridge 使用固定 512 条进程 journal，订阅的 native cursor 存在其 owner port 中。
等待读取复用 worker RX 唤醒，没有轮询 timer；每轮最多完成 64 个等待回复。
慢订阅覆盖后明确返回 EventsLost/Overflow 并终止，不静默跳过事件；序号不回绕。
caller 退出、取消、port close/handoff 和 VM detach 清理订阅。普通 Actor 额度保持，
意外 observer 退出可用 Monitor 观察；分页状态与事件不是原子快照。

node.Subscribe 的 wide 编译限制已解除；映射未来 Up/Down，稳定使用 PeerID/domain
字符串，启动/缺口/底层 observer 失败通过 node.EventsLost 通知。compact 仍选 v1，
Disconnect 仍拒绝 wide。详细契约见 [peer 事件设计](2026-11-29-peer-events.md)。

基本验证（Go 1.27.1）：worker 15 组通过；普通/TLS 进程回归通过，最终调整后 Events
的 HMAC/mTLS 两个子场景再次通过；TLS seed 2 组、compact worker 7 组和进程/CLI
2 项、compiler/cmd/gogo 通过。v1 host 的 Star/NoNetwork/NodeHello、MCU 配置的
Star/NoNetwork、host/MCU identity_profile golden 通过。新增覆盖远端/本地域重启、
精确旧/新事件、Ready/目录变化、node 投影、订阅清理和确定性 journal 缺口/重订阅。

完整候选/重复身份诊断、factory 放置、统一预算、blocking pool、应用生命周期和
发布验收继续保留。扩展异常/长稳/性能/跨物理主机测试按最新要求后补，08–11 未宣告完成。
日志：`/tmp/gogo-peer-events-{feature,regression,compiler,final,v1}.log`。

### 10 factory 放置里程碑与交接（2026-11-29）

新增 StartFactory/ChooseFactory/Create/InspectFactory/LocalLoad：显式部署本地入口，
按业务 key、VM run queue/子 Actor 占用或软/硬亲和性选择域，目标线程本地 SpawnLink。
不修改 actor.Spawn，不跨 VM 传 closure。固定容量和 Actor 配额限制状态，监视 child
回收名额；Create 固定 factory PID、不重试，Call 失败返回明确 Uncertain 标记。
新增 owner-only load 命令，不增加 VM/MCU 字段，不做周期负载广播。

基本验证：worker 16 组、普通/TLS 跨进程回归（含 HMAC/mTLS factory）、TLS discovery
2 组、compact worker 7 组及进程/CLI 2 项、compiler/cmd/gogo 全部通过。v1 host
Star/NoNetwork/NodeHello 和 MCU 配置 Star/NoNetwork 通过。双 domain 的真实
factory 示例完成 8 个 key 的分布和 RPC，并正常退出。扩展异常、长稳和性能验收未执行。
详见 [factory 契约](2026-11-29-peer-factory.md)，日志在
`/tmp/gogo-peer-factory-{feature,regression,compiler,v1,example-run}.log`。

按用户最新要求，在本里程碑提交并创建英文 issue 后停止，由用户接手后续。
[英文交接计划](2026-11-29-peer-runtime-handoff.md) 保留完整未完成范围：统一预算、
blocking pool、应用生命周期、候选/重复身份诊断和 06-W/跨主机/多平台/兼容/性能/
24h 稳定性验收。原总体目标未完成，不把本次里程碑当作整项验收。

### 2026-11-30 接手：macOS 验证、统一预算、blocking pool、身份诊断与 06-W 收尾

接手后先补 macOS：peer/server 全部目标（含 ASan/UBSan、Clang TSan；Apple ASan
无 LeakSanitizer，Makefile 仅在 Linux 打开泄漏检查）在 macOS 15/kqueue 本地通过，
04/05 的 kqueue 验证由此完成；同时修复了未随实现更新的书片段与 fail-closed 慢读者
测试，以及几个慢 CI 机器上的计时型测试。

随后并行完成四项，各自经独立 review 与修复后合并：

- 统一预算（10）：进程 → domain RX、bridge TX、net RX/TX、TLS、discovery、blocking
  的分层节点；先扣后分配、释放后归还；数据不得占用任何层的控制预留，入站帧按类型
  计费；`gogopeer --limit`/`--print-limits`，拒绝原因可观察，默认值与原常量一致。
- blocking pool（10）：主机名解析（`resolve` port、`gogo/resolve`），有界线程/队列/
  字节、每 domain 线程份额，完成按 domain incarnation 与 port 代次校验；释放时结清
  卡住任务的预算。
- 身份诊断（08）：候选、种子、成员 owner revision、进行中握手、PeerID/boot/名称冲突、
  拨号决定的有界分页诊断（`peer.Diagnostics`、`--peer-diag`）；未认证 HELLO 只记为
  unverified，诊断不改变准入与会话。
- 06-W：`PEER_CAP_WIDE` 显式协商与 `PEER_PROFILE` 拒绝，gogopeer 拒绝紧凑镜像；
  churn/计数边界/容量测试。新旧 gogopeer 不能互连（无滚动升级）。

验证：合并结果在 macOS 上 `make test` 与 CI 全部 29 步通过；Linux（workstation）
`make test`、CI 步骤与 fuzz 通过，另有两项仅本机环境失败（无 mbedTLS 源码；内核
ASLR 与 TSan 不兼容，合并前同样失败）。剩余：10 的应用生命周期（进行中），以及 11
的兼容、性能、跨物理主机、故障与 24 小时稳定性验收。

### 2026-11-30 应用生命周期（10 完成）

domain 状态 running → draining → flushing/quiesced → stopped：撤回并广播 Ready、
factory 拒绝新 Create（Closed，Uncertain=false），应用通过 `peer.WatchDrain`/
`peer.DrainDone` 分阶段参与，factory 以 `FactoryOptions{Drain: true}` 显式加入；
`app-drain-ms` 截止后拆除 VM（含 trap exit 与 CPU 忙 Actor）。进程停止时 domain 先
quiesce、传输保持打开，再走原 freeze → VM stop → transport drain/LEAVE。单 domain
`server_domain_drain` + `server_runtime_restart`，SIGHUP 滚动重建（等待新 boot Ready，
失败则停止并以非零退出）；旧 PID 失败，不重放。运行时线程一律屏蔽异步信号。经独立
review 修复后合并；macOS CI 全部步骤通过，Linux 通过（`make test` 一次偶发失败、重跑
通过，归入 11 的偶发测试排查）。工作包 10 全部完成，剩余 11 的验收。

### 2026-11-30 工作包 11：兼容、跨主机/故障注入与性能

- 兼容：v1 镜像回到 e3c625a 编译器的字节级一致（用到 gogo/node 的差 4 字节类型名）；
  固件各 +352 B、IRAM/DRAM 不变、VM 核心 +360 B（34,423）；新增 `test-dist-server1`
  （CI）与手动的 `test-dist-compat`（新旧星形互通四种组合）。修复 gogoserver v1 domain
  结束规则、TestStar 与慢读者的计时假设，以及编译器按需类型漏收嵌套字段类型的问题。
- 跨物理主机（Mac/kqueue ↔ Linux/epoll，局域网）25 个场景 75/75；网络命名空间故障
  注入 18 个场景 54/54、sanitizer 子集 24/24。修复超时后迟到 Reply 断开整条会话的问题
  （改为丢弃并计数 `late_replies`），新增 `--rebuild-on-usr1`。
- 性能：独立负载 8 worker 7.5x、16 worker 12.5x；跨 domain 与网络不随 worker 增长，
  受 wire credit 往返、单 I/O 线程与 bridge 全局锁限制（列为后续重设计）。reactor
  只扫已占用槽（v1 reactor Call 34k → 70k/s）等 4 项优化经并发审查后合并。
- 退出时最后报告丢失（SA_RESTART）与若干慢机器计时型测试已按根因修复。

剩余：24 小时混合负载（harness 开发中）、容量审核的内核 socket buffer 部分、
最终 API/配置/错误/指标/迁移文档汇总。
