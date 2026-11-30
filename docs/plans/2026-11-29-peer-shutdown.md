# Peer owner LEAVE 与有界传输退出

实现范围：固定分片 `gogopeer` / `gogopeer-tls` 的进程 stop、join、SIGINT/SIGTERM。
这是工作包 08 的传输生命周期；工作包 10 的业务 readiness、停服协议和应用恢复仍待实现。

## 生命周期

1. controller 在停止 VM 前关闭 bridge 新发送准入，冻结当时在线的 DomainBoot，
   只设置一次单调时钟绝对期限。已经 reserve、尚未 publish 的发送取消；已经
   publish 的远端发送仍保留原实例、session 和宿主存储额度。
2. I/O owner 关闭 listener，取消尚未 active 的连接、join/discovery，停止拨号、
   gossip 和反熵；已有连接继续排空。VM 正常停止并释放本地/RX 数据，停止新的
   inbound credit，取消未消费的 ingress reservation。此前 outgoing 的 GRANT
   即使在源 VM detach 后仍能用于冻结实例；不发送过早的 DOMAIN_DOWN。
3. process TX 的预留、排队及已脱队暂存 buffer 全部释放后，向每条活跃连接排入
   一帧 LEAVE。它使用控制流预留，遵守已有帧顺序；FULL/NOMEM/BUSY 时等待原
   session 的空间，不提前消耗序号。随后封住后续 Actor、credit、成员和心跳发送。
4. 保持连接可读，等待接收端处理 LEAVE 后关闭连接，或收到其他终止事件；不能
   写完后立即 close，否则接收端的 terminal-first 处理可能将 LEAVE 与 EOF 一起丢弃。
   所有 active session 已终止且本地网络 TX 存储释放后，报告 `drain_done=1`。
5. 期限到达仍未完成则报告 `drain_timeout=1`，立即 fence/关闭连接，释放暂存和
   尚未发出的宿主数据；不跨新 session 重试。worker join 后释放 VM/队列/身份锁。

配置 `drain-ms=1000`，文本允许 1..60000 ms；C 配置中的 0 选择默认 1000 ms。
重复 stop/free 不延长期限。`server_runtime_stop` 仍只发布状态并唤醒 owner；
controller 的 `server_runtime_join` 在全进程 stop 后等待 worker 和 peer I/O owner。
单 domain stop/restart 保留原行为，不离开整个 peer。

## Wire 与实例权限

- `LEAVE=256` 为必需协商能力（worker server）；旧版本缺少能力时握手明确拒绝。
  通用 network 默认提供该能力，调用方可以自行设置 required。
- 帧 type 22，四个 header domain 字段全为 0；payload 恰为 40 bytes：
  `PeerID[16] | PeerBoot[16] | revision:u64 LE`，revision 非零。
- PeerID/PeerBoot 必须完全等于该认证 session 的远端。静态模式 revision 为 1；
  动态模式使用本地 owner revision 加 1，最大值不回绕。不接受第三方代退或删除另一 boot。
- 接收端先 fence 精确会话、关闭传输、通知 route down 并解除该实例的成员 pin，
  再写 owner tombstone。缺失或未准入的成员记录计为 `leave_unrecorded`；不能因此
  保留已离开的 Actor 路由。记录正常存在时计为 `leave_tombstones`。
- LEAVE 发给当前直连 peers；不转发为第三方删除权威。后续成员快照省略 tombstone，
  快照缺项不表示删除。保留期内旧 relay 记录不能覆盖 tombstone；这不是永久封禁，
  显式静态 peer 仍可重新拨号，新的 PeerBoot 独立参与准入。

## 可观察结果与边界

`server_runtime_peer_drain_stats` 提供 started/done/timed_out、单调绝对 deadline、
到期时未排空的 process TX buffer 数 `unflushed_frames`，以及网络 TX 持有存储
`unflushed_wire_bytes`。后者包含宿主计费开销，不等于应用 payload 字节。
CLI 退出时输出同名字段和 LEAVE 计数；周期 stats 也输出 received/tombstones/unrecorded。
`leave_sent` 只计成功进入传输的帧，`leave_received` 只计验证通过的入站 owner 帧。

完成表示本地传输流程已结束，不是业务执行、持久化或交付 ACK。连接也可能因故障
终止，双端同时停服也可能丢弃未消费 RX/本地消息；未返回的 Call 结果仍不确定。
LEAVE 是 best effort，有界 drain 到期时不保证已发送它，更不保证所有 peer 观察到它。
应用需先结束接入和业务请求、等待自身确认，再停止 runtime；幂等键和恢复策略由应用定义。

期限约束 I/O owner 的传输排空；VM owner 仍是协作式停止，不能中断一个永不返回的
native 回调。`write` 等宿主回调必须及时返回。此能力不承诺整个进程的强制退出上界。

## 基本验证

使用 `GOTOOLCHAIN=go1.27.1`：

- `make test-peer-host`：drain 默认值、显式值、范围和重复项校验，原 9+2 组通过。
- `make test-peer-network`：11 组；两个 poll backend 验证最后的数据先于 LEAVE、
  只发送一次 LEAVE、封住后续发送、接收端终止正确 session、TX 存储释放。
- `make test-peer-worker`：7 组；暂停消费者制造正常 credit 等待，stop 后恢复消费，
  已接受发送排空并观察 LEAVE；保留暂停则按 200 ms 期限收尾、释放全部队列，
  重复 stop 不延长期限。原消息、watch、重启、本地直达回归通过。
- `make test-peer-server test-peer-server-tls`：普通 4 / TLS-enabled 7 个 Go 顶层测试；
  HMAC/mTLS SIGTERM 排空及对端 LEAVE 观测；动态发现单 seed/多 seed 场景中 seed
  离开后两叶节点均记录 owner tombstone，叶节点直连保留。
- `make test-peer-c test-peer-mux test-peer-members`：协议 9、mux 27、成员核心 12 组通过。
- `make test-server-workers`：原 compact/v1 worker 7 组及 Go CLI 集成测试通过。

按当前优先级，扩展异常、sanitizer/fuzz、跨物理主机、性能和长时间稳定性验收后补。
