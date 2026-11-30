# gogo 对等分布式 Actor 与多核服务器运行时设计

日期：2026-11-29。状态：架构方向已确认，进入分阶段开发；功能完成度见[开发计划](2026-11-29-peer-runtime-plan.md)。

调研基线：提交 `d7ccfc9` 与调研时工作树中的分布式 P1 修复（现已提交为 `e3c625a`）。第 2 节保留调研时的代码快照，后续实现进度以[开发计划](2026-11-29-peer-runtime-plan.md)为准；其中 hostnet 每 VM 状态隔离已在首个工作包中完成。未提交改动不代表已发布能力。

## 1. 建议与范围

建议新增服务器运行模式：**服务器之间对等直连，服务器内部多个调度线程并行运行 Actor，独立 I/O reactor 管理网络；ESP32 等设备继续使用轻量接入模式。**

需要同时解决三个问题：

1. 去掉中心服务器的数据转发、节点 ID 分配和全局故障依赖。
2. 让一台多核服务器真正并行执行多个 Actor，而不只是提高 socket 数量。
3. 保持 PID、Call、Monitor、Link 在重启、重连、过载和线程竞争时的含义明确。

确认采用的长期架构是 **N 个调度线程各自独占一个 VM 分片**。一个 Actor 在生命周期内属于一个分片；同一分片继续使用现有单线程 VM。线程之间传递有界、不可变的数据，不直接访问对方的 Actor、堆、邮箱或分配器。创建时的放置策略、NUMA 绑定和 I/O 布局保持可配置；初始 I/O 后端采用 R 个 reactor 各自独占一组连接。

这具备单进程多线程、多核执行和异步 I/O，但第一版不承诺任意 Actor 在调度线程之间透明迁移。共享同一个 `Vm`、跨线程工作窃取是另一项运行时工程，不能通过给当前 run queue 加锁完成。

设计假设：首批部署为同一机房或可互通 VPC 中的 8–64 个服务器进程，CPU 密集与小消息 RPC 混合，每进程可配置多个 VM 分片。256 个服务器作为扩展验证点，1024 个及跨公网场景另行评估。以上是设计工作负载，不是实测支持上限。

第一版不提供透明 Actor 迁移、全局唯一服务、自动状态复制、exactly-once、任意 NAT 穿透。需要这些能力的业务可在消息层之上实现，并使用独立的一致性机制。

## 2. 当前实现：哪些能复用，哪些必须拆开

### 2.1 星型假设分布在多个层次

| 层次 | 当前事实与代码依据 | 对新设计的影响 |
|---|---|---|
| 公共 API | [`lib/node/node.gg`](../../lib/node/node.gg) 的 `Listen` / `Connect` 与 `canStart`：一个 VM 选择监听服务端或连接客户端 | 新增 peer 模式，不能循环调用 `Connect` 组成网络 |
| 身份分配 | `agentRun` 的服务端固定 `selfID=1`，`assignReq` 分配 16 位 ID；到 65535 后查找可复用 ID | 两个独立星型网络会有 ID 冲突，合并需要新身份模型 |
| 握手 | [`lib/node/link.gg`](../../lib/node/link.gg) 的 `serverHandshake` / `clientLink` 把中心分配的 ID 纳入认证 | peer 握手双方必须独立出示身份 |
| 路由 | [`runtime/dist/dist.c`](../../runtime/dist/dist.c) 的 `route`：目标直连，否则唯一 `relay` | 不能简单增加多个默认 relay，否则涉及环路、顺序和身份授权 |
| 连接约束 | `n_open` 强制一个 VM 一个 self ID、一个 peer 一条连接、最多一个 relay | 连接管理与节点生命周期需分离 |
| 来源校验 | `frame_in`：只有 relay 能以其他节点的 src 发言 | 对等连接必须校验真实发送方；网关另有授权规则 |
| 节点发现 | `nodeup_to` 和 `F_NODEUP/F_NODEDOWN`：中心向所有叶子广播 | peer 模式不能把任何邻居的 NODEDOWN 当成全局死亡事实 |
| 故障处理 | `n_close` / `node_gone` 清理代理、watch 和 pending Call；最后一个 link 关闭还清除 self/export | peer 节点即使暂时没有连接，也仍然有身份和本地服务 |
| 引用表示 | `Proxy.node`、`Watch.node`、`Pending.node` 为 16 位；Ref 用高 16 位节点号加低 48 位 serial | 身份变化必须覆盖嵌套 PID、Ref、回复、监控，不能只改帧头 |
| host 快速路径 | [`platform/unix/hostnet.c`](../../platform/unix/hostnet.c) 的 `DistCarrier` 接管 socket，直接调用 `dist_carried_input` | 已省掉 link actor 搬运，但仍在 VM 线程内运行 |

现有代码可以复用：Actor API、值编解码的类型校验、export 权限边界、Call/Monitor/Link 状态机的大部分逻辑、carrier 的全帧接收契约和故障注入测试。

现有工作树中的传输失败立即禁路由、延迟清理端口、失败通知 OOM 时 fail-stop、序号耗尽主动断开等修复，应作为新模式的最低行为要求。参见 [P1 计划](2026-11-29-dist-p1.md)，其完成状态以该工作项实际验收为准。

### 2.2 单机执行与内存模型

| 代码依据 | 当前机制 | 多线程风险或复用点 |
|---|---|---|
| [`runtime/vm/interp.c`](../../runtime/vm/interp.c) `vm_step` | 轮流 drain I/O、触发 timer、运行一个 Actor 时间片 | 一个 VM 没有多个并行执行者 |
| [`runtime/vm/actor.h`](../../runtime/vm/actor.h) `Vm` | run queue、Actor 表、模块、timer、bytes、allocator 都属于 VM | 这些状态没有为并发访问设计 |
| [`runtime/vm/msg.c`](../../runtime/vm/msg.c) | 复制消息、更新目标邮箱并唤醒 Actor；复制过程会标记源堆对象 | 外线程不能直接调用现有消息投递路径 |
| [`runtime/vm/bytes.h`](../../runtime/vm/bytes.h) | Bytes handle 与引用计数属于 VM；资源紧张时可能回收其他 Actor | 不能把一个 VM 的 handle 放进另一个 VM，也不能只改成原子计数就并发 GC |
| [`runtime/vm/evq.h`](../../runtime/vm/evq.h) | 单生产者、单消费者 ISR 事件环，满时丢新事件 | 不适合作为多个 reactor 的可靠网络收件箱 |
| [`runtime/embed/inbox.c`](../../runtime/embed/inbox.c) | 原子发布、批量取出的跨线程 post inbox | 可复用其所有权、发布与批量交付思想；协议和额度需扩展 |
| [`runtime/embed/poster.c`](../../runtime/embed/poster.c) | post 与 VM 销毁的并发握手 | 可复用关闭期间拒绝新投递、防悬空引用的设计 |
| [`runtime/embed/host_posix.c`](../../runtime/embed/host_posix.c) | 每实例 wait/wake latch、运行线程 | 已有防丢唤醒基础 |
| `platform/unix/hostnet.c` | 明确假设一个进程一个 VM；连接表和 poll 状态为文件级状态 | 多 VM host 需先实例化或迁移这些状态 |

现有 `gogo_run_thread` 的含义是把一个 VM 交给一个线程；不是让一个 VM 获得多核调度。现有 `libgogo.a` 也没有直接包含 dist/hostnet，不能把“有多 VM 嵌入接口”理解成“已经有多线程分布式服务器”。依据是 [`Makefile`](../../Makefile) 的 `LIB_SRCS`。

### 2.3 当前容量并不等于服务器内存容量

由 `DIST_SLOT_BASE=0xF000` 与 `port_base=65536-max_ports`：

```text
proxy_slots <= 4096 - max_ports
实际 proxy 数 = min(48 + 2 * max_links, proxy_slots)
exports = 48 + 2 * max_links
watches = 16 + 2 * max_links
pending_calls = 8 + max_links
```

host 默认 `max_links=512`、`max_ports=1024` 时，proxy 表初始容量为 1072，PID 编码留出的硬上限为 3072。提高端口上限到 2048 会把这个硬上限压到 2048。连接更多，不代表可以同时引用更多远程 Actor。

[`tests/dist/scale_test.go`](../../tests/dist/scale_test.go) 包含 512 连接测试和特定参数下约 1380 客户端的容量场景。这是测试所覆盖的配置，不是吞吐 benchmark；本调研没有重新执行并认定这些测试通过。

另一个服务器限制是当前 32 位发送序号：连续每秒 100 万帧，约 71.6 分钟就会到 `0xFFFFFFFE` 附近；每秒 10 万帧约 11.9 小时。这是按帧率计算的协议寿命，不是现有实现能达到的吞吐。v2 应使用 64 位序号。

## 3. 方案比较与参考

### 3.1 网络拓扑

| 方案 | 优点 | 代价 | 决定 |
|---|---|---|---|
| 优化现有星型中心 | 改动最少，设备简单 | 中心的 CPU、网卡和故障域仍集中 | 保留设备用途 |
| 服务器全互联 | 任意服务器业务消息一跳；故障定位直接；无需多跳路由 | 每台 O(S) 连接，全局 O(S²) | 首版采用 |
| 少量发现邻居 + 按需业务直连 | 稀疏业务时节省连接 | 首次发送、连接淘汰、monitor 保活与重连语义更复杂 | 达到规模阈值后演进 |
| 任意多跳 mesh / DHT | 每节点可保持较少连接 | 环路、TTL、路径变化、跨路径排序、relay 身份授权 | 暂不采用 |
| 外部消息 broker | 运维和投递能力成熟 | 原生 PID、远程 Link/Monitor 仍需适配；增加外部数据路径 | 不作为透明 actor 传输层 |

Distributed Erlang 默认会通过已有连接发现其他节点并尝试直连，远程 PID 与本地名称也分开处理；这支持“直连数据面、节点本地注册表”的选择，但不意味着照搬其规模与性能结论。[Erlang 分布式文档](https://www.erlang.org/doc/system/distributed.html)

### 3.2 单机并发架构

| 方案 | 多核 Actor 执行 | 当前代码适配成本 | 主要限制 |
|---|---|---|---|
| 一个 VM + 独立 I/O 线程 | 否，Actor 仍单线程 | 中 | 只能消除部分 I/O 干扰 |
| 多个进程，每进程一个 VM | 是 | 低 | 进程管理、内部通信与重复连接成本 |
| 一个进程，多线程各自持有 VM 分片 | 是 | 中 | Actor 固定分片，需要显式放置与跨分片传输 |
| 一个共享 VM，多线程调度 Actor | 是 | 高 | 邮箱、GC、bytes、模块卸载、PID、端口、退出处理均需并发化 |

**选择第三种作为长期服务器运行时，第二种作为早期基线和回退路径。** 第四种不在当前路线图中；只有新需求和测量证明必要时才重新立项，不把 work stealing 视为必经阶段。

Go runtime 的参考点是 G/M/P 分工、每处理器调度状态、阻塞工作处理，以及 netpoll 与可运行任务之间的衔接。它不是简单的“一个固定 I/O 线程加一个调度线程”；gogo 无须为了使用多核而实现完整 GMP。[Go runtime HACKING](https://go.dev/src/runtime/HACKING)、[调度器源码](https://go.dev/src/runtime/proc.go)、[netpoll 源码](https://go.dev/src/runtime/netpoll.go)

### 3.3 成员发现不等于一致性决策

SWIM 把故障探测与成员信息传播分开，并用 suspicion 减少误判。memberlist 的 Lifeguard 进一步考虑本地 CPU 忙、处理消息慢造成的误报。这些原则适用；第一版小规模全互联无需立即实现整套 SWIM。[SWIM 原论文](https://www.cs.cornell.edu/projects/Quicksilver/public_pdfs/SWIM.pdf)、[memberlist 协议说明](https://github.com/hashicorp/memberlist#protocol)

Akka 使用进程实例 UID 区分同址重启，并区分成员状态与 unreachable；Orleans 则结合成员表协调与直接探测。二者说明“传输可达性”和“谁有权继续承载唯一服务”是两个问题。本文只对前者提供底层能力，不从 gossip 推导唯一服务资格。[Akka 成员协议](https://doc.akka.io/libraries/akka-core/current/typed/cluster-membership.html)、[Orleans 成员协议](https://dotnet.github.io/orleans/Runtime-Implementation-Details/Cluster-Management.html)

## 4. 目标结构

```mermaid
flowchart LR
    D1[设备组 A] --> GA[接入网关 A]
    D2[设备组 B] --> GB[接入网关 B]
    subgraph Servers[服务器对等网络]
        A[服务器 A] <--> B[服务器 B]
        B <--> C[服务器 C]
        C <--> A
    end
    GA -. 后续显式桥接 .-> A
    GB -. 后续显式桥接 .-> B
    Seeds[多个 seed 地址] -. 只用于引导发现 .-> Servers
```

网关与 peer 网络的透明协议桥接不是第一版交付。设备可先继续使用原星型程序，或通过应用服务显式接入服务器；两者的支持级别见第 12 节。

```mermaid
flowchart TB
    Peer[其他服务器] <--> R[1..R 个 I/O reactors]
    R <-- 有界命令与完成队列 --> W0[Scheduler 0 / VM shard 0]
    R <-- 有界命令与完成队列 --> W1[Scheduler 1 / VM shard 1]
    R <-- 有界命令与完成队列 --> WN[Scheduler N / VM shard N]
    W0 <-- 进程内消息通道 --> W1
    W1 <-- 进程内消息通道 --> WN
    CP[成员与连接控制器] <-- 控制事件 --> R
    BP[有界阻塞工作池] <-- 请求与完成 --> W0
    BP <-- 请求与完成 --> W1
```

定义四个不同概念：

- **服务器 peer**：一个服务器运行时进程，拥有外部监听地址与连接。连接数量按服务器进程计算。
- **VM 分片 / actor domain**：Actor、堆、邮箱、timer、模块和代理表的单线程所有权边界。
- **scheduler worker**：驱动一个分片的 OS 线程；初期一对一固定绑定。
- **reactor**：拥有 fd、TLS、收发队列和网络会话序号的 OS 线程，不执行用户 Actor。

网络层不能让服务器 A 的每个分片都连接服务器 B 的每个分片。S 个服务器、每个 W 个分片若全按独立 peer 建连，连接数会接近 `(S*W)²/2`。正式多线程模式必须复用服务器间连接，在帧中区分源/目标 domain。

早期单 VM peer 原型可以一进程一分片，但协议从一开始保留 domain 身份，避免以后推倒 PID 与帧头。

## 5. 身份、PID、Ref 与名称

### 5.1 分开稳定身份、启动实例与连接会话

建议 v2 使用以下逻辑身份；各随机字段由系统 CSPRNG 生成，不使用 `vm_random` 的可预测 fallback：

```text
PeerID           : 128 bit，持久化服务器身份，不依赖 IP/名称
PeerBoot         : 128 bit，每次服务器运行时重建时更新
DomainID         : 32 bit，同一服务器内的分片编号
DomainBoot       : 64 bit，分片重建时更新
ActorID          : 64 bit，domain 内单调分配的导出 Actor 标识

DomainInstance   = (PeerID, PeerBoot, DomainID, DomainBoot)
RemoteActorID    = (DomainInstance, ActorID)
RemoteRefID      = (DomainInstance, RefSerial)
SessionID        = 本次双向认证握手产生的新会话标识
```

`PeerBoot` 和 `DomainBoot` 标识实例，不参与“更大就是更新”的比较。分区中出现两个相同 `PeerID` 的活实例，不能按随机数大小选赢家。配置复制导致身份冲突时报告冲突并拒绝把它们合并为一个节点。

持久化文件需原子创建、明确权限，克隆服务器模板时必须重建 PeerID。生产模式建议把 PeerID 绑定到证书身份；共享 token 模式只表示同一信任域，不能防止持有 token 的节点冒充其他成员。

host 启动库现已实现这一部分的本地文件契约：预置的 0700 私有 state-dir，整个 host 生命周期持有 `peer.lock` 的独占锁；`peer.id` 先写入 0600 临时文件并 fsync，再以不覆盖目标的 linkat 发布并 fsync 目录。已有损坏身份拒绝启动，不自动换 ID。每次 host 启动生成新的 PeerBoot，每次握手尝试重新从系统 CSPRNG 取得 nonce；随机源失败拒绝操作。配置解析是有界、无副作用的独立步骤，密钥文件单独读取并校验权限。详见 [host 启动接口](../../runtime/server/README.md#peer-host-startup-implemented-library-server-wiring-pending)。实际 listener/static-dial controller 已使用这个启动库；domain/worker、server 入口接线与证书绑定仍须完成。

`ActorID` 不直接复用当前 32 位 Actor term。export 表建立 `ActorID -> local term` 映射，退出时删除正反向映射，ID 不复用，计数耗尽前拒绝新导出并受控重建 domain。这避免线上 Actor 身份随本地 slot 的 12 位 generation 回绕而重用。ActorID 0 保留给 domain 的 door，继续禁止对 door 执行 Link/Kill；普通 ActorID 从 1 开始。

### 5.2 先保留语言层 PID，明确紧凑表示的边界

第一阶段 `actor.PID` 仍是现有 term，本地代理表映射到完整 `RemoteActorID`。网络中的 PID 返回其原 domain 时，通过 export 表还原本地 PID，保持正常生命周期内的相等与 round-trip。

具体要求：

- proxy、watch、pending call 都以完整实例及必要的 session generation 索引，不能只存 PeerID 或 16 位网络 ID。
- 活跃 peer 的 proxy 不因为表满而无声 LRU 替换；新引用导入失败需有原因计数，显式 lookup 返回 `errors.TooMany`。普通 Send 的接收失败仍按丢弃契约处理。
- 代理 slot 回收可以增加 generation，但回绕前退休该 slot，不能让很久以前保存的 PID 指向新对象。监控与 pending Call 引用必须在回收前清理。
- 当前本地 PID 自身的 12 位 generation 回绕是已有独立边界；新增 64 位导出 ID 不会修复业务在本地无限期保存过期 PID 的问题。需要长期强身份的服务器 profile 应一并采用宽 PID，或对本地 slot 实施退休策略。

**这是一条有明确容量限制的兼容路线。** 单分片同时引用上万远程 Actor 时，扩大 hash table 不能突破 term 的槽位范围。须另立 host 宽 PID 表示（如新的堆对象 kind），同时修改类型检查、相等、消息复制、GC、打印、内建操作和嵌入接口验证。不能在容量承诺中隐藏这个工作量。

### 5.3 Ref 不能仅把 wire 的 node 字段改宽

当前 `K_REF` 为 64 位值，高 16 位用于远程来源，低 48 位为序号。紧凑 v2 profile 可以把高 16 位改为**本 VM 内的 origin handle**，由映射表解析到完整 DomainInstance；线上始终发送完整来源。

约束：handle 0 只表示本地 Ref；远程 handle 在整个 VM 生命周期内不复用，包括 origin 下线后。因为 Ref 可能藏在长期存活的堆和消息中，没有全局存活扫描就不能安全回收。上限为 65535 个历史远程来源，配置可以更低，耗尽必须显式报错，不能循环使用。

同时限制本地 serial 不进入高 16 位。按每秒 100 万个 Ref 计算，48 位约 8.9 年；这里同样只是数值边界。单纯停止并重启 node agent 不能重置仍有本地 Ref 存活的计数器或来源表。

对于高 churn、大规模长时间运行的 host，推荐宽 Ref 对象直接保存完整来源及 64 位 serial。此改动需审计 `heap_new_ref`、Ref 相等、Call/Reply、Monitor/Demonitor、GC、消息复制、系统消息结构；它与网络协议版本、字节码特性版本分别管理。紧凑 profile 只可在历史来源预算内上线：例如持续导入约 1000 个远程 domain、每个 domain 每日重建一次，约两个月就可能耗尽 16 位 handle。因此，宽引用虽可与基础 peer 原型分开实施，但在该类部署中是生产准入条件，不能无限延期。

v2 wire 的 RefSerial 固定为 u64；紧凑 profile 只接受其低 48 位范围，超出则明确拒绝该能力组合或值，不得截断。宽 profile 与紧凑 profile 的互通限制通过握手能力及 codec 错误显式表达。

继续保留“远端不能在普通值中导入本 domain 的 Ref”的防伪规则。合法 reply 走显式 REPLY 路径，并匹配目标 Actor、pending serial、对端实例和有效会话。

### 5.4 名称只做发现

名称建议为 `compute-a/0`、`compute-a/1`，标识服务器上的 domain。`node.Register("worker", pid)` 仍是当前 domain 的注册；`node.Whereis("compute-b/2", "worker", timeout)` 查询指定 domain 的独立服务目录 Actor，main door 保留给应用。

当前实现要求显式 `/domain`，不提供 `compute-b` 隐式 `/0` 别名。一个名称对应多个已验证实例时应报告冲突，不自动踢掉旧实例。初期用 `errors.Exists` 配合可读诊断；如需专用错误码，按现有错误空间统一分配。

服务名到 Actor 的解析在目标 domain 完成；成员 gossip 不传播每一个 Actor 名称。Peer 已连接并不意味着业务 worker 已经注册，业务 ready 与传输 ready 分开。

## 6. 服务器对等网络

### 6.1 引导与发现

1. 进程加载 PeerID，生成 PeerBoot，启动监听；监听地址与对外公布地址分开。
2. 向配置的多个 seed 尝试认证连接。seed 是普通 peer，只提供已知成员摘要，不分配身份、不转发业务、不决定 leader。
3. seed 返回候选 PeerID、PeerBoot、名称、地址、协议能力、domain 描述。
4. 本机直接连接候选服务器并认证，只有成功后才安装业务路由。第三方传来的地址是候选，不是活性证明。
5. 通过增量通知传播候选变化，并周期性交换 digest / 分页 snapshot 补齐遗漏。

全部 seed 不可达时，显式 bootstrap 模式可形成独立网络；普通 join 模式保持 joining 并重试，不能对调用者宣称已经加入目标网络。相同 cluster ID 的两个分区可以在发现恢复后建立连接，但同名服务冲突必须暴露。

首版可以只支持静态 IP 和配置 seed。DNS、IPv6、服务发现插件是地址解析适配层的后续能力，不依赖今天 `parseAddr` 的 IPv4 字符串拆分。允许列表、地址范围与角色限制适用于所有被传播的候选地址。

### 6.2 全互联控制协议

小规模版采用 TCP 会话上的直接心跳和成员摘要，暂不引入 UDP：

```text
候选记录 = PeerID + PeerBoot + 地址 + owner revision + 过期信息
本地观察 = discovered / dialing / ready / unreachable / conflict
```

地址 revision 只在同一 PeerBoot 内递增；不同 Boot 不能用 wall clock 或 revision 直接排序。别人报告 B 不可达时，A 只记录观察与触发验证，不能据此切断仍正常的 A–B 会话。

owner 的 LEAVE 只作用于精确实例；第三方的负面信息不等同于 owner leave。旧 snapshot 可以让某个地址再次成为候选，但不得直接触发 Up、恢复 route 或复活 watch。重新 ready 必须通过新鲜挑战与会话提交。

成员快照分页、增量队列、候选条数、地址数量、TTL 和并发拨号都必须有界。snapshot 超时后丢弃未提交版本；digest 不一致就重拉分页，不能把半页状态当完整视图。历史发现记录可按 TTL 回收，而 Ref 的 origin handle 不随之回收。

### 6.3 同时连接与重连

每对服务器第一版仅有一条承载 Actor 信号的双向连接。

通过 PeerID 字典序指定较小的一方发起持久业务连接，较大的一方接受。初次访问 seed 可先建立仅用于发现的连接；获得身份后转为规范方向。所有服务器必须能接受来自其他服务器的连接，这是部署前提。

每对 peer 的发起侧只保留一个持久连接尝试。accept 侧按 `(peer instance, attempt nonce)` 排重；ACTIVE 会话存在时拒绝额外会话，不“谁后到谁替换”。会话只有双向确认提交后才允许发送业务帧。两端在提交中途断开可短暂观察不同状态，但均由连接超时收敛，不能同时交付两条连接的业务数据。

连接建立采用并发上限、指数退避与 jitter。健康 ACTIVE 会话不因更优地址、额外 seed 连接或配置刷新而自动切换。计划轮换必须先终止旧会话语义，再建立新会话。

### 6.4 心跳与 domain 健康

必须区分三种健康度：

| 信号 | 证明什么 | 不能证明什么 |
|---|---|---|
| TCP/TLS 活跃 | 网络传输还在工作 | Actor 正在被调度 |
| reactor PING/PONG | 对方 reactor 可响应 | 某个 VM 分片没有卡住 |
| domain 调度探针 | 目标 worker 处理了调度事件 | 业务没有死锁或逻辑故障 |

初始参数：会话就绪或上次匹配 PONG 后 1 s 发传输心跳，探测提交后约 5 s 未响应终止会话。即使持续收到业务帧也保留周期探测，单向流量不能证明反向链路正常；每 session 仅一个未确认探测。本地 owner 停顿可增加至多一个 timeout 的总宽限，并记录 lag，不能无限延期。调度探针计划为 1 s，worker 延迟过阈值标记 degraded。这些值需结合 p99 调度延迟、网络 RTT 和负载校准，不是可靠故障判定的理论上界。

EOF、RST、认证失败、明确写失败立即终止会话。纯超时可进入短暂 suspect，但发送和等待必须有界。本地过载要提高探测容忍度并报告自身健康，避免忙节点批量误判其他节点。

domain 探针停滞不能由 reactor 直接销毁那个 VM；线程可能仍在执行 C 代码。只能隔离新请求、报告无法服务，由 worker 在安全点退出，或最终由进程 supervisor 重启整个进程。

## 7. v2 传输协议与故障语义

### 7.1 单独版本，保留 MCU v1

新增 peer listener 与协议 magic/version，推荐使用独立端口。握手在认证 transcript 中绑定 cluster、双方 PeerID/Boot、协议版本、角色、能力、frame 上限、双方 nonce。拒绝跨 cluster、身份冲突和无共同版本；不静默退回明文。

生产 peer transport 推荐双向认证 TLS；受控内网实验模式可显式使用现有 token/HMAC 思路，但必须仍标明不加密。TLS 连接下不重复叠加无必要的逐帧 HMAC；使用 HMAC transport 时，MAC 覆盖长度、会话、方向、序号和全部帧内容。TLS 保护通信内容与完整性，peer 身份授权仍由上层策略完成。[TLS 1.3 规范](https://www.rfc-editor.org/rfc/rfc9846.html)

现有 host 的 `--host-net` 没有提供这样的服务端 TLS carrier，必须作为明确实现任务；也不能把 MCU 的 TLS client 直接当成已经具备的 peer TLS server。

建议公共帧头的逻辑字段如下；所有整数的字节序在协议固定为 little-endian：

```text
u32 length
u8  type
u8  flags
u16 reserved
u32 source_domain
u64 source_domain_boot
u32 target_domain
u64 target_domain_boot
u64 session_sequence
payload
[MAC，仅 HMAC transport]
```

源/目标 PeerInstance 已由当前直连会话确定。帧不能替第三台服务器发言；payload 内嵌的第三方 PID/Ref 则携带完整来源。SESSION、MEMBERS、PING 等连接级控制帧不使用普通 Actor door。

消息族复用 SEND、REPLY、LINK、UNLINK、MONITOR、DEMONITOR、DOWN、EXIT、KILL、GONE 的概念，但 Actor 字段改为导出 ActorID，补齐实例与 session 检查；新增 HELLO/READY、PING/PONG、MEMBERS、DOMAIN_UP/DOWN、LEAVE。不能把现有 reserved struct 字段原地加长，需新增类型与能力位。

原生宽分发的每次新 Link 还具有不复用的 u64 edge serial，并标明 serial 属于 source 还是 target domain。这与 language Ref 分开计数；Unlink/Exit 必须匹配完整端点、session 与具体 edge，防止同 session 内 Unlink 后重新 Link 被旧 Exit 命中。双方同时 Link 可各保留一条已发起的 edge，退出/断链只对 Actor pair 交付一次 Exit。Monitor 使用原生 Ref serial；Demonitor 先取消本地状态，迟到 Down 不能重新建立它。

watch 数量有界，metadata 与预留的宽 Down/Exit 通知计入本地 Actor 配额。关键控制帧无法完整提交时必须终止准确的物理连接，并清理该连接承载的相关 domain 状态；不能丢弃 DOWN/EXIT/UNLINK/DEMONITOR 后继续把会话视为健康。已预分配的终止通知与 Call 失败结果不依赖断链时再分配 VM 内存。真实 frame schema 见 [peer README](../../runtime/dist/peer/README.md#remote-actor-signals)。

初始默认仍是 4 KiB 最大帧；u32 length 是格式预留，不授权无界分配。只允许经双方协商和本地上限批准的尺寸，先检查长度再分配。更大 frame、分片和压缩应在小消息基线完成后单独测量。

64 位序号在连接交给 reactor 发送时分配，接收要求严格递增并按 v2 规则连续。接近耗尽时主动结束会话；绝不在同一会话内重置。

### 7.2 保留的契约

- **At most once**：传输层不重放旧会话的业务消息。Call 超时或断链时，调用方无法知道远端是否已执行；业务重试必须自行使用幂等键。
- **顺序**：同一发送 Actor 到同一目标 Actor，在一个有效会话内保持发送顺序；SEND 与由其产生的有序 Actor 控制信号不能因优先队列而逆序。
- **会话失败**：该 peer 下所有受影响 domain 的 pending Calls 得到 `NoConnection`，监控与链接终止一次，旧 proxy 失效。不影响其他健康 peer。
- **重连**：建立新 session，应用重新 lookup / monitor。旧本地 proxy 不自动复活；即使对端进程没重启，也不能偷偷恢复旧 watch 或重发 Call。
- **已入邮箱消息**：断链前已交付到邮箱的数据可能随后被 Actor 处理，故障通知不是业务事务回滚。
- **OOM**：沿用失败通知无法分配时的 fail-stop 规则，不能删掉 pending 状态后无声丢掉失败结果。

同发送者顺序与断链可丢信号的边界，也与 Erlang 文档描述的基本模型相近。[Erlang 信号交付说明](https://www.erlang.org/doc/system/ref_man_processes.html#delivery-of-signals)

### 7.3 精确清理，避免“杀掉整片网络”

推荐索引：

```text
PeerSession -> 所有关联 domain routes
DomainInstance -> proxies / inbound watches / outbound watches / pending calls
ActorID -> export / watch entries
PendingCall -> caller + serial + expected remote instance + session_generation
```

Session 失败先在传输层原子地禁止接受新发送，再通过每个 worker 的可靠控制槽发布失效；worker 在安全点清理自身状态。故障通知不经可能已满的数据队列排队。重复关闭、旧 session 的迟到回调、旧 domain 的完成事件全部幂等过滤。

新 socket 可以提前握手，但对某个 domain 开放新 session 流量之前，必须收到该 worker 对旧 session 清理完成的确认。未确认的 domain 保持 fenced、不给 ingress credit；其他已确认 domain 可独立恢复。compact profile 中，新 session 的旧 PID 转发只能创建新 generation 的代理，不能复用被判失效的旧代理值。native wide PID 直接携带 DomainInstance/ActorID，不包含 SessionID，也没有代理槽：同一个仍存活的 domain 实例重连后允许再次路由其已发布 PID，但旧 pending/watch 终止后不恢复；peer/domain 重启改变 boot，旧 PID 不会指向新实例。已经入邮箱的旧业务数据不回滚，但尚在 transport/inbox 中的旧 session frame 直接释放。

首次导入第三方 PID 时也必须核对完整 DomainInstance。首版遵循现有可达性边界：没有已认证直连 route 的第三方引用不能借由当前发送方变成可达；整条消息按 `unknown_route` 拒绝并计数。应用应先等目标 ready 或显式 Join/Whereis，普通 Send 不隐式执行阻塞拨号。将来若支持不可达但可保存的 PID，需要单独定义其代理寿命与导入契约。

若只有一个 domain 正常退出或重启，发送精确 DOMAIN_DOWN，不关闭其他 domain 的连接。移除所有连接不应清空当前本地 peer 身份。整个服务器运行时停止或控制器无法维持状态时才结束 PeerBoot 生命周期。

第一版不绕道第三台服务器补救 A–B 断链。绕路会把原本单流顺序变成跨路径问题，还需要额外身份授权、去重和 epoch；它是独立功能。

## 8. 多核运行时的实现设计

### 8.1 明确线程所有权

| 对象/操作 | 唯一修改者 | 跨线程访问方式 |
|---|---|---|
| Actor heap、stack、mailbox、run queue | 所属 scheduler worker | 投递不可变 envelope，由 owner 交付 |
| VM allocator、Bytes table、模块引用、timer、PID 表 | 所属 scheduler worker | 不共享原生对象与 handle |
| fd、TLS state、收发 buffer、连接 seq、partial write | 所属 reactor | 有界 transport command |
| peer 发现、规范拨号与会话协调 | 单一控制器执行上下文 | 快照与控制事件；不转发业务 payload |
| worker 本地 route/proxy/watch/call 状态 | 对应 worker | 应用版本化控制更新 |
| 阻塞文件/DNS/扩展任务 | 有界 blocking pool | 请求复制输入、完成返回数据与 generation |
| host 跨线程 buffer | 独立 buffer pool | 所有权转移；需要共享时显式原子引用 |

初期控制器作为 reactor 0 上有执行预算的 host 状态机，只有连接与成员控制事件进入；各 reactor 通过命令队列协调它。它不是业务 `/0` domain 中的普通 Actor，以免该分片阻塞时整个进程失去成员管理。后续如测出控制开销，再迁入独立管理线程。

reactor 不得调用 `actor_lookup` 后修改 Actor，不得调用 `heap_alloc`、`msg_try_enqueue`、`actor_exit`、`port_close` 或 `dist_carried_input` 进入 VM。carrier API 拆成“提交字节/命令”与“worker 消费完成事件”两部分。

工作包 04 的 v1 过渡实现位于 `runtime/server/reactor_posix.c`：握手仍在 owner，接管后的 socket I/O 进入 reactor；v1 MAC/seq 和 term codec 仍在 owner。恢复读取前，owner 交出旧 pump 已读到的半帧，reactor 将其拼成完整帧后发布。正常 EOF 按“已完成帧 → 断链”向 owner 交付；其他错误立即失效并丢弃未交付帧。这是 v1 兼容适配，不改变后续 v2 会话切换时的 fencing 规则。

### 8.2 接收路径

```text
socket ready
  -> reactor recv / TLS decode
  -> 验证边界、session、序号、domain header，形成完整 frame
  -> 预留目标 worker 的 ingress 字节额度
  -> 发布不可变 RxFrame(session generation, target domain, buffer)
  -> 唤醒 worker
  -> worker 在调度安全点验证 domain generation
  -> codec 做 term/type/export 校验
  -> 创建本 VM 的 Msg，并执行 mailbox quota 检查
  -> owner 更新 Actor run queue
  -> 归还 ingress buffer / credit
```

解码、分配目标 Actor 内存和触发 Actor 退出均在 worker。reactor 只操作 host buffer，不保存任何 GC 后会移动的 Actor 堆指针。

### 8.3 发送路径

```text
Actor Send/Call/Reply
  -> worker 检查 proxy 与 session generation
  -> worker 编码到 host-owned immutable buffer
  -> 预留连接 + domain + 全进程发送字节额度
  -> 发布 TxFrame(peer session, domain pair, buffer)
  -> reactor 按有序队列取出，分配 seq、TLS/MAC 编码
  -> send/writev；partial write 保存 offset
  -> 发送完成或失败后归还 buffer 与额度
```

当前 `DistState.scratch` 只能在同步调用期间借用，不能把其指针排进异步 reactor 队列。每个未完成帧必须拥有独立生命周期。

`DistCarrier.write=true` 的新语义仍是“整个 frame 已被传输层接受”，不是“对端收到了”。在入队前一次性预留完整帧空间；失败不得留下可继续发送的半帧。已被 reactor 接受后发生错误，必须产生可靠 session 失败事件。

### 8.4 跨线程队列与关闭协议

使用独立 host MPSC inbox，或固定 worker/reactor 对之间的 SPSC 队列。首版优先简单有界 MPSC + 批量 drain，测出竞争再改成分片 SPSC；不能把多个生产者直接接到现有 MCU evq。

跨线程消息示意如下；这只是所有权协议，不是直接可编译的 ABI：

```text
TxFrame { SessionHandle+Generation, SourceDomain, TargetDomain,
          BufferHandle, Length, ReservedCredit }
RxFrame { SessionHandle+Generation, TargetDomain+Boot,
          BufferHandle, Length, ReservedCredit }
ConnTerminal { SessionHandle+Generation, Reason }  // 预分配状态
```

BufferHandle 只引用 host pool，不能引用 `Vm.va` 或 Actor heap。fd 数字、`Port*` 和裸 `Actor*` 都不是跨线程消息的身份。

队列要求：

1. 同时限制条目数与字节数；额度在发布前申请，在最终释放 buffer 后归还。已经从队列取出但仍在解码的 batch 也计入内存。
2. release 发布、acquire 消费；沿用项目原子 builtin 封装以保持 C99 构建，不以 `volatile` 代替线程同步。
3. 同一 producer 的顺序不可逆转；批量提交与不同 reactor 的选择也必须保持同一 Actor 对的固定通道。
4. wait/wake 使用 latch 或等价双重检查；清除 sleeping 标志后重新检查 inbox 与 timer，再真正睡眠。
5. SessionDown、DomainStop、Shutdown 不靠普通数据队列碰运气。每 session/domain 有预分配终止状态，队列满仍可设置失败位并唤醒 owner。
6. envelope 带 worker/domain generation；退出时先关闭 admission，再使 producer 撤销或完成发布，等待 outstanding 引用归零，最后释放 VM 和端口。

关闭顺序为 `StopAccepting -> Quiescing -> DrainOrFail -> WorkersStopped -> ReactorsStopped -> Free`。其中 reactor 必须保持运行直到 worker 不再等待网络完成；worker 内存必须保持有效直到 reactor 与 blocking pool 都不能再发布指向该 generation 的事件。超时只能取消任务并按引用协议延后释放，不能 pthread_cancel 正在访问 VM 的线程。

### 8.5 分片内调度与公平性

每个 worker 继续使用现有 Actor reductions 和 run queue，但外层循环必须使用有限 `vm_step` budget，避免一个持续有 runnable Actor 的 VM 永远不返回 host 层。

每轮顺序建议：检查终止控制、限量交付 inbox、触发到期 timer、运行有限 Actor 时间片、检查输出与最早 deadline。初始可测试的 drain 上限为 64 个 frame 或 256 KiB，另加 elapsed-time budget；具体参数由尾延迟决定，不把数字写死为语言语义。

重编解码、GC、同步 C port command 都可能超过一个字节码时间片。对耗时 codec 做长度限制，对长任务分块；blocking pool 只处理可以独立复制输入/输出的操作。现有同步 FS/native 调用若直接放到后台却继续访问 VM，就是数据竞争，必须改为挂起 Actor、完成后在 owner 恢复的异步内建/port 协议。

worker 数根据可用 CPU 配额配置；容器 CPU quota、NUMA、reactor/TLS CPU 和阻塞池均需计入。默认值通过 benchmark 选择，不盲目等于宿主机所有逻辑核。第一版固定分片与线程绑定，NUMA 内优先分配内存。

### 8.6 跨分片消息与 Actor 放置

`actor.Spawn` 仍在当前 domain，保持闭包、模块、PID 与本地 port 的已有语义。跨 domain 创建 Actor 通过目标 domain 的 factory actor 完成：传递模块/入口标识与可序列化参数，由目标线程本地 Spawn，返回 PID。暂不提供跨线程搬运任意闭包。

一个服务器有多个 domain 时，应用配置每个 domain 的启动入口或同一程序的分片参数；不能无说明地把原 `main` 执行 N 次，导致监听端口、文件写入和后台任务重复。服务器控制器负责启动已配置的 domain；业务协调角色可以只放在 `/0`。

同 VM 消息继续走现有本地 copy；同进程跨 VM 消息通过 in-memory transport，初期复用 dist codec 的可传输值限制，无需 loopback TCP。sender 编码完才移交 buffer，receiver 在自己线程解码，不跨 VM 使用 `Msg*`、term、const/module tag 或 Bytes handle。

这意味着跨分片当前仍有远程消息的限制：不能发送 closure、pointer、map、port PID 等。即使同进程也不能宣称它与任意本地 Send 完全等价。后续优化可增加不可变大 Bytes 的共享宿主 buffer，但必须为每 VM 建自己的 handle、正确计费，并用独立 host 原子引用控制底层 buffer 寿命。

负载分配优先在创建时做：按业务 key 哈希或根据 worker 队列深度选择 factory。一个 Actor 本身仍串行，热点 Actor 要拆业务状态；N 个 worker 不会让一个 Actor 并行执行。

### 8.7 为什么暂不对单个 Actor 做 work stealing

当前 Actor 的运行依赖所属 VM 的 allocator、module table、PID、名字、timer、Bytes handle 和端口；偷走一个 `Actor*` 不能建立新的所有权边界。

后续如果做共享 VM 调度，至少需要以下独立设计与测试：

- Actor 状态原子转换，确保同一 Actor 从不被两个线程同时执行；有 running/runnable/waiting/exiting 的竞争协议。
- 邮箱 MPSC、唤醒去重，Send 与 Receive/Sleep/Exit 的无丢唤醒协议。
- PID 查找与 Actor 释放的安全回收，处理并发 Kill/Monitor/Send 的 use-after-free。
- actor-local GC 与跨线程 Bytes 引用的协调，取消当前“任意回收其他 Actor”的假设。
- 模块加载、引用计数、卸载和热更新的并发版本管理。
- timer 归属、port 线程亲和性、异步 I/O 完成路由、退出通知的顺序。
- 每 worker allocator cache、run queue、steal 协议及 NUMA 策略。

这条路线的准入理由应是：分片模型在代表性负载下出现持续不均衡，且创建时放置、业务拆分或重启迁移无法解决。多线程能力本身不依赖它。

## 9. 背压、顺序和性能优化

### 9.1 预算必须覆盖每一层

```text
总额外内存 ≈ 所有连接收发队列
             + reactor/worker inbox 中及处理中 buffers
             + TLS buffers + partial frames
             + codec 暂存 + proxy/watch/pending 表
             + blocking pool queued/inflight requests
```

当前 carrier 的单连接 256 KiB 限制不能当成全进程限制。每台 63 条连接仅发队列的理论上限就约 15.75 MiB；255 条约 63.75 MiB，尚未计算 TLS、收队列、VM 和内核 socket buffers。

建议同时配置全进程、单 peer、单 domain/channel 的字节额度和队列深度。控制队列预留容量，但不无限增长。成员控制和拨号不能抢占全部用户数据预算。

第一阶段保留明确失败策略：普通 Send 非阻塞，队列无法接收完整帧时终止受影响的逻辑通道或会话，并通知相关 watch/call；如果尚未实现可独立关闭的 domain channel，就必须如实终止整条 peer 会话。不要声称只影响某个 Actor。

后续增加可返回 `Busy` 的 admission API 与 channel credit。credit 保护接收入口 buffer，不等同于目标 Actor 邮箱空间；目标邮箱 quota 仍独立校验。若要保证已接受业务消息一定进入 mailbox，需要额外的 receiver admission/ACK 语义，超出当前 at-most-once 保证。

### 9.2 不能让一个慢 domain 阻塞所有分片

单条 TCP 复用多个 domain 有队头阻塞风险。仅暂停整条 socket 读取，会影响同 peer 上所有健康 domain。

正式分片复用版本应有 per-channel ingress credit、公平发送和有界帧大小，让发送端只向有额度的 channel 发送业务数据；反向 credit 与连接管理帧使用预留额度。对端违反 credit 时终止相应协议通道或会话。即便这样，TCP 已入内核的字节仍然有 HOL，不能承诺完全消除。

如果测量显示单会话或单 reactor TLS 成为瓶颈，可增加固定数量 K 条 lane。相同 `(source domain, sender ActorID, target domain, target ActorID)` 的有序信号固定在一条 lane；控制信号要沿相同顺序域，失败时不把未交付消息迁移到另一 lane 重放。K 的扩展必须先补充协议与故障测试。

### 9.3 优化顺序

1. 去掉中心业务 relay，建立真正多 worker 并行。
2. 把 link、proxy、export、watch、pending 的热路径线性扫描改成有界 hash 索引；按 domain/session 建清理链表。
3. 将 `hostnet.c` 当前 `poll` 全表扫描换成 reactor 的 epoll/kqueue，保留简单后端供测试；初期用 level-triggered 减少漏唤醒风险。
4. 使用发送 buffer 的 head offset 或 iovec，替代 partial write 后对整段队列 `memmove`。
5. syscall batching、批量 inbox drain、buffer pool；分别测量每帧分配数与复制字节。
6. 有证据后才加多 lane、共享不可变大 buffer、宽 PID/Ref profile 或稀疏连接。

TLS/MAC、value codec、Actor 执行分别计时。reactor 独占 TLS；Actor term codec 在目标 worker，避免单 reactor 做所有语义解码成为新中心。控制器不经过业务 payload。

## 10. API 与配置草案

以下均为拟议接口/参数，不代表当前版本可以执行。

```go
// gogo/node：单 domain 或由 server runtime 提供 domain 上下文。
type PeerOptions struct {
    Name        string
    Cluster     string
    Listen      string
    Advertise   string
    Seeds       []string
    IdentityFile string
    SecurityProfile string
    TimeoutMs   int
    Bootstrap   bool
}

func StartPeer(opts PeerOptions) error
func JoinPeer(addr string, timeoutMs int) error
func LeavePeer(timeoutMs int) error
```

`StartPeer` 初始化监听和身份。普通 join 在期限内至少完成一个 seed 的认证与同步才成功；bootstrap 可独立启动。后续全互联异步形成，返回成功不是“所有已知成员都 ready”。失败要撤销部分初始化或给出可检查状态，不能留下下一次调用只能 Busy 的半启动实例。

多分片服务器由 host runtime 统一配置 PeerOptions；各 VM 的 node agent 使用提供的 context，不各自创建重复 listener。已有 `node.Listen/Connect` 保持 legacy 模式，与 peer 模式的混用返回明确错误。

建议新增 `PeerStatus` / `Peers` / `Domains`，区分 known、dialing、ready、degraded、unreachable、conflict；旧 `node.Nodes()` 在 peer 模式只列出当前 domain 可以路由的名称。新增事件携带实例 ID、domain 和 session generation，避免两个同名重启事件无法区分。

建议 host 启动参数：

```text
--runtime=server
--workers=8
--io-threads=2
--blocking-threads=4
--peer-listen=0.0.0.0:4371
--peer-advertise=10.0.0.12:4371
--peer-seed=10.0.0.10:4371
--peer-seed=10.0.0.11:4371
--peer-security=<配置文件或命名 profile>
--runtime-config=<各 domain 入口、内存与队列预算>
```

这些参数属于 host runtime，不强行扩充 MCU 的 `node.Options`。`proxy_capacity`、`watch_capacity`、`pending_capacity`、`peer_limit`、`domain_limit` 独立配置；内存预算同时受进程上限约束。

## 11. 分区、恢复与应用一致性

| 场景 | 底层行为 | 应用注意点 |
|---|---|---|
| seed 退出 | 已建立的其他 peer 连接继续工作 | 加入时尝试其他 seed |
| A–B 连接断，A–C/B–C 正常 | 只终止 A–B 会话的远程关系 | 第一版不自动经 C 绕路 |
| B 进程重启，同名同 IP | 新 PeerBoot，所有旧 PID 不可指向新 Actor | 重新 lookup 并建立监控 |
| B 的一个 domain 重启 | 新 DomainBoot，其他 domain 保持 | 精确重建该 domain 的关系 |
| 业务 Call 超时后对端仍执行完 | 丢弃无法匹配的迟到 reply | 使用幂等键或查询结果，不盲重试副作用 |
| 网络分成两组 | 两侧内部继续运行，各自记录不可达 | 不自动授予“全局唯一 leader”资格 |
| 网络恢复 | 新会话重新 ready，不重放旧流量 | 显式协调业务状态 |
| 一个 worker 长时间阻塞 | domain degraded，入口限流 | 无法用额外 reactor 线程解决 Actor 不被调度 |
| 多个 worker OOM 或进程 C 崩溃 | 进程可能整体退出 | 分片隔离不是进程隔离，需要多进程副本 |

`NoConnection` 表示无法继续通信，不是目标 Actor 确认死亡，也不是业务执行失败的证明。需要全局唯一 actor、订单主节点、设备唯一控制权时，使用共识或外部 lease，并在实际写入资源端验证 fencing token。gossip、名字注册、取最小 PeerID 都不足以替代这个机制。

Actor 位置暂不透明迁移：本地 supervisor 可以在本 domain 重启服务；另一台服务器可以显式创建新实例，但旧 PID 保持失效。负载均衡可以先由 factory/router actor 在业务层完成。

## 12. 与设备及旧协议共存

| 级别 | 支持内容 | 交付阶段 |
|---|---|---|
| L0 | 原 v1 星型独立运行；peer server 使用独立端口/进程 | 首版 |
| L1 | 应用级 gateway 接受设备请求，再调用 peer 服务；业务 payload 与身份显式转换 | 可在基础 peer 后完成 |
| L2 | 设备 PID、Ref、Monitor、Link 在 mesh 中透明通行 | 独立后续项目 |

L2 不能只转发帧头。v1 PID/Ref 是星型内的 16 位节点号，必须逐值转换嵌套 PID/Ref、REPLY、watch、export 权限；每个 legacy 星型域需要独立 namespace。网关替设备说话还必须有明确的角色授权，不能让任何 peer 设置“relay=true”冒充所有设备。

首版不支持一个 legacy 设备同时连两个 gateway。设备切换 gateway 时建立新实例，旧 PID 失效；设备逻辑身份与连接实例分开。自动无损网关切换需要所有权与 fencing，不能靠发现协议保证。

保持 MCU 原有构建默认值、v1 wire、port pump 和代码体积要求。服务器 reactor、pthread、宽引用和 TLS server 依赖应被 build profile 隔离；用 MCU 编译与 size gate 证明不引入隐性成本。

## 13. 容量与性能验证

### 13.1 连接预算

一条双向连接/服务器对，S 台服务器：

| S | 每服务器连接 | 集群连接总数 S(S−1)/2 |
|---:|---:|---:|
| 8 | 7 | 28 |
| 32 | 31 | 496 |
| 64 | 63 | 2016 |
| 256 | 255 | 32640 |
| 1024 | 1023 | 523776 |

多 worker 版本保持这个物理连接量级。每台 peer 的活动逻辑 channel 数最多随 domain 对数增长，因此 channel 表也必须按需创建并设上限，不能因为 socket 少就忽略 `W²` 状态。

小消息 RPC 的 star 路径为 `A -> hub -> B`，peer 路径为 `A -> B`；可减少中间转发与一跳，但不能据此宣布延迟减半。NIC、TLS、排队和 scheduler 才决定实测值。

### 13.2 benchmark 矩阵

| 维度 | 必测点 |
|---|---|
| 拓扑 | 当前 star、单线程 direct peer、多进程 peer、多线程 sharded peer |
| 执行并行 | worker=1/2/4/8/16，固定及独立配置 reactor 数 |
| Actor 分布 | 均匀 CPU 任务、单热点 Actor、倾斜 80/20、多 sleeper/timer |
| 数据路径 | 同 VM、跨 VM 内存通道、同机跨进程、跨主机直连 |
| 消息 | 64 B、256 B、1 KiB、接近 frame 上限；Send 与 Call 分开 |
| 连接 | 2/8/32/64 台进程，256 台压力点；不能都用同机结果代替网络测试 |
| 安全与复用 | TLS 开启；1 lane；后续多 lane；不同 domain 并发 |
| 异常 | 慢读、丢包/黑洞、CPU 限流、worker stall、OOM、重连风暴 |

记录 messages/s、有效业务吞吐、RPC p50/p95/p99/p99.9、timeout/drop、每线程 CPU、run queue wait、inbox latency、poll wakeups、bytes copied/message、allocations/message、RSS 峰值与队列水位。

负载生成器使用固定到达率加并发上限，记录未成功请求，避免只统计成功请求掩盖过载；另做闭环吞吐测试。明确硬件、CPU 配额、网络、编译参数、预热、样本时长和重复次数。

CPU 并行效率计算 `E(N)=throughput(N)/(N*throughput(1))`。建议以无共享热点的 CPU 负载在 8 workers 达到至少 5 倍单 worker 作为初始工程目标，必须实测验证；不把该目标套到单 Actor 或单 socket 的顺序负载。

稳定性目标：24 小时混合负载中内存有界、无队列持续增长、无重复终止通知；断链通知与重连时间在配置 deadline 加可测调度延迟内完成。高 churn 测试需要覆盖 origin handle 与 generation 耗尽，不能只跑短时 happy path。

## 14. 测试与验收

### 14.1 协议与多节点

- A/B/C 三节点建立全互联，A–C 业务不经过 B；关闭 seed 后其余连接正常。
- 同时启动、重复拨号、READY 丢失、半握手断连，不形成双 ACTIVE 数据流。
- 不同 cluster/token/certificate、PeerID 冲突、旧 Boot、伪造 src、重放 seq 被拒绝。
- PID 在 A→B→C 转发后仍可使用；回到 A 时还原本地身份；嵌套 Ref 不因不同本地 handle 而改变逻辑来源。
- 对端重启/分片重启/普通重连之后，旧 PID、reply、DOWN/EXIT、旧 socket 回调都不能作用于新实例。
- 精确验证 Call、Monitor、Link、Unlink、Demonitor、Kill、door 与 export 边界。
- A–B 断链只影响相关会话；最后一个 peer 断开后本地节点身份与服务仍存在。
- 候选摘要乱序、分页丢失、旧 leave、第三方误报，不导致健康直连被强制删除。
- 注入序号边界、proxy generation 回绕、ActorID/Ref serial 上限与历史 origin 表耗尽。

### 14.2 线程与生命周期

- ThreadSanitizer 覆盖 worker、reactor、blocking pool 与并发 shutdown；ASan/UBSan 覆盖解析、引用释放与迟到完成事件。
- 强制切换发生在队列发布前后、worker 入睡前后、quota 预留/归还、session 失效与发送交错处。
- 多 producer 高压下同一发送者顺序保持；不同发送者不要求全局顺序。
- GC 与跨分片发送并发，buffer 不引用源 Actor 堆；Bytes handle 不跨 VM。
- worker 已停、reactor 尚有事件；fd 数字被系统复用；domain 编号被复用；全部按 generation 过滤。
- queue full、buffer 分配失败、partial write 后无法继续、TLS 失败：无半帧后续数据、无假活会话。
- 一个 worker CPU 密集或被阻塞，其他 worker 的 timer 与 I/O 继续推进；传输心跳不能掩盖该 domain 停滞。
- 同进程多个 Vm 启停，hostnet、配置、日志、模块热加载和其他 host driver 不相互串状态。
- shutdown 中持续投递、取消阻塞任务、释放 poster：不能 use-after-free、丢失最终引用或无限等待。

### 14.3 复用现有回归

继续运行已有 star、lost server、restart、codec、malformed frames、handshake cap、MCU pump 与 P1 故障注入。现有 `make test-dist-c`、`make test-dist-san`、Go `tests/dist` 与 MCU 构建是基线；新增 peer/thread 测试使用独立目标，避免把 v1 测试改写成只覆盖 v2。

验证要求包括：每一次 ACCEPTED frame 最终有成功释放或明确失败释放；每一个 pending call/watch 最终仅完成一次；队列满时控制终止仍推进；没有对已销毁 VM 的访问。

## 15. 实施拆分与依赖

| 阶段 | 交付内容 | 退出条件 |
|---|---|---|
| P0：现状基线 | 固化 P1 验收、CPU/codec/I/O benchmark、资源计数 | 清楚当前瓶颈，v1 故障契约稳定 |
| P1：独立身份与协议原型 | v2 identity、domain 预留、64 位 seq、完整 PID/Ref codec、静态 3 节点直连 | 无中心分配 ID，核心远程操作与旧引用隔离通过 |
| P2：生产 peer 基础 | 多 seed、认证/TLS、排重、快照、心跳、故障清理、独立容量配置 | 8–64 peer 行为与异常测试通过 |
| R1：host 所有权重构 | hostnet 实例化、异步 transport、可靠 inbox/关闭、单 VM + reactor | 无跨线程 VM 访问，TSan 通过；仅宣称 I/O 分离 |
| R2：多线程 VM 分片 | N worker、domain 生命周期、进程内消息、显式启动/放置、连接复用与 credit | 多核 benchmark 与跨 domain 顺序/背压通过 |
| R3：服务器优化 | hash 索引、epoll/kqueue、batching、buffer pool、阻塞调用适配 | 代表性负载收益可复现，无 v1/MCU 回归 |
| E1：按需求扩容 | 宽 PID/Ref、稀疏 peer、多 lane、不可变大 buffer | 由容量或 profile 证据触发；超出紧凑 profile 预算时，宽引用是上线前置条件 |
| E2：更强能力 | 设备透明桥接、显式业务状态迁移 | 各自独立协议、正确性证明与验收；共享 VM work stealing 不在当前计划 |

P1/P2 可先在单线程 host 实现，R1 可先用已有 v1/测试 transport 验证线程边界；R2 同时依赖 peer 协议中的 domain 身份与 R1 的所有权契约。代码交付按可回退阶段进行，不要求一次改完网络和调度器。

实施估计应在 P0 后按现有测试覆盖与 TLS 选型细化。这里不把“增加几个 pthread”估成完整功能，也不在未做原型时承诺线性扩展或固定完成日期。

### 15.1 预期文件与模块边界

| 文件/目录 | 计划责任 |
|---|---|
| `lib/node/node.gg` / `link.gg` | 保持 legacy API；peer facade、domain door 与新事件使用独立实现文件 |
| `lib/node/peer.gg`、`membership.gg`（拟新增） | peer 控制 API、成员快照与名称解析；避免每分片复制整个控制器 |
| `runtime/dist/` | 分离 identity、codec、session/route、proxy/export/watch/call；保留 v1 codec |
| `runtime/server/`（拟新增） | 进程级 peer controller、worker/domain 管理、inbox、预算、in-memory transport |
| `platform/unix/hostnet.c` | 去进程全局可变状态；legacy 单线程后端与 server adapter 边界 |
| `platform/unix/reactor*.c`（拟新增） | reactor ownership、epoll/kqueue、TLS、fd/连接 generation |
| `runtime/vm/interp.c` / `host.h` | 有限 step budget、owner thread 断言、安全点交付；保持 MCU 路径 |
| `runtime/embed/inbox.c` / `poster.c` | 复用发布/关闭协议，必要时抽共享 host 队列组件；不改变现有 API 的线程承诺 |
| `runtime/vm/term.h` / `heap.c` / `msg.c` / `signals.c` | 宽引用 profile 才扩展对象；完整审计，不只改网络头 |
| `runtime/board/params.*` / `Makefile` | server profile、独立容量、feature/ABI 检查、sanitizer 目标 |
| `tests/dist`、`runtime/dist/test`、新 server tests | v1/v2、多实例、并发、故障、性能基线 |

### 15.2 可回退与版本策略

保留 legacy 可执行模式与配置；新 peer 使用不同监听端口。滚动升级前确认双方能力交集，所有改动中分别标记 wire version、bytecode feature、embedding ABI。新 runtime 支持旧 v1 的能力不代表 v1 节点能透明加入 v2 mesh。

遇到运行时问题可停止新入口、等待有界 drain、终止旧 session 后切回单 worker 或多进程部署。不能承诺回退时未完成 Call 无损；通过应用幂等或状态恢复处理。

## 16. 关键设计决定

1. 对等的是服务器进程；VM 分片不是额外的物理网络节点。
2. 初期全互联，业务直连；seed 只引导发现。
3. 固定分片是长期架构：每个 worker 独占 VM；创建时可优化放置，I/O 布局可替换，不计划共享 VM Actor work stealing。
4. 独立 Peer/Domain 启动实例，线上 ActorID 不复用；连接失效不等于进程确认死亡。
5. 不透明重放、不静默切路、不复活旧 watch；保持可解释的 at-most-once。
6. 所有跨线程数据都有 owner、generation、容量与销毁协议；不把现有 evq 当 MPSC 网络通道。
7. 紧凑 PID/Ref 只是有界兼容 profile；超过边界时明确升级表示，不靠扩表假装支持。
8. MCU 继续保留轻量星型；透明跨协议桥接与强一致业务所有权单独设计。

调研产出是代码分析与设计，不是实现或性能验收报告。本文没有重新运行分布式端到端测试、线程测试或多机 benchmark；涉及吞吐与规模的数字均已区分为现有测试配置、公式估算或待验证目标。
