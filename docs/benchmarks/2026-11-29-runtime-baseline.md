# 固定分片开发前的运行时基线

这是工作包 02 的基线，不是新 peer 模式的性能报告。当前仍为单 VM 执行、v1 星型网络。测量工具和边界说明见 [`runtime/server/README.md`](../../runtime/server/README.md)。

环境：AMD Ryzen 9 9950X 16 核 / 32 逻辑 CPU，Linux 6.17.0-19-generic，amd64，GCC 13，Go 1.27.1。编译 `-std=c99 -Wall -Wextra -Werror -O2 -g`。每场景预热 500 ms、测量 3 s；调度场景 32 Actors；消息和网络场景为 64-byte string。TCP 使用本机回环、v1 HMAC，无 TLS。未设置绑核，没有假定机器独占。

两个独立运行的原始记录：[第 1 轮 JSONL](2026-11-29-runtime-1.jsonl)、[第 2 轮 JSONL](2026-11-29-runtime-2.jsonl)。每轮 9 个场景，所有尝试均成功，失败/超时为 0；正常 smoke 与 sanitizer smoke 未混入下表。

| 场景 | 吞吐计量单位 | 第 1 轮 /s | 第 2 轮 /s | p99 第 1 / 第 2 轮 |
|---|---|---:|---:|---:|
| 计时空操作 | operation | 20,290,325 | 20,352,299 | 21 / 21 ns |
| 均匀 CPU runnable | scheduler pass | 78,609 | 80,607 | 14,079 / 14,079 ns |
| 1 busy + 31 sleepers | scheduler pass | 109,524 | 109,466 | 14,079 / 14,079 ns |
| 32 sleepers | scheduler pass | 32,000 | 32,000 | 495 / 487 ns |
| 本地 Send + Receive | operation | 12,134,648 | 12,206,906 | 60 / 51 ns |
| v1 编码，两遍 | operation | 17,777,613 | 17,800,994 | 31 / 31 ns |
| v1 解码，两遍与 Msg 分配/释放 | operation | 16,768,609 | 16,795,760 | 31 / 31 ns |
| 客户端 → gogo server echo → 客户端 | Request/Reply round trip | 99,287 | 99,308 | 18,943 / 18,431 ns |
| 客户端 → relay → gogo leaf → relay → 客户端 | Request/Reply round trip | 47,143 | 47,673 | 36,863 / 36,863 ns |

这些是 closed-loop 的实际完成率，含逐次计时开销；不等于无限输入负载下的服务容量。时间片数不是业务请求数，sleeper pass 耗时也不是 1 ms 的睡眠时长；唤醒迟到单独记录。几十纳秒的本地操作已接近这里约 20 ns 的计时开销，后续分析细粒度优化时应增加批量吞吐基准，不能拿这些单次样本推断几个纳秒的收益。

网络场景使用 Go 参考客户端发起合法 actor.Request，并由真正的 gogo Actor 执行 Receive/Reply。它测量 VM 接收、调度、编码和路由，也包含 Go 客户端及 HMAC 开销；没有测量 gogo 调用端的 `actor.Call` 库开销。两轮差异很小，只说明本次短时样本的重复性，不能推断跨主机、TLS、多在途请求或生产尾延迟。

p50/p99/p99.9、最大值、CPU 与 RSS 完整数值在 JSONL。直方图为固定内存的 log buckets，分位数取桶上界，桶宽不超过 3.125%。CPU：C 场景为 VM owner 线程的纳秒计数；网络场景为各进程中各线程的 CPU ticks 差值，本机 `CLK_TCK=100`。RSS 为进程生命周期 high-water mark，包含启动/预热。网络 drop 不能仅由超时推断，因此保留 unknown，而不是填入虚假的 0。

复现：

```sh
GOTOOLCHAIN=go1.27.1 make BUILD=build/peer-runtime bench-runtime \
  BENCH_ARGS='-duration 3s -warmup 500ms -actors 32 -out build/peer-runtime/baseline-1.jsonl'
GOTOOLCHAIN=go1.27.1 GOGO_VM="$PWD/build/peer-runtime/gogovm" \
  go run ./tools/runtimebench -core build/peer-runtime/bench_vm \
  -duration 3s -warmup 500ms -actors 32 -out build/peer-runtime/baseline-2.jsonl
```

后续每次比较须保持场景、payload、Actor 数量、工具链与传输配置一致，并保留环境和二进制 hash。工作包 11 的跨机、TLS、开放输入负载、多分片和 24 小时混合负载要求仍然保留。
