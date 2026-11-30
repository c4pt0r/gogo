# Domain 名称解析与业务 readiness

工作包 08/10 的基础接口：认证直连的 peer 名称、明确 domain 的 door 解析、
显式业务 readiness，以及有界的 peer/domain 状态查询。Actor 服务名注册、
`node.Register/Whereis` 的 peer 模式适配和 factory 放置继续实现，不由此项替代。

## 对外接口

在 peer 配置中设置 `peer-name=worker-a`；静态 HMAC、静态 mTLS 和动态发现均可用。
名称为空表示不参与按名查找，否则为 1..31 个 ASCII 字节，首字符是字母/数字，
后续另允许 `-_.`；进程内不可改名。名称没有认证凭据的地位，不是全局唯一声明。

```go
// gogo/peer，wide image
func Resolve(name string, domain uint32, timeoutMs int) (actor.PID, error)
func ResolveReady(name string, domain uint32, timeoutMs int) (actor.PID, error)
func WaitReady(peerID string, domain uint32, timeoutMs int) (actor.PID, error)
func SetReady(ready bool) error
func Status(peerID string, domain uint32) (DomainStatus, error)
func Peers(cursor, limit int) ([]PeerStatus, int, error)
func Domains(cursor, limit int) ([]DomainStatus, int, error)
```

`Resolve("worker-a", 2, 1000)` 只解析明确的 `/2`；没有隐式 `/0` 或任意分片选择。
返回当前实例的 domain door，可按应用协议 Call 得到服务 PID。`peer.Door` 保持原有
按 PeerID 查找的行为。传输已连接与 door 已上线，不自动将业务设置为 ready。

`SetReady(true)` 由应用在初始化完成后调用；本地状态接受后返回，远端异步观察。
任何本 domain Actor 都可设置此标志，应用负责协调；domain 新 boot 的状态总是 false。
快速多次修改可在 I/O pass 中合并，不承诺逐次事件投递。`ResolveReady` 和 `WaitReady`
等候业务 ready；后者显式指定 PeerID。查找期限为 1..60000 ms，且各次宿主查询共享
该绝对期限。已知路由但未 ready 在期限结束返回 `errors.Busy`；没有路由返回
`errors.NoConnection`，宿主查询本身超时返回 `errors.Timeout`。

清除 ready 是业务状态声明，不撤销已经签发的 PID、不拒绝普通 Send/Call，也不取消
已开始的工作。服务自身需关闭业务接入；ready 不表示健康探测、共识、主节点权限或执行 ACK。

## 冲突与观测

按名解析在 bridge 锁内检查所有已发布名称的 active peer 实例，加上本进程：
同名对应不同 PeerID/PeerBoot 时立即返回 `errors.Exists`，不选择赢家、不关闭连接。
即使只有其中一个实例存在被请求的 domain，也仍报告冲突。显式 PeerID 可继续访问。
peer 曾发布名称后，即使其全部 domain 下线，名称仍保留到 peer session 终止；
不能因没有可路由 domain 而把一个冲突误判为唯一。断链/LEAVE 后观察到冲突消失。

`PeerStatus` 包含 PeerID、PeerBoot、Name、Local，供冲突诊断；包含本进程和已直接
认证且发布过名称的 peers，不包含纯 gossip 候选。`DomainStatus` 另含完整 `uint32`
Domain、`uint64` DomainBoot、Ready 和 Known；只列出当前可路由 domain。
Known=false 表示已有 DOMAIN_UP、尚未收到首个 owner status。未命名 peer 的 Name 为空。
这些身份字段可区分重启实例，不能跨 PeerBoot 按 DomainBoot 大小推断新旧。

列表从 cursor=0 开始，每页 limit 为 1..64，next=-1 表示结束；页内/页间是逐项
活跃观察，不是全局原子快照。并发上下线可能造成缺项或重复；需要作名称选择时调用
Resolve，而不是从列表自行选择第一个同名条目。C 宿主对应接口是
`server_runtime_peer_domain_next`、`server_runtime_peer_name_next` 和
`server_runtime_peer_resolve`，输出由调用者持有，失败不修改有效结果。

## Wire 与线程边界

worker server 必须协商 `DOMAIN_STATUS=512`，旧 peer 缺少能力时握手拒绝。
新增 type 24 `DOMAIN_STATUS`，四个 header domain 字段全为零；payload 固定 48 bytes：

| 偏移 | 字节 | 内容 |
|---|---:|---|
| 0 | 4 | DomainID，u32 LE |
| 4 | 8 | 非零 DomainBoot，u64 LE |
| 12 | 1 | 业务 ready，0/1 |
| 13 | 3 | 保留，全零 |
| 16 | 32 | 以 NUL 结束并补零的 peer 名称 |

PeerID/PeerBoot 来自认证 session。DOMAIN_STATUS 只能更新已上线的精确 domain 实例，
不能创建路由、恢复旧 boot 或修改同一进程的名称。重连在 DOMAIN_UP 后重新发布现值；
旧 domain boot 更新返回 STALE。不同 domain 的 ready 独立。状态使用同一有序传输
和有界控制队列；入队失败遵循现有精确 session 失败语义，重连后重新发布当前状态。

I/O owner 维护 mux 元数据，只向 bridge 复制宿主结构。worker 发起 SetReady 时写入
锁保护的宿主状态并唤醒 I/O；语言值始终在自己的 VM owner 上构造。查询端使用短寿命
helper Actor 隔离 port 回复，不污染调用者邮箱。消息大小固定有界，无新线程或后台 VM 访问。

名称表按 max-peers 预分配，domain 元数据附着于已有有界槽位，不新建无界注册表。
活跃结果最多 max-peers+1 个 peer、max-peers*32+本地分片数个 domain；同进程查询
直接读取宿主状态，不经过 TCP。分页只限制单次结果存储，不代表性能优化已验收。

## 基本证据

`GOTOOLCHAIN=go1.27.1`：

- `make test-peer-worker`：10 组。新增名称/Ready/分页、domain 重启 ready 重置、
  同名 peer 保持连接及 domain 全下线仍冲突、LEAVE 清除冲突、完整 UINT32_MAX domain 查询。
- `make test-peer-mux`：29 组。两个 poll backend 验证初始未知状态、按序更新、重连
  重发当前值、domain 重启清除旧状态、旧 boot 不更新、进程内名称不可改。
- `make test-peer-server test-peer-server-tls`：普通 5 / TLS-enabled 8 个 Go 顶层测试，
  新增 HMAC/mTLS 两进程两 domain 的名称解析和 readiness；原发现与 Actor 回归通过。
- `make test-peer-host test-peer-c`：配置 9+2、协议 9 组；静态 peer-name 已允许。
- `make test-server-workers`：原 compact/v1 worker 7 组及 Go 进程/CLI 回归通过。

扩展异常、sanitizer/fuzz、性能和稳定性测试按当前优先级后补。完整候选/重复身份诊断、
事件订阅、Actor 名称目录、factory、统一进程预算与 blocking pool 仍按原计划继续。
