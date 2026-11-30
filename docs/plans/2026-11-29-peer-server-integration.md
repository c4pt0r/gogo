# 静态 peer 与固定 worker 部署闭环

基线：9c9f37c；本轮承接 07 的生产入口接线及 09 的多 domain 连接复用。

## 顺序与验收

1. 新增进程级 peer bridge：唯一 I/O owner 驱动现有 controller；worker 只操作自己的 VM/dispatcher。有界宿主消息传递，不跨线程保存 Actor/heap 指针。
2. DOMAIN_UP/DOWN 宣告完整 domain 实例；一个 peer 会话复用多个 domain。发送前预留完整帧；断链关闭准入，所有 worker 清理旧 route/pending/watch 和宿主缓冲后才能 ACK 会话清理。终止通知使用预分配共享状态，不依赖满队列。
3. 将宽 profile/dispatcher 接入固定 worker 生命周期，提供显式 peer 配置入口与最小 domain door 查找 API。保留默认 v1/MCU 路径；domain main 作为 door，不等同于业务 ready。
4. 三个独立 Linux 进程，每进程至少两个 domain：RPC/Monitor/Link、A-C 在 B 退出后继续工作、B 真实进程重启、旧 PID 不复活、多个 domain 共用 peer 连接、SIGTERM 清理；补异常配置、队列/OOM/关闭竞争测试。
5. C/Go 回归、ASan/UBSan/LSan、TSan，检查宽和 compact 构建；补 ESP32 固件构建及 Mac Studio 上的真机回归。跨三台 Linux 机器需要另外两台可达主机，已询问；同机进程测试不记为跨机器结果。
6. 更新使用说明、当前开发计划与实际验证记录。

## 本轮边界

静态 IPv4 peer、显式 experimental HMAC、每 worker 固定 domain。认证复用现有实现；本轮不把 HMAC 声称为加密。mTLS、动态成员发现、channel credit/公平调度、进程内直传与性能准入仍按后续工作包推进；本轮所有队列有界，无法接纳控制或已接受帧时显式终止精确会话。

执行结果与实际证据见下文；组件单测与部署验收分别记录。

## 实施结果

已完成本轮同机 Linux 静态部署闭环。接入期间另一开发任务提交了
`1bbe88b`（mux）与 `f4d3b1b`（heartbeat）；bridge 直接使用这两层，不另造报文格式。
为保持 v1 的编译/身份布局契约，宽入口采用独立 `gogopeer` 可执行文件。

| 顺序 | 结果 |
|---|---|
| 1–2 | `peer_bridge_posix.c`：单 I/O owner 驱动 mux；worker RX + 全进程 TX 队列有界；完整发送预留；精确实例 token；控制终态不排队；所有 attached owner 和旧缓冲退休后才 ACK |
| 3 | 固定 worker 设置宽身份、安装 dispatcher、绑定 main door，再宣告 online；`gogopeer --peer-config`；`gogo/peer.Door` 隔离发现查询的邮箱；echo 示例与运行文档 |
| 4 | 三进程、各两 domain 的真实 TCP；SIGKILL/SIGTERM 后以持久 PeerID 重启；旧 PID/door 不复活；C 层独立控制 domain restart、阻塞 owner/饱和队列、VM 启动 OOM 和失败域再启动 |
| 5 | native、ASan/UBSan/LSan、Clang 18 TSan、v1 worker、wide/compact、Go 全量，以及下列 ESP32 回归通过 |
| 6 | 新增 `runtime/server/PEER_SERVER.md`、示例和本记录；更新主计划的 07/09 状态，保留未完成的生产验收项 |

修复了接入测试发现的事件源回调缺失、发现端口配置类型、Clang C99
前置声明、端口统一名称表缺项，并处理了 UP 与收件队列交错、domain
替换的先退役后安装、offline owner 尚未清理时过早 ACK 的竞态。拓扑
未变化时跳过 route 同步，避免每次 VM step 重扫并逐项加锁。

## 验证记录（2026-11-29）

| 验证 | 实际结果 |
|---|---|
| `make BUILD=build/peer-integration test-peer-worker` | 3 组通过：启动 OOM；domain/peer 重启与 Call/Monitor/Link；队列饱和、延迟清理与相邻 peer 存活 |
| `make BUILD=build/peer-integration test-peer-server` | Go 进程/CLI 2 组通过；3 个独立 OS 进程 × 2 domains；每进程 2 条 peer 连接 |
| `make test-peer-worker-san` | 3 组通过；ASan/UBSan，`detect_leaks=1`，无报告 |
| `make CC=clang-18 test-peer-worker-tsan` | 3 组通过；无 data race 报告 |
| `test-server-workers` | v1 C worker 7 组、Go 2 组通过 |
| `test-wide-profile test-peer-dispatch` | wide 5 / compact 3；dispatcher 5 / signals 10 / TCP 2 backend groups 通过 |
| `GOTOOLCHAIN=go1.27.1 make MBEDTLS_DIR=$PWD/build/p1-deps/mbedtls test-go` | `go test ./...` 全部通过，包含 compiler、golden、dist、网络/TLS 等；首轮端口名称表检查失败，补齐后最终全量通过 |
| `make lint`、globals、diff | gofmt/go vet、bridge/worker 无 mutable global/weak symbol、差异检查通过；可选 shellcheck 未安装 |
| Cardputer ADV / ESP32-S3 真机 C 诊断 app | **16 passed, 0 failed**，明确出现最终 PASS |
| Cardputer 生产固件 Wi-Fi → Mac Studio | 两轮共 **64 次 RPC**；remote Down、Exit、disconnect Down + pending Call、重连全部通过 |
| Cardputer 生产固件 pump | **2 次** `pump failed explicitly`；`vm exited (0)`；最终固件重跑通过 |
| Cardputer 与 StickS3 固件构建 | ESP-IDF v6.1.1，均通过；VM **33,995 / 65,536 B** |
| 设备恢复 | 原完整 8 MB Flash 写回，独立 `verify-flash` digest matched；原 `v0.2.0-163-gd7ccfc96-dirty` 启动，`p1.server is not set`，测试服务停止 |

固件 SHA-256：

- Cardputer：`85cd6459427e81e56b096944c7ef0dbc4aa72114cf68899d7e40a0e3b7b544da`
- StickS3：`d67dc8ea70cf69a0fe7c47cb1b59ae580f9258de1f8029363e6a1cfca7cbbb2e`

证据归档在本机 `build/peer-validation/`。Mac 隔离目录为
`/Users/dongxu/gogo-peer-regression-20261129`；完整 Flash 备份及恢复日志在
`/Users/dongxu/gogo-peer-backup-20261129`，权限已收紧。未修改 Mac 上用户的
`~/gogo`、`~/src/gogo` 工作区；后者已有的 CLI 仅用于串口操作。

## 仍未验收的目标

- 没有另外两台 Linux 主机，因此未声称完成三台物理 Linux 的部署验证。
  当前三进程测试是真实 TCP 和独立进程；ESP 是真实设备，但两者证据不混用。
- StickS3 只有构建/体积验证；实际板卡是 Cardputer ADV。
- 后续里程碑已实现 mTLS/证书身份、基本动态发现与 gossip、同进程跨 VM 内存
  transport、宿主通道额度/轮转及 wire credit；见主计划 08/09。统一进程预算、运维/监督
  与发布生命周期仍未完成。
- 现有 codec 会拒绝来自远端、指向当前本地 domain 的普通 Ref 值，并终止相应会话。
  Call/Reply 的授权 Ref 使用独立路径。本轮保留既有安全约束；透明 Ref 往返需要
  明确的引用授权/导出设计，不能直接删除自引用伪造检查。
- 没有做吞吐、P99、1/2/4/8/16 worker 的网络扩展和 24 小时混合故障验收。
  本轮完成可运行与故障语义闭环，不能称为 OTP 级生产就绪。


## 后续：同进程内存 transport

`peer_bridge_posix.c` 为本地 domain pair 分配独立的双向 route/session，直接向目标
worker 的 inbox 预留、编码和投递宿主 buffer。网络路由保持原有共享 peer 会话；
本地通道只在两个相关 worker 及旧 buffer 清理完成后重建。`peer.Door` 支持自身
PeerID，当前域的 door 走 VM 本地操作，其他域走内存队列。

新增 C 基本场景是一个进程、三个 VM：Actor Send/Call/Reply、第三域 PID 传递、
监控/链接及取消、Kill 和单 domain 受控重启；全程 socket active/RX frames/TX bytes
为零，其他本地 pair 保持通信。`test-peer-worker` 现在共 4 组通过；Go CLI 增加三
分片正常收发，HMAC suite 3 个、TLS-enabled suite 6 个顶层测试通过。新路径未新增
sanitizer/故障/长稳轮次，按当前优先级留待功能完成后补。

## 后续：宿主通道额度与轮转

进程 TX 与每个 worker RX 按源/目标 domain 实例分通道，每通道最多 64 条 / 256 KiB，
共同受 inbox 256 条 / 2 MiB 总额度约束。每次轮转取一帧，跨 batch 保留游标，
通道内 Actor 消息与信号保持 FIFO；预留和脱队 buffer 释放后才归还额度。通道表
按有 buffer 的流使用固定槽位，最后一个 buffer 释放后回收。统计新增占用/拒收计数。

基本验证：inbox 13 组、reactor 15 组、peer worker 4 组、普通/TLS Go 进程 suite
3/6 个顶层测试以及 TLS seed 2 组通过。跨机器 ingress credit 协商、wire 控制流
预留仍待完成；远端入口过载仍关闭精确 peer 会话，不声称已经有端到端背压。

## 后续：wire credit 与网络控制流预留

worker server 现在要求 `CREDIT` 能力。对已经排队的帧按需发送 REQUEST，接收端
先在目标 worker inbox 预留真实 buffer，再 GRANT；每通道最多 16 个请求/未用 grant。
接收 buffer 释放后，I/O owner 被唤醒处理等待请求。Actor 信号与数据保持同通道 FIFO。
网络 TX 的全局 item/byte 和单连接 byte 预算预留八分之一给控制流；未分配协议序号
前的暂时拒收可原样等待，已经提交的帧不重放。旧实例的未消费 grant 纳入清理 ACK。

新增 native 基本场景暂停一个接收 domain，分批发送 80 条有序消息，在额度不足时
同一 peer 会话的其他 domain 仍能 RPC，恢复消费后全部完成且无重连。
`test-peer-worker` 现在 5 组通过；普通/TLS Go suite 现在 4/7 个顶层测试通过，
新增 CREDIT 的 HMAC 和 mTLS 真实进程子场景通过。inbox 13、reactor 15、协议 9、
mux 27 和 seed TLS 2 组基本/已有回归也通过。

完整边界见 [流控记录](2026-11-29-peer-flow-control.md)。按需 grant 的额外往返与
最大帧预留成本留待性能阶段测量优化；当前未新增 fuzz/sanitizer 或长稳轮次。
