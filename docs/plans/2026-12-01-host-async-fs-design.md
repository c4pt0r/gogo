# 设计草案：服务器上的非阻塞文件 I/O（gogo/fs on gogoserver / gogopeer）

状态：草案，第 10 节的问题已按设计者建议给出决定，待用户批准后实施（2026-12-01）。不改 MCU 行为。

## 1. 问题

`gogo/fs` 的每个调用都是同步的：`B_FS` builtin 在 VM 线程上直接调用 vfs 后端
（LittleFS、FatFs、宿主目录 `fs_dir`），调用期间同一个 VM 里所有 Actor 停止，
timer 不触发、port 事件不处理（`lib/fs/fs.gg:73`，book 9 章）。

- MCU 上这是有意的取舍：单线程、没有多余的线程能代劳，擦除 flash 几十毫秒、
  SD 卡偶尔几百毫秒，文档要求"大块写、别放在要求快速响应的 Actor 里"。
- 服务器上问题更大：一个 domain 可能承载几万到几百万 Actor 和对外服务，
  一次 `fsync` 毫秒到几十毫秒，网络盘或坏盘可能无限期卡住，并且没有超时。
  这会让同 domain 的 Call 超时、心跳/租约误判、peer 会话被 fence。
- 另外，gogoserver / gogopeer 目前根本**不挂载**文件系统（runtime/server/README.md
  "filesystem grant/root options are not yet supported"），服务器程序现在没法用 fs。

目标：在服务器运行时上提供 `gogo/fs`，且**一个 Actor 的文件操作不阻塞同 domain
的其他 Actor**；程序源码和 API 不变。

## 2. 目标 / 非目标

目标
- G1 程序不改：`fs.Open/Read/Write/Sync/ReadFile/WriteFile/Stat/...` 签名、错误码、
  语义（包括 WriteFile 的原子替换、Busy 规则、owner-only）在服务器上与板子一致。
- G2 调用方 Actor 在操作完成前等待（和现在一样是"同步"的编程模型），但等待的只有它
  自己；同 domain 其他 Actor、timer、port、peer 流量照常推进。
- G3 有界：线程、排队、内存都受统一预算约束；一个 domain 不能占满所有 I/O 线程；
  卡死的磁盘不会拖垮其他 domain。
- G4 隔离与沙箱：每个 domain 只能看到被授予的目录（沿用 `fs_dir` 沙箱规则）。
- G5 可观测：每个 domain 的 fs 操作数、排队、在途、延迟分布、拒绝原因进 `--stats-ms`。

非目标
- MCU / gogovm 板子模拟：保持同步，不加线程，VM 核心体积不变（见 §9）。
- 异步/回调式的新 fs API（如 `fs.WriteAsync` 返回 future）：不做；Actor 本身就是
  并发单位，需要并发就开多个 Actor。
- mmap、零拷贝、O_DIRECT、文件锁、跨进程共享同一目录的一致性。
- 改变"写入在 Sync/Close 之前不保证落盘"的语义。

## 3. 现状要点（决定设计的事实）

- `B_FS`（runtime/vfs/builtin.c）：参数先拷进栈缓冲，再调 `vfs_*`，结果直接写回寄存器。
  File 是一个私有 `file` port 的 PID，slot 表 `VfsState.slots[GOGO_FS_MAX_OPEN=4]`
  （整个 VM 最多 4 个打开文件），每次 Read 最多 4096 字节。
- VM 已有"重试型等待"：`B_RECEIVE`/`B_SLEEP` 在条件不满足时把 `pc` 留在本条
  BUILTIN 上并返回 `RUN_WAIT`，被唤醒后**重新执行同一条指令**（interp.c:1113-1141）。
- blocking pool（runtime/server/blocking.h）：拷贝输入、预留输出、结果只回到提交它的
  owner 线程；有 per-client 任务上限、per-domain 线程份额（默认 threads-1）、
  max_bytes、统一预算 hook、取消/迟到丢弃、关停 grace。单任务 I/O 上限 64 KiB
  （`SERVER_BLOCKING_MAX_IO`）。`resolve` port 是它的第一个用户。
- `fs_dir`（runtime/embed/fs_dir.h）：宿主目录后端，基于目录 fd 逐级解析、不跟随
  symlink、硬链接写拒绝、可选 quota；gogovm `--fs-root` 和嵌入 API 已在用。

## 4. 方案比较

**A. 库层改成 port 协议（像 gogo/resolve）。** fs 调用变成"给 fs port 发 Post、
在 helper Actor 里 Receive 回复"。
- 优点：VM 不改；完全复用 resolve 的模式。
- 缺点：`gogo/fs` 是编译器直接替换成 `B_FS` 的系统包，板子上必须保持同步 builtin，
  于是同一个包要有两套实现（编译期按目标切换或运行时分派）；每次调用多一次 spawn /
  消息往返和堆分配；File 的 owner-only、Handoff、退出即关闭等语义要在消息协议里重做；
  Read 的 `Bytes` 结果要经过消息编码。

**B. VM 层"挂起 builtin"（推荐）。** `B_FS` 在服务器上不直接调后端，而是提交给
blocking pool，然后让**当前 Actor**进入等待并在完成后重新执行同一条指令取结果——
与 `B_RECEIVE` 已有的重试型等待同一套机制。
- 优点：API、字节码、编译器、库都不变（G1）；只等调用者自己（G2）；File/port/预算
  语义全部沿用；板子上不编译这段代码。
- 缺点：VM 里要加一个"Actor 等待某个宿主完成"的状态和唤醒路径（小，且可编译期关掉）；
  vfs slot 和后端的线程安全要整理。

**C. 每个 domain 一个专用 fs 线程。** 与 B 的 VM 改动相同，只是执行者不同。
- 顺序更简单，但 32 个 domain 就是 32 个常驻线程，隔离和预算要重做；
  blocking pool 已经有 per-domain 份额、预算和关停语义。作为 B 的退路，不单独做。

选择 **B**，执行者用现有 blocking pool（加一个 `fs` op），下文按 B 展开。

## 5. 设计

### 5.1 执行模型

```
Actor X: fs.Write(f, data)
  owner 线程 (domain worker)                    pool 线程
  ─────────────────────────                     ─────────
  B_FS 第一次执行:
    校验参数/owner/模式 (与今天相同, 同步完成)
    拷贝 data → task 输入 (≤ 块大小)
    server_blocking_submit(op=FS, ...)  ──────▶  fs_dir 的 pwrite/fsync/...
    X.fs_wait = task id; pc 留在本指令
    return RUN_WAIT  (X 等待, 其他 Actor 继续)
                                                 完成 → wake(owner)
  owner 取完成 (server_blocking_take):
    校验 domain 代次、Actor 代次、task id
    把结果暂存到 X 的 fs 等待槽, 唤醒 X
  B_FS 第二次执行 (X 被调度时):
    发现等待槽已完成 → 写寄存器 (Bytes/Err/...), 清槽, 继续
```

- 每个 Actor 同一时刻最多一个在途 fs 操作（它在等），所以 owner 侧的状态是
  "每个 Actor 一个槽"，规模由 Actor 数自然限定。
- 被消息唤醒的重试会发现槽未完成，继续等待（与 `B_SLEEP` 被消息唤醒相同）。
  等待期间消息照常进 mailbox，但 Actor 不处理——与今天同步调用时一致。
- 结果对象（Read/ReadFile 的 `Bytes`、ReadDir 的 `[]string`、Stat/Usage 结构）
  在**第二次执行时**于 Actor 自己的堆上分配，GC/配额/NoMemory 规则与今天完全相同；
  池线程只写宿主缓冲区，绝不碰 VM。

### 5.2 哪些检查留在 owner 线程

vfs 的 slot 表、Busy 规则（同一路径读写冲突、目录 Rename 时有打开文件等）、
路径校验、owner-only、模式检查——都在提交前于 owner 线程同步完成，与今天相同。
这样冲突判定仍是单线程的，不需要锁。池线程只执行"已经判定合法"的后端调用。

一个 slot 在有操作在途时标记 `busy`：
- 同一 File 不可能并发（owner 在等）；
- `Close`（显式、Actor 退出、VM 关停）遇到 busy slot：标记 `closing`，等在途操作
  返回后由 owner 关闭 fd 并释放 slot；在此之前 slot 仍占用（计入打开文件上限），
  避免 fd 复用竞态。
- 路径类操作（Rename/Remove/Mkdir）与打开文件的冲突，按今天规则在提交时判定；
  提交后到完成之间的新 Open 视同"在其之后"（owner 线程上的提交顺序即语义顺序）。

### 5.3 大数据：分块

blocking pool 单任务上限 64 KiB。不提高全局上限，而是在 owner 侧分块：
- `Write`/`WriteAt` 超过块大小（默认 64 KiB）时拆成多个顺序任务，Actor 一直等到
  最后一块；中途失败返回该块的错误（已写部分保留，与今天"写到一半 NoSpace"相同）。
- `ReadFile` 先 `fstat` 再分块读入一个宿主缓冲，最后一次性建 `Bytes`；
  超过 `max` 或配额与今天一样返回 NoMemory 且不读。
- `WriteFile` 在 owner 侧驱动"写临时文件（分块）→ Sync → 原子 rename"，
  保持现有原子替换语义。
分块之间 Actor 不让出给自己（它在等），但别的 Actor 一直在跑。

### 5.4 取消、超时、Actor 死亡、domain 重启

- **Actor 在等待中被 kill / link 退出**：owner 调 `server_blocking_cancel`。已在运行的
  pwrite 无法中断：结果迟到丢弃（计数），文件可能已写入也可能没写——与 MCU 上
  "写到一半掉电/崩溃"同类，文档写明"未完成的写是不确定的"。slot 走 §5.2 的 closing 流程。
- **超时**：默认不设（磁盘操作通常不该超时）。提供 `--limit fs-timeout-ms=N`
  （每 domain 可设）：超时返回 `errors.Timeout`（fs.Err 新增可能值，见 §8），
  该 File 随后变 `Closed`（fd 在操作真正返回后关闭），防止在"不知道写没写成"的
  句柄上继续写。被卡住的线程仍计入该 domain 的线程份额，所以一块坏盘最多卡住
  这个 domain 的份额，不会占满整个池。
- **domain 重启 / 关停**：沿用 blocking client 语义——关闭 client，在途结果丢弃，
  新代次看不到旧完成；fd 由迟到的完成路径关闭（池线程侧 close），关停时
  grace 之后仍卡住的线程按现有规则 detach 并计数。

### 5.5 执行者与线程份额

- 复用进程级 blocking pool，新增 op `SERVER_FS_OP`；`resolve` 与 `fs` 共享线程，
  per-domain 份额（`client_threads`）同时约束两者。
- 可选：`--blocking-fs-threads N` 给 fs 单独一组线程，避免慢盘饿死 DNS（或反之）。
  第一版先共享，压测后再决定。
- owner 侧排队：pool 满（QUEUE/CLIENT/BYTES）时**不返回 Busy**——今天的程序不会
  为"线程不够"处理 Busy。改为在 owner 侧 FIFO 排队（每 Actor 一项，有界于 Actor 数），
  有空位再提交。只有统一预算拒绝（宿主内存不足）才返回 `NoMemory`。

### 5.6 挂载、授权、沙箱（服务器上第一次有 fs）

CLI / 配置（gogopeer 与 gogoserver 相同）：

```
--fs ID:/flash=DIR[,quota=BYTES][,ro]     # domain ID 的 /flash 指向宿主目录 DIR
--fs ID:/sd=DIR[...]                      # 可选第二个挂载点
--limit fs-open=N                         # 每 domain 最多打开文件数（默认 64，上限 4096）
--limit fs-timeout-ms=N                   # 默认 0 = 不超时
```

- 沿用 `fs_dir` 沙箱：目录 fd 逐级解析、拒绝 symlink/设备/FIFO/`..`、写时拒绝多硬链接；
  启动时校验 DIR 为有效 uid 所有、非组/他人可写（与 peer 配置文件同规则），
  同一进程内各 domain 的根**不得嵌套或重叠**（启动时检查，失败拒绝启动）。
- `ro` 挂载：写类操作（Open Write/Append、WriteFile、Mkdir、Remove、Rename）返回已有的
  `errors.Refused`，不新增错误码。
- 路径名规则（≤96 字节、名字 ≤32 字节、字符集）保持与板子一致，保证程序可移植；
  服务器上不放宽（放宽会让同一程序在板子上失败）。
- 打开文件上限：服务器 VM 的 slot 表改为按 `fs-open` 动态分配（遵循"上限可配置"
  原则）；MCU 保持静态 `GOGO_FS_MAX_OPEN=4`。
- 没有 `--fs` 的 domain：与今天一样无挂载，fs 调用返回 `NotMounted`；
  镜像声明需要某个挂载而 domain 没有时，按现有"image requires a mount"规则拒绝启动。

### 5.7 后端线程安全

`fs_dir` 今天假设单线程：
- 每个 slot 的后端存储（fd、位置）只在该 slot busy 时由池线程访问，owner 不碰 → 无竞争。
- 共享状态：quota 计数（used bytes）改为原子或小锁；目录 fd 只读使用（openat 系列线程安全）。
- 路径类操作（Rename/Remove/Mkdir/Stat/ReadDir）并发执行时，彼此的顺序以
  owner 提交顺序为语义顺序；同一 domain 内两个 Actor 对同一路径的并发
  Rename/Remove 本来就是竞态，结果与"按某个先后执行"一致即可（POSIX 保证单个调用原子）。
- Read 的位置（`state[1]`）由 owner 维护，提交时带上偏移，池线程用 `pread`；
  Write/Append 用 `pwrite` + owner 维护的末尾偏移（或 O_APPEND），避免共享文件位置。

### 5.8 预算与可观测

- 任务字节计入统一预算的 `blocking` 节点（已有 hook）；owner 侧排队项计入 domain 内存
  （每项固定小结构）。
- 新增 `--stats-ms` 行 `server fs domain=ID ops=... queued=... running=... p50_us=...
  p99_us=... bytes_r=... bytes_w=... timeouts=... late_dropped=... cancelled=...`，
  以及 `peer.Status` 页可选字段。
- `--print-limits` 列出 fs 相关 key。

## 6. 语义保持清单（G1 的验收依据）

| 规则 | 今天（板子） | 服务器异步后 |
|---|---|---|
| 调用方看到的模型 | 同步返回 | 同步返回（只有自己等待） |
| 错误码 | fs.Err 现有集合 | 相同；另可能出现已有的 Timeout（仅设 fs-timeout-ms 时）、Refused（ro 挂载） |
| owner-only / Handoff / 退出关闭 | 有 | 相同（closing 状态对程序不可见） |
| WriteFile 原子替换 | /flash 原子，/sd 非原子 | 宿主目录：rename 原子（同 /flash） |
| 写入可见/落盘 | Sync/Close 前不保证 | 相同 |
| Busy 规则 | owner 线程判定 | 相同（仍在 owner 线程判定） |
| Read 每次 ≤4096 | 是 | 是（保持可移植） |
| 结果不进配额 → NoMemory，不消耗 | 是 | 是（结果在第二次执行时于 Actor 堆上分配） |

## 7. 测试计划

- 单元（vfs + 假后端，可注入延迟/阻塞/失败）：
  - **不阻塞**：Actor A 对一个被测试钩子卡住 2 s 的后端写，Actor B 的 10 ms timer
    在此期间按时触发 ≥150 次；同 domain 的 Call echo 延迟不变。
  - 顺序：同一 Actor 的 Write→Write→Sync 顺序落盘；两个 Actor 写不同文件并行。
  - 等待中被 kill：slot 在后端返回前保持占用，返回后释放；迟到结果计数；无 fd 泄漏。
  - domain 重启：旧代次完成被丢弃；新代次 slot 表干净。
  - 分块：1 MiB Write/ReadFile/WriteFile 的内容、原子替换、中途 NoSpace。
  - 超时：fs-timeout-ms 触发 Timeout，File 变 Closed，卡住线程只占该 domain 份额，
    其他 domain 的 fs 与 resolve 不受影响。
  - pool 满：owner 侧排队，不返回 Busy；预算拒绝返回 NoMemory 且无分配。
  - 语义对照：现有 fs 测试集（tests/ 中 fs 相关 .gg 用例）在板子模拟（同步）与服务器
    （异步）两种模式下输出逐行一致。
- 沙箱：symlink/硬链接/`..`/嵌套根/权限错误的启动拒绝。
- 并发：ASan/UBSan/LSan、TSan 目标（`test-server-fs-san/-tsan`）；peersoak 加入 fs 负载角色
  （写-Sync-读回校验 + 重启/kill 故障），作为 24h 压测的一部分。
- 性能：每操作额外开销（池往返，预计 10–30 µs，box-1 上更高）对比同步调用；
  报告小操作（Stat/Size）的延迟回退，决定是否需要"小操作内联"优化（§10）。

## 8. 兼容性

- 镜像格式、字节码、编译器、库源码：不变。
- 新的错误值来源：`Timeout`（仅配置 fs-timeout-ms 时）、`Refused`（仅 ro 挂载），都是已有的共享码，只在显式配置时出现；
  文档写明"服务器上 fs 调用在配置 fs-timeout-ms 后可能返回 Timeout"。
- gogovm（桌面板子模拟）与嵌入 API：保持同步。之后可选择性启用同一机制（需要它们
  也有 blocking pool），不在本期。

## 9. MCU 与 VM 体积

- 挂起/唤醒逻辑放在 `GOGO_FS_ASYNC` 编译开关后：板子固件不定义，`B_FS` 路径与今天
  字节级一致；`make vmsize` 记录核心体积不变（验收项）。
- 服务器构建定义 `GOGO_FS_ASYNC`，VM 中新增：每 Actor 一个 fs 等待槽指针（仅服务器构建；
  或放在 Actor 外的旁表里，按 Actor 槽号索引，避免改 Actor 结构体大小）。

## 10. 决定（原待评审问题）

1. 错误码：超时用已有的 `errors.Timeout`；只读挂载用已有的 `errors.Refused`。不新增共享码。
2. 线程：第一版 fs 与 resolve 共享 blocking pool，per-domain 份额同时约束两者；
   `--blocking-fs-threads` 等压测证明慢盘会饿死 DNS 再加。
3. 小操作不内联：第一版所有 fs 操作都走池。只有走池，坏盘/网络盘才伤不到同 domain 的
   其他 Actor；Stat/Size 的额外延迟（几十微秒）用性能记录量化，有数据再谈优化。
4. 路径规则不放宽；`Read` 每次最多 4096 字节保持不变（可移植性优先）。
   批量读取用 `ReadFile`（服务器上分块执行），并发用多个 Actor；书里写明。
5. `fs-open` 默认每 domain 64，上限 4096。
6. 不做 per-domain IOPS/吞吐限速；需要时作为独立工作项。
7. 书中的最佳实践：在服务器上做文件 I/O 的 Actor 不处理请求——请求处理 Actor 把写入
   交给专门的写盘 Actor（等待文件 I/O 时，这个 Actor 的 mailbox 不被处理）。

## 11. 分期

1. VM 挂起 builtin 机制（`GOGO_FS_ASYNC`）+ vfs 异步执行接口 + 假后端测试（不挂真目录）。
2. 服务器挂载/授权/沙箱（`--fs`、`fs-open`）+ `fs_dir` 线程安全 + blocking op + 预算 + stats。
3. 分块大读写、WriteFile 原子替换、取消/超时/关停路径。
4. 文档（book 9 章服务器小节、runtime/server/README.md、PEER_SERVER.md、known-issues）、
   peersoak fs 角色、性能记录。
