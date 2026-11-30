# Peer Actor 服务名称目录

2026-11-29，工作包 10 的服务查询切片。固定 VM 分片、现有 Actor 消息/能力规则保持；
提供 `gogo/peer` API；后续接入的 `gogo/node` wide facade 使用同一目录，
见 [node 适配契约](2026-11-29-node-peer-facade.md)。

## API 与语义

```go
peer.Register("echo", actor.Self())
p, err := peer.Whereis(remoteID, 2, "echo", 1000)
p, err = peer.WhereisName("compute-b", 2, "echo", 1000)
err = peer.Unregister("echo")
```

- Register 只接受当前 VM 存活 Actor 的完整 PID，不能注册其他 domain/peer 的
  PID、port PID 或 NoPID。名称为 1..128 字节，允许任意字节，按长度比较。
- 每 VM 最多 256 项；已占用的存活名称返回 Exists，表满返回 TooMany。
  名称不随注册者退出而消失，绑定目标退出后在下次表操作时回收。
- 任一本地 Actor 可 Unregister，名称不存在返回 NotFound。移除发现入口不会
  撤销已经发出的 PID；旧调用方仍可访问目标，直到目标 Actor 退出。
- Whereis 明确使用 PeerID + uint32 DomainID；WhereisName 使用已认证 peer 名称
  + DomainID，同名 peer 实例冲突返回 Exists，不自动选取。查找总期限 1..60000 ms。
  有目录而名称不存在立即返回 NotFound；目录尚未发布时在期限内等待。
- 只有目录只读查询遇到目录 Actor 已退出的 NoProc 才重查；业务 Call/Send 不重放。
  NoConnection 和调用 Timeout 保持现有语义。返回 PID 标识精确 Actor 实例，不保证
  返回时仍存活，也不代表业务 Ready。注册/注销的响应若超时或接收者退出，
  不保证变更未发生；库不自动重放这些变更。
- actor.Register 的私有名称表完全独立；不通过前缀筛选、复制私有表或远端猜名访问。
  注册不改变 SetReady；应用仍自己控制初始化和停止业务准入。

## 所有权、目录与完整身份

每个 VM 的 endpoint 持有独立的固定 ServiceEntry 表，只有 VM owner 访问。
首次注册通过 va_alloc 分配，计入 VM 额度；Linux 64-bit 上 256 × 144 B = 36 KiB。
表项保存长度、128 字节名称和完整 u64 ActorID，结合当前精确 domain 实例验证存活；
不保存可回绕的 compact PID。当前实现每次操作扫描最多 256 项并清理死亡项。
VM detach 在销毁 VM 前释放表；新 DomainBoot 不继承名称。

Register 首次需要目录时启动私有 supervisor 和公共 query Actor。query Actor
持有长生命周期 peer port，通过本地 directory-bind 命令绑定自己。宿主先发布其
正常 export capability，再向 I/O owner 发布完整 ActorID；主 Actor 的 door ID 0
仍由应用处理，不被库占用。多个本地启动者通过 owner 上的 bind 竞争选出一个，
失败者退出。supervisor 使用 Monitor/Link，捕获子 Actor 的退出并尝试重建。
目录重建保留 VM 内名称表；VM 重建清空。重建遇到资源不足/宿主关闭会退出，后续
本地 Register 可再次尝试启动，不承诺资源不足期间的可用性。

端口 close/handoff 只在该 Port 仍是当前绑定时清除目录；旧 Actor 的迟到关闭不能
清除新目录。目录端口不可在 peer codec 中传递。Register/Unregister 的权威来自
实际本地 port owner，不来自用户可构造的 Request.From。宿主以保留 Request 的
From 字段承载注册目标 PID，此字段仅为数据；服务查询端点只接受字符串名称。

目录先从本地 host port 读取目标 PID，再通过正常 actor.Reply 回答，这一步遵守
原 codec 的 export、事务准入与传输额度规则。公共查询 Actor 只导出返回的目标，
不把 supervisor 或私有名称表暴露给远端。已导出的目录 PID 与其他公开 PID 一样
可被 Monitor/Kill，重建后使用新代次；私有 supervisor 的 PID 不通过该协议发出。
临时 helper 隔离 host-port 回复，不消费业务调用者邮箱中的无关消息。

## 控制协议

新增 `DIRECTORY=1024` 能力和 type 25 帧。worker server 必需协商该能力；旧版本
明确握手失败。payload 固定 20 字节：

| 偏移 | 内容 |
|---|---|
| 0 | DomainID，u32 LE |
| 4 | DomainBoot，u64 LE，非零 |
| 12 | 查询 ActorID，u64 LE；0 表示撤销目录 |

四个 frame header domain 字段为零。来源 PeerID/PeerBoot 来自认证 session；
接收端只更新已经宣告、boot 完全匹配的 domain，不通过目录公告创建路由。
目录信息独立于 DOMAIN_STATUS，不能据此设置 Known/Ready 或覆盖 peer 名称。
重连重发当前目录；domain down/up 后从无目录开始。I/O owner 只处理原生整数，
语言值和消息仍由所属 VM 构造。rapid bind/unbind 可以在 I/O 快照间合并。

每 domain 的唯一目录 ActorID 属于直接连接元数据。**服务名称列表不进入 gossip**；
远程查名仍是发往目标 VM 的正常 Actor Call，同进程查名使用既有内存通道。
C `ServerPeerDomainInfo.directory` 暴露当前 ActorID（0 表示无目录），和同条
`identity` 一起才构成完整地址；不是跨 VM 的原生对象指针。

## 基本验证与后续

测试程序走真实编译器和 wide VM，验证跨进程与同进程 domain 的注册/查询/Call、
PeerID/peer-name 两种寻址、私有名称隔离、只读目录拒绝变更、名称冲突、独立 Ready、
注销后已有 PID 继续工作、目标退出后名称回收、目录重建后保留名称、VM 重启清空目录、
128 字节含 NUL 名称、256 项容量与复用、主 Actor 服务以及两个 Actor 同时首次注册。mux 基本测试验证完整 u64 ActorID、撤销、
重连重发、旧 DomainBoot 失效，以及目录更新独立于状态公告。

实际执行结果记录在[开发进度](2026-11-29-peer-runtime-plan.md)。扩展错误注入、并发
启动压力、资源耗尽恢复、长稳和性能测试按用户顺序后补。当前线性表扫描、每次查询
的 helper/Call，以及单个目录 Actor 的串行处理都是明确成本；后续依据 profile 优化，
不宣称已经达到高吞吐目录性能。node 事件订阅、factory 放置、统一预算、阻塞池和
应用生命周期仍属于未完成计划。
