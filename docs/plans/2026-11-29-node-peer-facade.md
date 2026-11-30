# node 的 peer facade 与编译时身份模式

2026-11-29，工作包 10 的名称/API 适配。服务数据仍由
[每 domain 服务目录](2026-11-29-peer-services.md) 持有，没有第二套注册表。

## 对外行为

使用 `gogo build -actor-identity wide` 编译后：

| API | Peer 模式行为 |
|---|---|
| `node.Register(name, pid)` | 当前 VM 的 peer.Register；只接受本地存活 Actor，256 项、名称 1..128 字节 |
| `node.Unregister(name)` | 当前 VM 的 peer.Unregister，保留旧 void 签名；需要错误时直接使用 peer API |
| `node.Whereis(target, name, timeoutMs)` | target 必须是 `peer-name/domain` 或 `32-hex-PeerID/domain`；总期限 1..60000 ms |
| `node.Self()` | 配置名称/domain；无名称时 PeerID/domain；无可用 peer context 时空串 |
| `node.Nodes()` | 当前 domain 以外的可路由 domain，包括同进程；无名称或名称冲突时使用 PeerID/domain |
| `node.Listen/ListenOpt/Connect/ConnectOpt` | 返回 Unsupported，连接与监听由 host runtime 配置 |
| `node.Disconnect` | wide 编译时明确拒绝；这是 v1 board→server 连接操作，不能关闭共享 peer transport |
| `node.Subscribe` | 将未来 peer domain 事件投影为 Up/Down；Node 固定为 PeerID/domain，启动失败或事件缺口通过 EventsLost 报告 |

```go
err := node.Register("worker", actor.Self())
p, err := node.Whereis("compute-b/2", "worker", 1000)
v, err := actor.Call(p, "job", 1000)
```

DomainID 解析为完整 uint32，支持 UINT32_MAX；负数、溢出、缺少域或多余路径返回
BadArg。这里不提供裸 peer 名隐式 `/0` 的别名。peer-name 最长 31 字符，32 位组件
按 PeerID 处理，实际合法性仍由 peer API 验证。

同名已认证实例不会被踢掉，使用名称查找返回 Exists。Self 是本进程配置的名称，
不是唯一性保证；需要规避名称冲突可显式使用 PeerID。Nodes 先分页读取 peer 名称
再分页读取 domain，把冲突名称换成显式 ID，但这些读取不是原子快照，后续查询
仍重新检查冲突和路由。Nodes 保留旧返回类型，观察失败也可能返回 nil；需要错误、
完整 PeerBoot/DomainBoot 或有界分页，应使用 peer.Peers/Domains。

Subscribe 使用固定的 PeerID/domain 标签，可能与 Self/Nodes 的名称表示不同。
需要完整实例/session、Ready/目录变化或主动取消时直接使用 peer.Subscribe；
见 [事件交付与缺口契约](2026-11-29-peer-events.md)。它不枚举当前存活 domain。

Register 不设置业务 Ready；Unregister 不撤销已有 PID。默认 compact 编译仍使用
v1 node agent、星型 TCP 协议、旧名称规则和 Subscribe/Disconnect 语义。v1 与 peer
不在同一 VM 混用，不通过运行时配置键切换已编译的身份模式。

## 编译选择与兼容性

新增 `sys.WideIdentity() bool`，编译为当前镜像的固定布尔值，不调用 VM builtin，
不增加 opcode，也不提高 compact 镜像的最低版本。它描述身份模式，不代表 peer
网络已经运行。`if sys.WideIdentity()` 和 `if !sys.WideIdentity()` 的直接条件会
只生成对应分支，仍执行 if initializer。两分支仍经过 Go 类型检查和 gogo 子集检查；
把结果保存到普通变量后仍可使用，但不承诺通过变量传播做分支裁剪。

按需函数可达性和 driver requirements 使用同一条件选择：wide node 不编入 v1
agent/握手实现，compact node 不编入 peer 函数。`RequiresWithOptions` 与编译选项
一致；`Requires` 保留默认 compact 行为。编译过程不改写共享 Program，可以把同一
解析结果依次编译为 compact、wide、compact，最后的 compact 字节应完全一致。

peer 库函数标为 ondemand，peer host port 标为 optional，缺少时由调用返回
Unsupported；仅因为 node 导入 peer 不会给 MCU 镜像增加 peer driver requirement。
新逻辑仍可能增加类型元数据，本次三个样例实测如下（相同编译器基础、编译前后）：

| compact 样例 | 原字节数 | 新字节数 | 增量 |
|---|---:|---:|---:|
| 只使用 node.Self | 30840 | 31004 | 164 |
| 使用 node.Listen | 31112 | 31276 | 164 |
| 使用 node.Register/Whereis | 31948 | 32120 | 172 |

这些是指定样例的镜像大小，不代表所有程序或固件尺寸。没有新增 C VM 内存字段，
本次也没有做吞吐/长稳验收。v1 内部 peer 表类型更名为 starPeer，避免与新导入的
peer 包冲突；这个类型只存在于本地 agent 的表中，不是 v1 线上协议消息。

## 基本验证

- 编译器/CLI 全套通过；新增 profile 条件、否定条件、initializer、按需依赖、
  requirements、复用 Program 不串模式、node 两套实现互斥，以及不支持 API 的
  直接调用/函数值/未选择分支检查。
- 默认与 MCU 配置 C VM 的 identity_profile golden 通过；验证 false、初始化副作用、
  正反分支与普通布尔表达式。wide 值在真实 peer 程序中验证为 true。
- peer worker 13 组通过，包含新 node facade、匿名名称回退，同名冲突、完整 uint32
  DomainID、当前 VM/同进程其他 VM/远端注册查找与 Call、Nodes 和旧模式拒绝。
- 普通/TLS 进程目标分别执行 7/10 个顶层用例，包含 node facade 的 HMAC/mTLS 子场景；
  seed TLS 2 组通过。compact server worker 7 组与 CLI/进程 2 项通过。
- v1 host 的 Star、NoNetwork、NodeHello 通过；MCU 配置的 Star、NoNetwork 通过。

复现：`GOTOOLCHAIN=go1.27.1 make test-peer-worker test-peer-server test-peer-server-tls test-server-workers`；
`GOTOOLCHAIN=go1.27.1 go test ./compiler ./cmd/gogo`。v1/golden 额外用例设置
GOGO_VM/GOGO_VM_MCU 为已构建的对应 C VM，按测试名称执行。

完整 peer 事件订阅已在后续里程碑接通；上述验证数字记录原 facade 提交。
候选/重复身份诊断、factory 放置、统一预算、blocking pool 和
业务生命周期继续开发；扩展异常、资源耗尽、性能与稳定性验证按原计划后补。
