# 固定分片的 factory 放置

2026-11-29，工作包 10 的 factory 切片。`actor.Spawn` 仍在当前 VM；跨 domain
创建通过目标域的公共 factory Actor，由目标线程执行本地 SpawnLink。

## 入口与创建契约

```go
factory, err := peer.StartFactory("workers", []peer.FactoryEntry{
    {Name: "app/worker-v1", Run: worker}, // worker 的签名是 func(any)
}, peer.FactoryOptions{Capacity: 256})

choice, err := peer.ChooseFactory(targets, "workers", "app/worker-v1",
    peer.Placement{Key: "tenant/17", RequireReady: true}, 3000)
created, err := peer.Create(choice, argument, 1000)
```

每个候选 `FactoryTarget` 明确指定持久 PeerID 和完整 uint32 DomainID。服务名通过
现有每 domain 目录解析，factory PID 固定完整 peer/domain/Actor 实例。不同域可
部署不同入口集合。入口名由应用定义，可以使用 `module/entry-version` 约定；
它映射到目标已安装的本地函数，不是远程 module handle、代码上传或任意函数求值。
Run 必须非 nil，代表新 Actor 的主体，不是返回另一个 Actor 的构造函数。

创建只发送入口标识、参数和 Ready 要求。closure 保留在目标 VM；跨域参数仍受
现有 peer codec 限制。同 VM、本进程其他 VM、远端机器使用相同 factory 协议。
新 Actor 使用目标 VM 的默认 Actor 内存上限，所有权终生固定在目标分片。

ChooseFactory 是只读探测，没有创建副作用。Create 只向 choice.PID 发一次请求，
不会重新解析服务名，不会重选目标或重试。选择与创建之间没有保留容量。

| 结果 | 语义 |
|---|---|
| Create 成功 | 目标 Spawn 已成功并返回 PID；不是初始化成功、业务完成或存活保证 |
| 明确的 factory 拒绝 | 返回错误，Creation.Uncertain=false；本次没有创建，例如 Busy、NotFound |
| Call 超时、断链、旧实例失效或回复格式异常 | Uncertain=true；保守认为可能已创建，应用需核对或按自己的幂等协议恢复 |
| Create 参数检查失败 | BadArg、Uncertain=false；尚未发送请求 |

失败不提供透明重放或 exactly-once。同一个 key 的多个 Create 会创建多个 Actor；
key 只是放置提示，不是全局唯一 Actor 或业务去重键。跨域不可编码参数仍遵循
Actor 的 BadMsg 行为，不能承诺全部编码错误都转换为普通 error 返回。

## 三种放置规则

1. `PlaceByKey`（默认）：对 key 与规范化 PeerID/domain 做 rendezvous hash。
   候选顺序不影响结果，peer/domain boot 不进入哈希；eligible 集合改变时可能重映射。
   采用 FNV-1a 后加 avalanche，确定性 uint64 运算，不作密码学用途。
2. `PlaceByLoad`：先选目标 VM 排队待执行 Actor 数更少者，再比较 factory 的
   Active/Capacity；最后用 key 哈希和稳定地址打破平局。
3. Affinity：完整 PeerID/domain 的偏好优先于 key/load。默认软亲和，目标不符合条件
   时允许回落；StrictAffinity 为 true 时只尝试该候选，不回落到其他域。

仅考虑支持该入口、能够响应、容量未满、且满足可选 Ready 要求的 factory。
Ready 仍是应用声明；目标处理 Create 时再次采样，不构成与其他 Actor 的 SetReady
之间的原子停服屏障。选择结果是实时观察，不保证全局最小负载或随后仍有容量。

显式候选最多 64 个，重复地址（含大小写不同的同一 PeerID）返回 BadArg；key 最多
1024 字节，服务和入口名各 1..128 字节。ProbeTimeoutMs 默认 250 ms，单候选查名和
inspect 共用这一预算；总 timeout 为 1..60000 ms。探测串行执行，个别目标失败可跳过，
总期限耗尽则返回 Timeout，不把未完成候选扫描的部分结果宣称为成功。
没有 eligible 候选时返回最后观察到的错误；硬亲和不在候选集合时返回 NotFound。

## 资源、负载和生命周期

factory 最多注册 64 个入口，Capacity 为 1..1024 个直接子 Actor（0 默认 256）。
固定 child 表和监视关系由 factory Actor 计费，factory MaxMemory 默认 1 MiB，可通过
Options.Memory 指定，仍受 VM 总额度限制。邮箱使用正常 Actor 配额，没有额外无限队列。
Alive 子 Actor 通过 Monitor 计数，Down 尚在邮箱时可能保守地计为占用。

SpawnLink 将 child 发布和 link 建立放在同一次 VM 操作中。factory 捕获子 Actor 退出，
一个 child 退出不自动杀掉其他 child；自身退出则传播 link 信号。factory 在启动它的
caller 退出后继续运行。需要立即强制停止 factory 和直接 children 时使用
`actor.Kill(factory, actor.Killed)`；Shutdown 等普通退出信号会被捕获。强制停止会产生
现有 CLI 的 killed 退出日志。服务目录随后清理死亡绑定，可以显式部署新 factory。
这不是业务 drain API，也不管理 child 自行创建的未关联后代或外部副作用。

VM 重启后需要重新部署 factory。旧 choice 不会跟随新目录 PID；过期 Create 返回
失败，不会作用于新实例。factory 分配失败/邮箱过载继续遵循 VM fail-stop，调用方
必须按结果不明处理；统一全进程资源准入与 graceful lifecycle 仍属于后续工作包。

`peer.LocalLoad()` 在当前 VM owner 上读取排队 Actor 数、已分配 Actor 数、VM allocator
使用量及上限和完整 domain 状态。排队数不含当前执行 Actor；Actor 数包括内部 helper。
Memory 不包含整个进程 RSS、I/O queues 或 kernel socket buffers，MemoryLimit=0 表示
VM allocator 没有总上限。远程 FactoryStats.Load.State 的 Local=true 是报告方自身视角。

没有后台线程访问 VM，也没有新增 MCU VM 字段或周期负载广播。读取遍历有界 run queue，
是 O(排队 Actor 数)；每个 inspect/创建通过独立 helper 隔离 native 回复和普通邮箱消息。
这是当前实现成本，缓存/计数器/批量探测等优化留给实测 profile。

FactoryStats 提供 Active、Capacity、Created、Rejected 和 Load。Rejected 只计容量/
Ready 的 Busy 拒绝，其他错误直接返回。正常 compact 镜像调用 StartFactory/
ChooseFactory 返回 Unsupported，不改变原 actor.Spawn 或 v1 node 行为。

## 示例与基本验证

[examples/peer_factory/main.gg](../../examples/peer_factory/main.gg) 在显式配置的每个域
启动 factory，仅对设置 `example.run=true` 的域启动协调者。默认候选为本进程的
domain 1/2，设置 example.target 可增加指定远端的 domain 1/2。

```sh
GOTOOLCHAIN=go1.27.1 go run ./cmd/gogo build -actor-identity wide examples/peer_factory -o build/peer-factory-example.ggb
build/gogopeer --peer-config /absolute/path/peer.conf \
  --domain 1:build/peer-factory-example.ggb --domain 2:build/peer-factory-example.ggb \
  --set 1:example.run=true
```

集成场景覆盖同 VM、本进程其他 VM、远端两个域的部署/创建/RPC，key 与候选顺序，
CPU 忙域的实际 run queue 和负载避让，软/硬亲和、Ready 二次检查、满额拒绝、计数、
caller 退出后 factory 持续运行、子 Actor 回收、factory 及 domain 重建、旧 choice 隔离。
强制终止测试精确核对 factory 和四个 child 的五条 killed 日志，其余异常仍失败。

该切片只做基本功能及相关兼容回归。扩大并发数、容量边界/OOM、超时期间实际执行、
大量候选/冷热负载、TLS 分区、sanitizer 与长稳验证按用户要求留到功能阶段之后。
