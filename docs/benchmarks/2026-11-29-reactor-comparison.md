# 单 VM reactor 交接成本

2026-11-29，工作包 04。结论：独立 I/O 线程已接通，但当前实现在单 VM、单请求在途的场景明显慢于同步 carrier。保持 `--host-reactor` 可选，不能把这一步称为性能提升或多核 Actor 运行时完成。

使用同一个 `gogovm` 与 `bench_vm` 二进制，顺序为 classic 1 → reactor 1 → reactor 2 → classic 2。AMD Ryzen 9 9950X、Linux amd64、GCC 13、Go 1.27.1，`-O2 -g`。每场景预热 500 ms、测量 3 s，64-byte string，回环 TCP/v1 HMAC，无 TLS；没有绑核或机器独占假设。测量期间本轮未并行运行构建和回归测试。默认 host 容量 512 links、1024 ports。

| 场景 / carrier | 第 1 / 2 轮完成率（次/秒） | p50（μs） | p99（μs） | p99.9（μs） |
|---|---:|---:|---:|---:|
| direct / 同步 | 99,330 / 99,117 | 9.47 / 9.47 | 18.94 / 18.94 | 54.27 / 55.30 |
| direct / reactor | 34,784 / 34,928 | 28.67 / 28.67 | 35.84 / 36.86 | 77.82 / 73.73 |
| star relay / 同步 | 47,554 / 46,572 | 20.48 / 20.48 | 31.74 / 37.89 | 67.58 / 69.63 |
| star relay / reactor | 16,940 / 18,011 | 54.27 / 53.25 | 88.06 / 86.02 | 139.26 / 114.69 |

四轮均完成 9 个场景，所有尝试均完成，失败/超时为 0。网络 drop 仍记 unknown。网络值是 Go wire reference client → 真实 gogo echo Actor 的 Request/Reply，包含 Go 客户端 HMAC/codec 开销；不是 gogo 调用端库 `actor.Call` 的单独测量。单请求 closed-loop 完成率不等于多连接饱和吞吐，也不反映多个 CPU 忙分片的并行收益。

Linux 每线程 CPU 记录还显示额外成本不仅是等待延迟：direct 场景中，同步 server 每次完成消耗约 6.51–6.52 μs CPU；reactor 模式两个线程合计约 33.88–34.12 μs。reactor 线程在 3 秒测量中使用约 2.98–2.99 秒 CPU，VM 主线程约 0.57 秒。计算为 `/proc` CPU ticks / CLK_TCK / 完成数，不包含 Go 客户端 CPU，ticks 精度有限。该负载下 reactor 已接近一个核满载。

当前 control/interest 扫描、readiness token 查找仍与配置容量相关，队列交接还引入复制、锁和唤醒。上述现象提示需要 profile 定位这些路径；没有 profile 证据前，不把全部差异归因于线程切换，也不宣称只要加 worker 就会更快。后续应测活跃连接数与配置容量的独立影响、有界批处理、活跃集合索引以及多 worker 同时发起请求；通过后再决定默认 transport。

进程高水位 RSS：direct 同步约 2.37 MB，reactor 约 2.55–2.56 MB。它是包括启动/预热的进程 RSS，不是完整逻辑配额或线程栈虚拟地址空间；不能拿差值当所有工作负载的内存上限。

原始结果（含硬件、flags、hash、每线程 CPU、RSS）：

- [classic 1](2026-11-29-classic-1.jsonl)、[classic 2](2026-11-29-classic-2.jsonl)
- [reactor 1](2026-11-29-reactor-1.jsonl)、[reactor 2](2026-11-29-reactor-2.jsonl)

四轮 VM SHA-256 相同：`76e07ecec48c68fee3e1af033b8a8ea4d0e9934f49253696f89ece376869196e`。JSONL 新增 `host_reactor` 环境字段和每个网络结果的 `carrier` 字段，避免误把两种路径混在一起。

复现单轮，替换 `GOGO_DIST_REACTOR=0/1` 与输出文件：

```sh
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-runtime vm build/peer-runtime/bench_vm
GOTOOLCHAIN=go1.27.1 GOGO_DIST_REACTOR=1 \
  GOGO_VM="$PWD/build/peer-runtime/gogovm" \
  go run ./tools/runtimebench -core build/peer-runtime/bench_vm \
  -duration 3s -warmup 500ms -actors 32 -out build/reactor-comparison.jsonl
```
