# Weft 性能、稳定性与 dynarec 问题定位（任务 7.3）

日期：2026-12-17  
宿主：LoongArch64（Loongson-3A6000，8 vCPU），Loongnix 25（Linux 6.6.52-loong64），
gcc 14.2.0，glibc 2.43，zig 0.17.1  
构建产物：沿用已有 `build/libweft.so` + `build/libweft-engine.so`（`RelWithDebInfo`；
本任务不重建 box64、不修改 `src/**` / `include/**` / CMake / `third_party/box64`）。  
box64 子模块：`third_party/box64` 当前 HEAD `e135e59fe`
（`weft-loader: prefer emulated GTK stack and skip wrapped GTK globals`，基于基线
`f9d704df57af33b0c4409cb00e9ef4cb46a2e648`）。  
真实库：`/opt/baidunetdisk/libbrowserengine-x86_64.so`（18,597,400 bytes，x86-64，
stripped）。

## 1. 交付文件与可复现命令

- `tests/perf/bench_calls.sh`：可执行性能/稳定性/可选真实库 benchmark 脚本；
  - 支持 `--compile`、`--no-fork`、`--repeat N`、`--calls N`、`--trials N`、
    `--out DIR`、`--real-engine` / `--no-real-engine`、`--skip-suites`、
    `--suites-repeat N`、`--real-calls N`、`--dynarec 0|1`、`--timeout SEC`、
    `--tamper`、`--self-check`。
  - `WEFT_BUILD_DIR` 默认 `<repo>/build`；`REAL_ENGINE_LIB` 可覆盖真实库路径；
    `CC` 可覆盖宿主编译器。
  - 默认输出保存到 `build/perf/`（或 `--out` 指定目录）：
    `bench_calls.log`（完整日志）、`bench_table.md`（性能表）、
    `bench_host_dyn{0,1}.log`、`bench_real_dyn{0,1}.log`（若运行）、
    `initial_run_all.log`。stdout 同时打印可读结果、PASS/FAIL 与摘要。
- `tests/perf/bench_host.c`：调用延迟、启动、RSS、100 次加载/调用/卸载稳定性 runner；
  只使用 `libweft.so` 公开 API，每个指标默认在独立 `fork` 子进程中运行，
  避免单 engine 配置（首次 `weft_load` 决定）互相污染，也隔离崩溃。
- `tests/perf/bench_real.c`：可选真实 `libbrowserengine-x86_64.so` 调用延迟/RSS runner
  （`browser_engine_get_version` + `browser_engine_get_param_by_id` +
  `browser_engine_free`），使用隔离临时 HOME，不修改 `/opt/baidunetdisk` 或用户 HOME；
  对真实库 fork+execve 的 x86 `netdisk_service` 辅助程序通过 `weft-exec` guest helper 启动，
  结束时只清理本进程直接子进程。
- guest fixture 复用 `tests/initial/guest_basic.c`（经
  `tests/initial/build_guest.sh` 用 zig 交叉编译到 mktemp 子目录，退出清理）。

可复现命令：

```sh
cd /home/wgq/workspace/weft

# 仅编译/链接检查 fixture
tests/perf/bench_calls.sh --compile

# 默认完整运行：解释器 vs dynarec（调用延迟/启动/RSS/100 次稳定性循环）
# + 可选真实库 benchmark + test/initial 全量 1 次 + 关键 suites 重复 3 次
# 约 41s（本机两次完整运行实测 40.8s / 41.7s），输出到 build/perf/
tests/perf/bench_calls.sh

# 快速只跑 benchmark 与 100 次稳定性（跳过 suites/真实库）
tests/perf/bench_calls.sh --skip-suites --no-real-engine

# 100 次轻量回归（可调参数）
tests/perf/bench_calls.sh --repeat 100 --skip-suites --no-real-engine

# 负向自检：篡改期望 add() 结果必须输出 [FAIL] 且返回非 0
tests/perf/bench_calls.sh --tamper --trials 1 --calls 100 --repeat 1 \
    --skip-suites --no-real-engine
# 自检脚本验证上述负向路径确实失败，成功时返回 0
tests/perf/bench_calls.sh --self-check
```

`--compile` 输出 `[PASS] perf.compile` 并返回 0；默认完整运行返回 0，输出包含
`[PASS] perf.bench_calls` 与性能表。`--self-check` 实测返回 0；直接 `--tamper`
实测返回 1 且输出多条 `[FAIL]`（如
`warmup add(3,4) returned 7, expected 43 (tamper=1)`）。

## 2. Benchmark 方法与 flakiness 控制

- **时间**：`clock_gettime(CLOCK_MONOTONIC)`；调用延迟先预热 1000 次，再跑
  `--trials 5` 轮、每轮 `--calls 20000` 次，报告每轮 ns/call 的中位数与平均值
  （及 min/max）；启动时间做 5 轮完整
  `weft_load → weft_dlopen → weft_dlsym_with_signature(add/hello) → 调用 → weft_dlclose → weft_unload`，
  报告 ms 的中位数/均值/首轮（首轮包含冷启动初始化，单列记录）。
- **dynarec 选择**：仅通过 `weft_config.dynarec = 0`（解释器）或 `1`（dynarec）选择；
  引擎不读取宿主 `BOX64_DYNAREC`，脚本也不依赖该环境变量。因为单进程引擎配置由
  首次成功 `weft_load` 决定，两个模式由脚本分别启动独立进程测量。
- **RSS**：读 `/proc/self/statm` 的 resident pages（× 页大小）换算 KiB；
  guest 单库加载后先预热 1000 次调用，再分别记录 1000 次、10000 次调用后的增量。
  稳定性 100 次循环先做 1 次 warmup 使基线包含引擎一次性映射，再测 100 次循环的
  RSS 增量；阈值设为宽松的 32 MiB（单库 1k/10k 调用）与 64 MiB（100 次循环），
  避免页缓存/分配器抖动误报，同时能捕获失控的每调用泄漏。
- **稳定性**：默认 `--repeat 100`，每个 dynarec 模式先在独立子进程执行 1 次
  warmup 循环，再执行 100 次
  `weft_load → weft_dlopen → 解析 add/hello/dup_str/free_str → 断言结果 →
  dup_str/free_str 分配释放 → weft_dlclose → weft_unload`；每次断言结果正确，
  循环前后比较 `/proc/self/fd` 数量、`/proc/self/task/<pid>/children` 直接子进程数
  与 RSS，任何失败或崩溃由父进程捕获并报 `[FAIL]`。
- **断言策略**：不设过紧的绝对时间阈值；延迟只断言结果正确、ns/call 为正且有限
  （< 1e9 ns/call）、启动时间 > 0 且 < 600s；RSS 仅用上述宽松上限；
  dynarec 与解释器的快慢仅记录为观测值，不做时间敏感性断言。
- **套件回归**：默认运行 `tests/initial/run_all.sh` 全量 1 次，并对关键 suites
  （basic/abi/callbacks/loader/threads/signals/memory/fork/exit/negative/registry/
  deps_check/isa）重复 3 次；每次检查退出码与 `[PASS]/[SKIP]/[FAIL]` 标记。
- **隔离与清理**：fixture、日志、真实库 HOME 均在 mktemp/`--out` 目录；
  真实库 benchmark 不调用 `global_init`（避免触发 x86 helper fork+execve 的副作用），
  但仍按 `tests/real` 的方式只清理本进程直接子进程；不修改系统目录或用户配置。

## 3. 实际样本结果（`tests/perf/bench_calls.sh`，2026-12-17）

默认完整运行耗时约 **40.8s**，返回 0；摘要行：
`perf summary: pass_markers=704 fail_markers=0 skip_markers=12 rc_failures=0`
（pass/fail/skip 计数包含被纳入日志的 initial suite 输出）。

### 3.1 guest `add(3,4)` / `hello()` 调用延迟

| 指标 | 解释器 `dynarec=0` | dynarec `dynarec=1` |
| --- | --- | --- |
| `add(3,4)` 中位数 | 6323.22 ns/call | 5951.03 ns/call |
| `add(3,4)` 平均值 | 6421.60 ns/call | 5991.49 ns/call |
| `add(3,4)` 范围（min–max） | 6320.80–6696.22 | 5926.30–6188.75 |
| `hello()` 中位数 | 6035.94 ns/call | 5690.15 ns/call |
| `hello()` 平均值 | 6189.62 ns/call | 5724.19 ns/call |
| `hello()` 范围（min–max） | 6018.69–6835.97 | 5680.74–5850.71 |

说明：`add`/`hello` 是很小的 guest 函数，宿主→guest 调用延迟主要被 libffi/ABI 编组、
engine 调度与 stub 路径开销占据（约 5.7–6.4 µs），因此两种后端差异不大（dynarec 约快
3–6%）。不同运行间有可见波动（例如另一次短运行解释器 `add` 中位数 6432.91 ns、
dynarec 5936.74 ns；更早一次约 8.2 / 7.8 µs），属于机器频率/调度噪声，不应把单次
数字当作严格基准；真实库上更有代表性的 guest 工作负载差异见 3.4。

### 3.2 启动时间（`weft_load → dlopen → resolve add/hello → 调用 → dlclose → unload`）

| 指标 | 解释器 `dynarec=0` | dynarec `dynarec=1` |
| --- | --- | --- |
| 中位数 | 1.267 ms | 2.014 ms |
| 平均值 | 1.786 ms | 2.541 ms |
| 首轮（含冷初始化） | 1.232 ms | 1.989 ms |
| 范围（min–max） | 1.232–3.863 ms | 1.989–4.665 ms |

dynarec 启动略慢（约 0.7–0.8 ms），与首次加载/缓存 JIT 映射相关；两者都在毫秒级。

### 3.3 RSS 与 100 次加载/调用/卸载稳定性

| 指标 | 解释器 `dynarec=0` | dynarec `dynarec=1` |
| --- | --- | --- |
| 单库 1000 次调用 RSS 增量 | 0 KiB | 0 KiB |
| 单库 10000 次调用 RSS 增量 | 0 KiB | 0 KiB |
| 100 次循环耗时 | 128.9 ms | 258.6 ms |
| 100 次循环 RSS（warmup 后 → 结束） | 14336 → 19456 KiB（+5120 KiB） | 16112 → 25712 KiB（+9600 KiB） |
| 循环前后打开 fd 数 | 4 → 4 | 4 → 4 |
| 循环前后直接子进程数 | 0 → 0 | 0 → 0 |
| 循环失败数 / 崩溃 | 0 / 无 | 0 / 无 |

观测结论：

- 单库持续 10000 次调用 RSS 增长为 0 KiB，无每调用泄漏；
- 100 次“加载-解析-分配释放-卸载”循环 fd 与子进程数量完全稳定，无崩溃、无超时；
  循环路径存在约 51–96 KiB/cycle 的 RSS 增量（dynarec 更高，主要与每次重新加载的
  JIT/引擎缓存、以及 `docs/api.md` 已说明的旧调用桩 libffi closure quarantine 保留
  少量闭包页相关），低于 64 MiB 阈值，属于当前生命周期设计下的已知保留开销，并非
  持续调用路径泄漏；文档如实记录，不将在反复 load/unload 下的 RSS 描述为恒定。

### 3.4 可选真实 `libbrowserengine-x86_64.so`（`bench_real`）

`bench_calls.sh` 默认在真实库存在时自动运行（缺失则 `[SKIP]`），结果：

| 指标 | 解释器 `dynarec=0` | dynarec `dynarec=1` |
| --- | --- | --- |
| `get_param_by_id(0)+browser_engine_free` 中位数 | 214639.89 ns/pair（约 214.6 µs） | 25558.67 ns/pair（约 25.6 µs） |
| 平均值 | 219620.07 ns/pair | 25588.91 ns/pair |
| 范围（min–max） | 205927.51–254939.71 | 25461.17–25785.18 |
| 开启后 RSS 基线（`statm`） | 35840 KiB | 71680 KiB |
| 1000 对调用后 RSS 增量 | 0 KiB | 0 KiB |
| 引擎打开/关闭前后 fd | 4 → 4 | 4 → 4 |
| 版本断言 | `1.3.7.42` | `1.3.7.42` |
| 清理直接子进程 | 0 | 0 |

真实引擎调用中 dynarec 约比解释器快 **8.4×**（25.6 µs vs 214.6 µs），符合预期：
真实 guest 函数体较大，解释执行开销显著；dynarec=1 的基线 RSS 约为解释器的 2 倍
（JIT 代码/数据映射），但 1000 对 `get_param_by_id`/`free` 循环无 RSS 增长。
（另两次观测：短运行 dyn0 209.4 µs vs dyn1 34.2 µs；第二次完整运行
dyn0 207.9 µs vs dyn1 26.0 µs；量级一致，仍有运行间波动，RSS 绝对基线也随系统
内存/页缓存状态变化，因此只对增量做断言并如实记录样本。）

真实库 smoke/soak 另行实测通过：

```sh
$ tests/real/run_browser_engine.sh --smoke
[PASS] real.version.dyn0
[PASS] real.free_loop.dyn0        # 1000 次 get_param_by_id+free，RSS 增量 0 KiB
[PASS] real.global_init_callback.dyn0  # event_cb_calls=1 type=58
[PASS] real.version.dyn1
[PASS] real.free_loop.dyn1        # 1000 次，RSS 增量 0 KiB（基线 72192 KiB）
[PASS] real.global_init_callback.dyn1
[PASS] real.browser_engine_smoke
# 返回 0

$ tests/real/run_browser_engine.sh --soak --duration 30
[PASS] real.soak.dyn0: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[PASS] real.soak.dyn1: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[PASS] real.browser_engine_soak
# 返回 0，约 65.5s（dynarec=0/1 各 30s）
```

smoke 中 `global_init` 触发 `netdisk_service` x86 helper 时，由 `weft-exec` guest helper
启动并由 runner 清理直接子进程；soak 结束后检查无遗留 `netdisk_service`/`baidunetdisk` 进程，
也未触碰已有 Xvfb（仅使用脚本自己的 `:97` 并在退出时清理）。

## 4. 稳定性与回归结果

### 4.1 100 次重复回归与重复 suites

- `bench_host` 每个模式各 100 次 `weft_load/dlopen/resolve/call/dup/free/dlclose/unload`
  循环：dynarec=0 与 dynarec=1 均 **100/100 成功**，全部返回正确结果；
  fd `4→4`，直接子进程 `0→0`，无崩溃/超时/遗留子进程。
- `tests/initial/run_all.sh` 全量运行 1 次：`Summary: 14/14 suites passed, 0 failed`。
- 关键 suites 重复 3 轮（每轮 13 个：basic/abi/callbacks/loader/threads/signals/
  memory/fork/exit/negative/registry/deps_check/isa）：3 轮均 `13/13 suites passed`
  （每轮内部各 suite 自身要求全部 PASS；`[SKIP]` 仅来自 suite 既有的可选 ISA/TLS 项）。
  日志中 `pass_markers=704 fail_markers=0 skip_markers=12`。
- `ctest --test-dir build --output-on-failure`：`100% tests passed, 0 tests failed out of 17`
  （总耗时 1.52s）。
- 最终回归确认无残留测试进程/临时目录。

### 4.2 资源观测汇总

- 打开的 fd 数：所有 benchmark 子进程、100 次稳定性循环、真实库 smoke/lifecycle 前后
  均保持不变（实测均为 `4→4`）；无 fd 泄漏。
- 子进程：guest benchmark 与 100 次循环前后直接子进程数均为 `0→0`；
  真实库 benchmark 未调用 `global_init`，`cleaned_children=0`；
  smoke 的 helper 由 runner 自行回收；soak 后无遗留 `be-server`/`netdisk_service`/socket。
- 内存：单库稳态调用 1000/10000 次 RSS 增量 0 KiB；真实库 1000 对调用增量 0 KiB；
  反复 load/unload 100 次的增量见 3.3（有界、低于宽松阈值，如实记录）。

## 5. dynarec 问题定位、结论与回退建议

### 5.1 结论：当前环境未复现旧 dynarec 崩溃

参考 `docs/spikes/real-engine-dynarec.md`（2.8）与
`docs/real-browserengine.md`（7.2）：旧 NBL/box64 记录的 dynarec 崩溃是
“自动登录后约 14–18 秒在生成代码路径 SIGSEGV”。本任务在以下场景实测
`weft_config.dynarec=1` 与 `dynarec=0` 均稳定通过、无 SIGSEGV/SIGABRT/core：

1. 最小 guest `add/hello/dup_str/free_str` benchmark（5 轮 × 20000 调用 + 100 次
   load/unload 循环 + 10000 次 RSS 调用）；
2. 真实 `libbrowserengine-x86_64.so` 调用 benchmark（版本断言 +
   `get_param_by_id`/`free` 5×200 对 + 1000 对 RSS 循环 + 正常 close/unload）；
3. `tests/real/run_browser_engine.sh --smoke`（dynarec=0/1 各含 version、
   1000 次 free loop、`global_init`/`global_uninit` 宿主回调）；
4. `tests/real/run_browser_engine.sh --soak --duration 30`（临时空 HOME、Xvfb、
   dynarec=0/1 各 30 秒，日志出现 `browser engine version: 1.3.7.42`，无 crash marker、
   无 `be-server`、无 XDG socket）。

后续在真实登录 HOME 下已复现并定位 `libkernel.so+0xd21270` 崩溃：根因为
`my_pthread_once()` 10ms 超时强制完成竞态（以及 LA64 signal spill/LBT 问题），已在
`weft-runtime-followup-fixes` 中修复（详见 `docs/architecture.md` 3.3.1 与
`docs/real-browserengine.md`）。修复后 `BE_WEFT_DYNAREC=1` 在真实 HOME 65s 与临时
HOME 45s 均无 guest fatal/SIGSEGV；本 benchmark 修复后样本（2026-12-22，
`tests/perf/bench_calls.sh --skip-suites --dynarec 1 --out /tmp/opencode/perf-follow`）：

- `add(3,4)` median 3173.72 ns/call，`hello()` median 2966.95 ns/call；
- 真实 `libbrowserengine` `get_param_by_id+free` median 18434.06 ns/pair，RSS 1000 对增长 0 KiB；
- 100 次 load/unload 稳定循环成功（fd 4→4，直接子进程 0→0，RSS 增长 4512 KiB）；
- 默认生产配置恢复 `dynarec=1`；若长时业务路径出现新崩溃仍可用 `weft_config.dynarec=0`
  显式回退，并收集崩溃日志（guest PC、ELF 路径、符号偏移、native PC、信号）后回归本
  benchmark 与 `tests/real` soak。

### 5.2 回退方式与证据

- **推荐配置回退**：将 `weft_config.dynarec` 从 `1` 设为 `0`（仅解释器）。
  引擎不读取宿主 `BOX64_DYNAREC` 环境变量，因此文档与测试中的等价回退是显式的
  `weft_config.dynarec=0`，不依赖环境变量；若上层脚本/应用原本使用
  `BOX64_DYNAREC=0`，迁移到 Weft 时应改写为 config 字段（或经工具脚本映射，
  但引擎本身不读取宿主环境）。
- 回退已验证：`bench_calls.sh --dynarec 0`、`tests/real/run_browser_engine.sh --smoke --dynarec 0`
  与 soak 的 dynarec=0 路径均通过（本任务运行结果见上）；dynarec=0 下真实引擎功能
  正确、无崩溃、fd/子进程/RSS 稳定。
- 后续修复已定位并修复真实登录 HOME 下 `libkernel.so+0xd21270` dynarec 崩溃根因
  （`my_pthread_once` 提前完成竞态）以及 LA64 信号帧/LBT 溢出问题；默认配置现为
  `dynarec=1`。修复后真实库 bench 数据见 `docs/real-browserengine.md` 与本节更新记录；
  若未来在长时业务路径发现新崩溃，可临时以 `weft_config.dynarec=0` 回退；收集崩溃日志
  （guest PC、ELF 路径、符号偏移、native PC、信号）后交引擎层修复再回归本 benchmark
  与 `tests/real` soak。

## 6. 假设与限制

- 性能数字依赖机器负载、CPU 频率与 page cache；本文件记录的是 2026-12-17 本机样本，
  只用于量级对比与回归观测，不是跨机保证。
- `add`/`hello` 微基准主要测宿主→guest 调用桩开销；真实库 3.4 更能反映 guest
  函数体解释执行与 JIT 的差异。
- 100 次 load/unload 循环的 RSS 增量包含当前设计允许保留的 JIT/引擎/分配器缓存与
  稳定 callback 记录，稳态调用路径无泄漏；验收阈值 intentionally 宽松以避免机器波动误报。
- 真实库 benchmark 依赖 `/opt/baidunetdisk`、`/usr/gnemul/lat-x86_64` 与 Xvfb
  （soak）；缺失时脚本输出 `[SKIP]` 并以 0 继续其余指标。
- 后续修复涉及 `src/**`、`include/**`、CMake、`third_party/box64`、`tests/initial/**`、
  `tests/real/**` 与相关文档；本节的旧“未修改”表述仅保留为历史任务记录语义。
