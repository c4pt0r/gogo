# 设计：梳理 gogo 的命令行（一个入口、一个服务器程序）

状态：2026-12-01 修订。用户否决了"开发/服务器两个入口"和"按依赖自动推断"（隐含太多），选定 Rust/cargo 式的显式 **target** 模型；同日用户去掉了 runner 概念和 `gogo sim` 子命令：`gogo` 里**只有 target**；板子模拟器作为**单独的工具** `gogo-sim` 存在（不是 gogo 的子命令）。

## 1. 问题（用户视角）

用户今天会遇到 6 个程序，build/ 下还有更多测试变体：

| 程序 | 作用 | 用户的困惑 |
|---|---|---|
| `gogo` | 开发工具，14 个子命令 | 无参数时一次打印 14 行 `usage:`，每行塞满该命令全部参数；没有分组、说明、示例；`gogo run -h` 是一行 230 字符；从帮助看不出单个 `.gg` 文件就是一个程序 |
| `gogovm` | 本机 VM | `gogo run` 在背后调用它；它的 6 个参数在 `gogo run` 里重复一遍；测试专用参数（`--without`、`--fs-quota`、`--net-fd`、`--sim-clock`…）和普通参数混在一起 |
| `gogoserver` | 服务器，v1 星形 | 与 gogopeer 大半参数相同；`--workers` 必须等于 domain 个数（多余） |
| `gogopeer` | 服务器，peer，仅 HMAC | 与 `gogopeer-tls` 参数完全相同，只是链接的库不同；`-h` 报 `gogoserver: missing value for -h` |
| `gogopeer-tls` | 服务器，peer，mTLS | 生产应该用它，但名字看不出来；usage 第一行写的是 `gogopeer` |
| `gogo-font` | 把 BDF 点阵字体转成固件屏幕调试控制台内置的字体 blob | 只在维护者更新固件内置字体时用一次（runtime/console/font/README.md），不是用户功能，却放在 cmd/ 下像一个用户程序 |

另外：报错里的术语（"build root"、"image"）、`import "fmt"` 这类新手错误的提示把修正放在最后、板子相关的 7 个命令边界不清（setup / firmware / flash / push；config / device）。CLI 调查记录见附录 A。

## 2. 目标 / 非目标

目标
- 用户只记一个命令 `gogo`，只学一个概念 **target**（程序给谁跑）。没有"开发命令"与"服务器命令"之分，也没有隐式推断。
- target 显式：项目里写一次，命令行可临时覆盖；不写就是 `host`（这台电脑，也是服务器）。
- `gogo run` 的行为只由 target 决定：host 在本机运行，板子 target 装到板子并显示串口。没有 runner 概念。
- 没有模拟器命令：想在电脑上试板子程序，就用 `gogo run --target host`——host 运行时模拟屏幕、按键、GPIO 等本机能模拟的板子端口。
- 程序与 target 不匹配在**编译时**报错，而不是运行时。
- 服务器只有一个部署用程序 `gogo-server`（合并 gogoserver / gogopeer / gogopeer-tls），它就是 host target 的运行时，进入 release 与 `install.sh`。
- 所有程序遵守同一套约定（§5）；已有脚本、测试、文档在一个版本内不被破坏。

非目标
- 不改语言语义、镜像格式、peer 协议。
- `tools/*`（peerbench、peersoak、sitecheck…）是开发者工具，不进入用户帮助。

## 3. target（参照 cargo 的 `--target`）

### 3.1 概念

| target | 是什么 | 编译 | `gogo run` 做什么 |
|---|---|---|---|
| `host`（默认） | 这台电脑；部署到服务器也是它 | 宽 identity | 在本机运行时里运行 |
| `sticks3` | M5StickS3 | 紧凑 identity，板子的端口/内存规则 | 编译 → 装到板子 → 显示串口输出（= build + flash + monitor） |
| `cardputer` | M5Cardputer | 同上 | 同上 |

**板子模拟器是单独的工具 `gogo-sim`**（用户决定：不进 `gogo` 命令，也不是一个概念/配置项）。它就是今天 gogovm 的板子模拟能力（紧凑 identity、板子的内存/端口上限、终端屏幕、按键、GPIO 模拟、`--fs-root`），按板子名选择规则：

```
gogo build --target sticks3 -o app.ggb
gogo-sim --board sticks3 app.ggb        # 在电脑上按 StickS3 的规则运行
```

`gogo` 的帮助只在 `gogo help target` 里一句话提到它（"to try a board program without a board, see gogo-sim"）；它有自己的 `-h`，遵守 §5 约定，随 release 发布。另外，只用屏幕/按键/GPIO 这类本机可模拟端口的板子程序，也可以直接 `gogo run --target host` 在 host 运行时里跑（不按板子上限）。

cargo 对照：`target` ≈ `--target <triple>` / `[build] target`；host 默认 ≈ cargo 默认编本机；"不匹配编译失败" ≈ `#![no_std]` crate 用 std 编译失败。cargo 的 runner 配置不引入（用户决定）：真机与模拟用两个明确的命令区分。

### 3.2 在哪里写

```toml
# gogo.toml —— 放在程序目录（或其上级）里；没有这个文件 = target host
target = "sticks3"
port   = "/dev/cu.usbmodem4101"   # 可选；板子的串口（今天的 -port）
```

- 命令行覆盖：`--target T`，与 cargo 一致；优先级：命令行 > gogo.toml > 默认（host）。
- 单个 `.gg` 文件：向上查找 gogo.toml（从文件所在目录到上级，止于仓库根/用户主目录），找不到即 host。
- `gogo env` 显示当前目录生效的 target 及其来源（"from gogo.toml at …" / "default"）。

### 3.3 编译时检查（不推断，只报错）

- 板子 target 上 import 只有 host 才有的包（`gogo/peer`、`gogo/resolve`，以后的服务器专用库）→ 编译错误：
  `gogo/peer is not available on target sticks3 (host only)`。
- host target 上 import 板子专有且本机无法模拟的硬件包 → 编译错误；屏幕、按键、GPIO、/flash（`--fs-root`）等本机运行时能模拟的照常可用。
- 每个库包声明自己支持的 target（复用现有 `//gogo:optional` / requirements 机制：镜像记录需求，target 的运行时声明 provides，编译器据 target 的 provides 检查）。
- `-actor-identity` 由 target 决定，用户不再写；旧参数保留一个版本（与 target 冲突时报错）。

### 3.4 命令结构

```
gogo                      简短总览，结尾 "Run 'gogo help <command>' for details."

Develop
  run       Build and run the program on its target (see 'gogo help target')
  build     Build a .ggb for the target
  info      Show what a .ggb contains and requires
  dis       Disassemble a .ggb
  env       Show the target, package search path, runtime and version

Boards
  setup     Get a new board running: firmware, Wi-Fi, your program
  flash     Install a program on the board (part of what 'gogo run' does for a board target)
  push      Replace a program file on the board without reflashing (hot load)
  monitor   Show the board's serial output
  config    Read and change the board's settings
  device    Board status and maintenance (info, scan, stats, format-flash)
  firmware  Build a custom firmware (advanced)

Other
  version   Print the version
  help      Show help for a command or topic (gogo help target)
```

- 没有 `gogo server` 子命令，也没有 `--server` 参数：服务器就是 host target。
- 板子命令保留为对设备的直接操作（相当于 cargo 生态里的 probe-rs / espflash）；日常开发只用 `gogo run`。
- `gogo-font` 是维护者工具，移到 `tools/fontgen`（`go run ./tools/fontgen ...`），更新 runtime/console/font/README.md 的命令；不进入 `gogo`。

### 3.5 部署到服务器

```
gogo build                            # target host → app.ggb
gogo-server --domain 1:app.ggb ...    # 生产：同一个 .ggb，同一个运行时
```
`gogo run`（host）与 `gogo-server` 跑的是同一个运行时：`gogo run` = 单 domain、无 peer 配置、带模拟屏幕/按键的本机运行；需要多 domain 或组网时直接用 `gogo-server`，参数相同。文档写成"在生产环境，把 `gogo run` 换成 `gogo-server --domain 1:app.ggb`"。

## 4. 运行时：一个 host 运行时、一个服务器程序

### 4.1 host 运行时

目标状态：host target 只有一个运行时，既有服务器能力（多 domain、peer、预算、blocking pool、resolve、服务器 fs），也有本机可模拟的板子端口（终端屏幕、按键、GPIO 模拟、`--fs-root`）。今天这两半分别在 `gogovm` 与服务器程序里，且 `gogovm` 不接受宽 identity 镜像（实测：`image requires wide_identity, which this VM lacks`）。

做法（分期，§8）：
1. 服务器程序获得"本机模式"：单 domain 时可挂上终端屏幕/按键/GPIO 模拟/`--fs-root` 这些 board 端口（来自 gogovm 的 platform/unix 与 runtime/embed 代码）。
2. `gogo run`（host）改用它；gogovm 改名/收敛为板子模拟器 `gogo-sim`，只负责按板子规则模拟。
3. release 附带 `gogo-sim`（替代 gogovm 资产）。

### 4.2 合并后的服务器程序 `gogo-server`

| 今天 | 合并后 |
|---|---|
| `gogoserver --domain ...`（v1 星形，接 v1 板子） | `gogo-server --domain ... --star`（星形模式显式开启；与 peer 模式互斥，启动时检查） |
| `gogopeer --peer-config F ...`（HMAC） | `gogo-server --peer-config F ...`，F 里 `security=experimental-hmac` |
| `gogopeer-tls --peer-config F ...`（mTLS） | `gogo-server --peer-config F ...`，F 里 `security=mutual-tls` |
| `gogopeer --init-peer-id DIR` | `gogo-server init-id DIR`（旧参数保留为别名） |
| `--print-limits` | `gogo-server limits [flags]`（旧参数保留为别名） |

- 星形模式也显式（`--star`），不靠"有没有 --peer-config"推断。星形模式接紧凑 identity 的 v1 板子；它的镜像来自板子 target 还是 host target 在实现时确认，冲突在启动时报错说明。
- TLS（OpenSSL）总是编进去；HMAC 只是配置项。无 OpenSSL 的构建 `make server PEER_TLS=0`，此时 `security=mutual-tls` 启动即报"this build has no TLS"。
- 帮助按任务分节：Start、Cluster、Resources、Placement、Operations、Examples。
- 旧名字 `gogoserver`、`gogopeer`、`gogopeer-tls`：一个版本内为别名（按 argv[0] 进入对应模式默认值），stderr 一行提示后续删除。错误前缀使用实际程序名（今天 gogopeer 的报错前缀是 "gogoserver:"）。
- `--workers N`：不再列入帮助；一个版本内仍接受，等于 domain 个数时静默，否则报错。
- 测试环境变量（`GOGO_SERVER`、`GOGO_DIST_SERVER`、`GOGO_PEER_SERVER`、`GOGO_PEER_TLS_SERVER`）都指向 `gogo-server`；Makefile 旧目标名保留为别名。

### 4.3 发布

- release.yml 为 linux/amd64、linux/arm64、darwin/amd64、darwin/arm64 构建 `gogo-server-<os>-<arch>`，OpenSSL 3 静态链接（macOS 无系统 OpenSSL；Linux 避免依赖发行版 libssl 版本），CI 中跑一次 mTLS 冒烟（两进程互发 Call）。
- `install.sh` 安装 `gogo`、`gogovm`（过渡期）、`gogo-server`。
- Windows：只有 `gogo` 与 `gogovm`；host target 的 `gogo run` 在 Windows 上继续用 gogovm 的能力范围，服务器能力报"needs Linux or macOS"。

## 5. 所有程序的共同约定

1. 帮助：`-h`、`-help`、`--help`、`<prog> help [<cmd>]` 都打印帮助到 stdout 并退出 0。
2. 帮助格式：一句话说明 → Usage → 参数（名字、含义、默认值）→ Examples。不使用内部术语；必须用到的（domain、.ggb）在第一次出现处用一句话解释。
3. 用法错误：一行说明错在哪 + `Run 'gogo help <cmd>' for usage.`，退出码按 cmd/gogo/exitcodes.go（用法错误 1）。
4. 参数同时接受 `-x` 与 `--x`（Go 的 flag 包已如此；C 程序补上单横线形式，现有双横线不变）。
5. 未知命令：给出最接近的命令（"did you mean"）。
6. 测试专用参数（gogovm 的 `--without`、`--fs-quota`、`--expect-ports`、`--net-fd`、`--sim-clock`、`--sizeof-*`、`--has-tls`）移到 `--help-all`，普通帮助不显示；参数本身不变。
7. 报错面向用户：先说怎么改，再说细节（CLI 分支 70affee5 / b527893d 已按此修改了 import、单文件/目录相关的报错）。

### 5.1 三层可见性（用户 2026-12-01："其他类似的问题也找找"）

每个命令、参数、子命令、环境变量归入一层：

| 层 | 出现在哪 | 判据 |
|---|---|---|
| 日常 | `gogo` 总览、`gogo help <cmd>` 正文、书的正文 | 普通用户完成常见任务需要它 |
| 高级 | `gogo help <cmd>` 末尾的 "Advanced" 小节、书第 12 章参考 | 正当的用户需求，但少见（调上限、换搜索路径、定制固件） |
| 维护/测试 | 不出现在用户帮助（`--help-all` 可见）或移到 `tools/`；只在开发者文档里 | 为测试、CI、发布流程、调试运行时本身而存在 |

审计结果（2026-12-01，main ffc0ba77）：

| 东西 | 现状 | 归类与处理 |
|---|---|---|
| `cmd/gogo-font` | 用户程序的位置 | 维护：移到 `tools/fontgen` |
| `gogo dis` | 顶层命令 | 高级：保留命令，总览里放到 Other 组末尾，说明为"调试编译器输出" |
| `gogo run` 的 `--actor-memory --memory --max-actors --max-ports --max-links --bytes-handles` | 全部列在 run 的用法行里 | 高级：移入 Advanced 小节；同时可写进 gogo.toml 的 `[vm]` 段（与 `vm.*` 配置键同名），不必每次写在命令行 |
| `gogo run --key c=pin` | 用法行里 | 高级（本机模拟 GPIO 按键） |
| `-path dirs`（build/run/env/info/flash） | 每个用法行里 | 高级：一般由 `$GOGOPATH` 或项目目录解决 |
| `-actor-identity` | build 用法行 | 删除（target 决定），一个版本内隐藏接受 |
| `-no-usb-reset`（flash/push/monitor/config/device/setup/firmware） | 每个板子命令的用法行里 | 维护：只为绕过个别 USB 适配器问题；隐藏，改为同时接受环境变量 `GOGO_NO_USB_RESET=1` |
| `gogo device usb-reset`、`device scan`、`device stats` | device 子命令 | `usb-reset` 维护（隐藏）；`scan`/`stats` 高级（板子存储诊断） |
| `gogo config keys / scan / stats` | config 子命令 | `keys` 日常（列出可设置的键）；`scan`/`stats` 维护（NVS 诊断），隐藏 |
| `gogo setup -release-url -offline -new-layout -dry-run -reflash` | setup 用法行 | 维护（发布流程测试、分区布局迁移），隐藏；日常只留 `-port -board -version -skip-wifi -yes` |
| `gogo monitor -until -reset`、`-t`（已弃用别名） | monitor 用法行 | `-until` 维护（脚本/CI），隐藏；`-reset` 高级；`-t` 不再列出 |
| `-esptool path` | flash/setup/firmware | 高级 |
| `gogo firmware -with -without -component` | firmware 用法行 | 高级（firmware 本身就是高级命令，留在其帮助正文） |
| gogovm 的 `--without --fs-quota --expect-ports --net-fd --sim-clock --host-reactor --sizeof-* --has-tls` | gogovm 帮助 | 维护/测试：`--help-all` |
| gogovm 环境变量 `GOGO_NET GOGO_UNIX_TIME_MS GOGO_TLS_STATS GOGO_TLS_*_FILE` | gogovm 帮助末行 | 维护/测试：只在开发者文档 |
| 服务器（第 3 期）`--budget`、`--rebuild-on-usr1`、`--workers` | 帮助正文 | 维护/测试：隐藏（`--workers` 兼容接受） |
| 服务器 `--limit` 的 19 个缓冲区键名 | 帮助正文整段列出 | 高级：帮助只写 "`--limit KEY=VALUE`, see `gogo-server limits` / docs"；键名在参考文档 |
| 服务器 `--peer-diag`、`--stats-ms` | 帮助正文 | 高级（运维诊断），Operations 小节 |
| build/ 下 `gogovm_mcu`、`gogovm_nofloat`、`bench_vm`、`console_ppm`… | 仓库构建产物 | 维护：不出现在用户文档 |

规则：隐藏的参数/子命令照常工作（脚本、CI、测试不变），只是不出现在用户帮助与书的正文；测试保证每个参数都有归类（帮助测试遍历 FlagSet，按层检查出现位置）。

## 6. 文档

- 新增 book 小节"Targets"（第 2 章入门里介绍，第 12 章参考里列全）：target、gogo.toml、`--target`、在电脑上试板子程序（`gogo run --target host`），编译时检查的报错样例；`gogo help target` 同文。
- book 第 12 章按 §3.4 分组重写；第 24 章服务器以 `gogo build` + `gogo-server` 为准；所有板子示例的说明改为 `gogo run`（gogo.toml 里 target = sticks3）。
- examples/ 下面向板子的示例各加一个 gogo.toml（target）；说明里给出 `gogo run`（真机）与 `gogo-sim --board <板子>`（电脑上模拟）两种用法。
- README、install.sh、`docs/peer-runtime.md`、runtime/server/README.md、PEER_SERVER.md 统一使用 `gogo-server`，一处写明旧名字的别名期；known-issues 记录别名与 `-actor-identity` 的删除计划。

## 7. 测试

- cmd/gogo：target 解析（默认 host、gogo.toml 向上查找、`--target` 覆盖、单文件、冲突与错误的 target 名）；每个 target 的 `gogo run` 路径（板子用假串口/假 esptool 测试）、板子程序在 `--target host` 下的运行与无法模拟的硬件包的编译报错；编译时 target 检查的报错；`gogo env` 显示来源；帮助与每个参数都有说明；did-you-mean；`tools/fontgen`；`-h/--help` 退出码 0。
- 编译器：按 target 选择 identity；库包 target 支持声明与检查；旧 `-actor-identity` 兼容。
- 运行时：host 运行时本机模式下现有 gogovm 用例（屏幕、按键、fs-root、tcp）通过；板子示例在 `--target host` 下的输出与今天 gogovm 一致（屏幕/按键/GPIO 示例）。
- gogo-server：三个旧名字的别名与提示；`--star` 与 peer 模式互斥检查；`init-id`、`limits` 与旧参数等价；`PEER_TLS=0` 构建拒绝 mutual-tls；全部现有星形/peer 测试改为针对 `gogo-server` 并通过。
- release：CI 构建并跑 `gogo-server` mTLS 冒烟；`install.sh` 安装三件套。
- `make test` 全绿；peer/server 的 -san/-tsan 目标在 macOS 与 Linux 通过；`make vmsize` 不变（VM 核心不应受影响）。

## 8. 分期

1. **`gogo` 帮助与约定**：基于 CLI 分支 80fddfe7 的帮助体系，按 §3.4 分组；报错修正（70affee5、b527893d）；`tools/fontgen`；§5 约定落在 `gogo` 与 `gogovm`。（可立即开始。）
2. **target**：gogo.toml、`--target`、编译时检查、identity 由 target 决定、`gogo run`（host 本机 / 板子真机）、`gogo env`、示例的 gogo.toml、文档"Targets"。host 的 `gogo run` 暂用 gogovm（仅紧凑 identity 能力），服务器能力的程序在 host 上暂时提示"use gogo-server"。
3. **`gogo-server` 合并**：一个构建、`--star`、子命令、别名、参数整理、帮助；测试与 Makefile 改指向。（等服务器异步文件 I/O 合入 main 之后再开始：两者都改 server_main.c。）
4. **host 运行时统一**：`gogo-server` 本机模式（终端屏幕/按键/GPIO 模拟/fs-root）；host 的 `gogo run` 改用它；gogovm 收敛为 `gogo-sim`；评估是否并为一个程序。
5. **发布与改名**：release / install.sh / 文档统一，known-issues 记录别名期。

## 附录 A：CLI 调查结论（2026-12-01）

- 单个 `.gg` 文件一直可以运行（相对/绝对路径、`#!` 脚本、`gogo build x.gg`）。看起来"只支持目录"是因为报错措辞：`import "fmt"` 的报错把 `(did you mean "gogo/fmt"?)` 放在最后，前面是"build root: serves only imports starting with \"<目录名>/\""。
- 规则：一个文件单独编译为 `package main`，它所在目录作为自有包的根；一个目录把其中所有 `.gg` 文件编译为同一个 `package main`；自有子包按"程序目录名/子目录"导入。
- 非 `.gg` 且非 `#!` 的文件会被当成 `.ggb` 交给 VM，报 "size is not a multiple of 4"——第 1 期改为明确报错。
