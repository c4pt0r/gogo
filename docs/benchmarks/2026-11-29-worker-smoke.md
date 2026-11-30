# 固定分片 CPU 并行 smoke

2026-11-29，工作包 05。每个 VM 运行一个真实字节码忙循环 Actor，1/2/4 个 owner 共享一个空闲 reactor。每次 `gogo_step` 预算为 32 passes；预热 200 ms，测量 1 s，各配置仅一个短样本。无网络、无绑核、CPU 软配额 100%；本任务测量期间没有并行运行构建/测试，不假设机器独占。

环境为 Linux amd64、AMD Ryzen 9 9950X、GCC 13、`-O2 -g`。完整编译参数、CPU 集合/配额观察、二进制及字节码 SHA-256 与原始结果见 [JSONL](2026-11-29-worker-smoke.jsonl)。

| worker 数 | 合计 step 调用/秒 | 相对单 worker | 合计 owner CPU 时间/墙钟时间 |
|---|---:|---:|---:|
| 1 | 2,075 | 1.00× | 1.00 核 |
| 2 | 4,219 | 2.03× | 2.00 核 |
| 4 | 8,029 | 3.87× | 4.00 核 |

这是独立 VM 确实并行执行的证据。step 调用数不是业务请求数；数据不测网络、跨分片消息、TLS 或尾延迟，也没有测量饱和吞吐和长期稳定性。轻微超线性可能来自短样本、频率或调度波动，没有进行统计置信度估计。完整 1/2/4/8/16 worker、多 reactor、真实负载性能验收仍在工作包 11。

复现（正常构建，sanitizer 不用于性能比较）：

```sh
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-runtime test-workers
GOGO_WORKER_IMAGE="$PWD/build/peer-runtime/worker/domain.ggb" \
  GOGO_WORKER_MEASURE=1 build/peer-runtime/test_server_worker
```

程序输出每配置的测量 JSON。保存新结果时同时记录环境和二进制/字节码 hash；不要将不同构建或 workload 的结果直接比较。
