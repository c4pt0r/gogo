# Peer 实例事件与 node 订阅

2026-11-29，工作包 08 的完整实例事件切片。接入已有固定 VM workers、共享 I/O
owner、Ready 和服务目录；不新增网络消息，也不传播单个 Actor 的注册名。

## API 和事件身份

```go
subscription, err := peer.Subscribe()
// 成功后 caller 收到 peer.Event；需要感知 observer 意外退出时 Monitor(subscription)。
peer.Unsubscribe(subscription)
```

Subscribe 的成功响应意味着 native cursor 已安装。它只发送此 cursor 之后的事件，
不枚举已存在的 domain，不补历史事件。每个订阅有独立 observer Actor 和私有 peer
port，observer 的内存上限为 256 KiB；数量仍受 VM 的 Actor、port 和内存额度限制。
caller 退出后 observer 自动退出。Unsubscribe 通过正常 Actor Kill 停止 observer；
邮箱中已入队的事件不会撤回，使用 Subscription PID 区分新旧订阅。

| 字段 | 契约 |
|---|---|
| Subscription | 本地订阅 observer 的完整 PID |
| Sequence | 当前观察进程 boot 内的全局序号；同一有效订阅连续递增，不跨进程比较 |
| Kind | DomainUp、DomainDown、DomainChanged；EventsLost 为订阅终止通知 |
| State | 完整 PeerID、PeerBoot、DomainID、DomainBoot，以及最近观察到的名称、Ready、Local、Known |
| Directory | State 所指精确 domain 中的公共查询 ActorID；0 表示未发布 |
| Session | 远端认证 SessionID 的 32 位十六进制串；本地 domain 事件为空串 |
| Connection / Route | 观察端连接与路由代次；本地 domain 事件为 0 |
| Error | 普通 Up/Changed 为 OK；远端 Down 为 NoConnection、本地 Down 为 Closed；EventsLost 给出订阅错误 |

本地事件描述 VM domain 生命周期，不重复报告每一对本地 VM 的内存 channel。
远端事件描述已认证直连上的 domain 路由，不是候选成员或拨号尝试。
Down 保留该实例最后的状态，因此 Ready 字段仍可能为 true；消费者应先处理 Kind。
当前 Down 的 Error 是上述粗分类，不承诺具体 TLS、socket 或应用退出原因。

Up 可先于首个名称/Ready 公告，Known=false 不等于故障。DomainChanged 在名称/status、
Ready 或公共目录 ActorID 改变时产生；重复写入相同 Ready 不产生事件。进程重启、
domain 重启和 session 更替必须比较完整实例字段，不能只比较名称或 DomainID。
这些是异步观察，消费时可能已过期；不是成员共识、健康保证、业务执行结果或持久化 ACK。

## 有界交付与缺口

bridge 固定持有 512 条 journal，内存为 `512 * sizeof(BridgeEvent)`，不按订阅数
复制 native 队列。记录只含 native 值，没有 VM term、Actor 或 heap 指针。追加与
cursor 读取由现有 bridge mutex 串行化；有订阅者的 VM 通过原有 RX inbox 唤醒。

每个 watch port 只允许一个未完成的 read。等待期间不设轮询 timer；由 VM owner
扫描自己的 ports、构造字符串回复并投递，I/O owner 不触碰 VM。每轮最多完成
64 个等待回复，扫描起点轮转。即时有记录的读取走同一 cursor 校验。close/handoff
同步取消 port 的 watch 状态；domain detach 清理该 VM 的计数，重启后不继承订阅。

当 `head - cursor > 512`，native 返回 Overflow。库发送一个
`Event{Kind: EventsLost, Error: errors.Overflow, Sequence: lastDelivered}` 后退出。
若尚未投递任何事件，Sequence 为订阅安装时的起始 cursor。
不会悄悄跳到最新位置继续。全局序号到达 uint64 上限后不回绕，后续追加置 exhausted，
新/已有订阅显式失败。正常 shutdown/drain 会关闭待处理读取。

此 journal 只限制 native 事件存储，不绕过 Actor 邮箱/内存额度。observer 分配或
入队失败仍遵循 VM 的 OOM 退出规则，无法保证在 OOM 时再发送 EventsLost；需要检测
这种退出的 caller 应 Monitor 返回的订阅 Actor。事件已转入 caller 邮箱后也适用
caller 自己的额度。

收到 EventsLost 后由业务决定重新订阅、查询当前状态或停止服务。应重新订阅再观察
当前状态，但当前 peer.Peers/Domains 分页与事件不是原子快照；不能据此宣称无缝恢复
完整历史。按完整实例核对观察结果，不能重放状态不明的业务请求。

`server_runtime_peer_event_stats` 提供 sequence、capacity、journal_bytes、subscriptions、
lost_reads 和 exhausted。lost_reads 计数 native cursor 读取缺口，不是业务事件数量，
也不统计 Actor OOM。不同订阅可以分别观察到同一次 journal 覆盖。

## node 兼容行为

wide 镜像的 node.Subscribe 使用 peer 事件，保持原 void 签名：

- 将未来 DomainUp/DomainDown 映射为 node.Up/Down，忽略 caller 当前 domain；包含其他本地 domain。
- Node 总是 `PeerID/domain`，即使已配置名称。这样首个 Up 尚无名称、或后来名称冲突，
  都不会改变 Up/Down 配对的字符串。它可能与 node.Self/Nodes 的名称表示不同。
- 不投递 DomainChanged；需要 Ready、目录及完整实例/session 时直接用 peer.Subscribe。
- 启动失败、事件缺口、底层 observer 意外退出通过新增 node.EventsLost{Error} 通知。
  意外退出归类 NoProc；投影 Actor 自身仍受正常 VM 资源约束。
- caller 退出后投影及底层订阅清理；需要主动取消时使用 peer API。

默认 compact 镜像仍选择 v1 node 订阅。wide 的 Subscribe 编译限制已解除；Disconnect
仍为 v1-only，Listen/Connect 仍返回 Unsupported，共享 transport 由 host 控制。

## 基本验证与剩余工作

worker 新增两个集成场景：完整远端 session/连接/路由字段，Ready 和目录 Changed，
远端及本地 domain 重启的新旧 boot，node Up/Down 投影，取消与 caller 退出清理；
暂停一个 VM，由另一个 VM 发布超过 journal 容量的 Ready 变化，验证 peer/node
明确报告 Overflow、订阅退出并可重新订阅。

最终 worker 15 组通过；Events 的 HMAC/mTLS 两个真实进程子场景通过。普通/TLS 进程
回归、编译器/CLI、compact worker 基本回归通过。该里程碑不引入扩展故障矩阵、压测
或长稳验收；并发订阅规模、事件高频变化的成本、跨物理主机和多平台验证按原计划后补。
v1 host 的 Star/NoNetwork/NodeHello、MCU 配置的 Star/NoNetwork，以及 host/MCU
identity_profile golden 也通过。

复现：`GOTOOLCHAIN=go1.27.1 make test-peer-worker test-peer-server test-peer-server-tls test-server-workers`；
`GOTOOLCHAIN=go1.27.1 go test ./compiler ./cmd/gogo`。仍需完成候选/重复身份诊断、
factory 放置、统一预算、blocking pool、应用生命周期和发布验收，完整工作包保持进行中。
