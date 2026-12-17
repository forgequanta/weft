# Weft 测试与 TDD 指南

本文档说明 Weft 的 TDD 流程、测试分层、suite 契约、测试夹具构建以及标准命令。目标环境：LoongArch64、Loongnix 25、gcc 14.2、glibc 2.43、libffi 3.4.8、zig 0.17.1。

## 1. TDD 红 → 绿 → 重构流程

每个行为按以下循环推进（任务块中测试契约任务先于实现任务）：

1. **红（Red）**：先编写可失败的测试/测试契约并运行，确认失败原因符合预期（断言失败、缺少实现、预期非 0 退出码/信号/超时），保留红态证据（任务块报告/文档）。
2. **绿（Green）**：实现最小代码使该测试通过；不顺手扩大范围。
3. **重构（Refactor）**：在测试保持通过的前提下整理代码、移除重复、补边界，再跑完整回归。

约定：

- 实现任务开始前必须确认对应测试契约/单元测试已存在且为红；禁止先实现后补测试（纯脚手架/文档任务除外）。
- `exit` 回归必须先在未修改 `my_exit` 的基线引擎上复现崩溃/超时（红，任务 2.5），再实现策略修复使同一用例通过（绿，任务 2.6），并保留基线的红测记录。
- 负向自检：测试必须能报 FAIL；`tests/initial/run_all.sh --self-check` 通过故意篡改期望值验证 harness 不是“恒通过”。

## 2. 测试分层

| 层级 | 位置 | 内容 | 入口 |
| --- | --- | --- | --- |
| unit（CTest） | `tests/unit/**/test_*.c` | 纯 weft 模块与算法：签名解析、x86 布局/位域、SysV 分类、libffi 桩、变参、注册表、回调 dispatcher、loader 策略、dlclose/dlinfo、runtime 上下文/线程/内存/fork/信号等 | `ctest --test-dir build --output-on-failure -R <正则>` |
| spike | `tests/spikes/` | 机制与外部能力验证：libffi closure、box64 基线 `libbox64`、独立 engine smoke、callback bridge、NBL 行为对照、ABI/变参实测、真实库/dynarec/Electron 信号与地址空间探针 | 对应脚本/程序（如 `tests/spikes/run_baseline.sh` 等，按任务实现） |
| initial（端到端） | `tests/initial/` | x86_64 guest `.so`（zig 编译）+ 宿主 runner，逐 case `fork` 隔离；suite 覆盖 `dummy`、`basic`、`negative`、`isa`、`abi`、`callbacks`、`registry`、`loader`、`threads`、`signals`、`memory`、`fork`、`exit`、`exit_legacy`、`deps_check` 等 | `tests/initial/run_all.sh`；单 suite `tests/initial/suites/<name>/run.sh` |
| real / compat / perf | `tests/real/`、`tests/compat/`、`tests/perf/` | 真实 `libbrowserengine-x86_64.so` 接入冒烟/soak、NBL 迁移兼容测试、性能基准（环境缺失时明确 SKIP 并记录原因） | 对应脚本，如 `tests/real/run_browser_engine.sh --smoke`、`tests/compat/test_nbl_shim_swap.sh`、`tests/perf/bench_calls.sh` |

当前已存在的 harness 文件：

- `tests/initial/README.md`：initial 测试说明。
- `tests/initial/common.h`：宿主 C 断言与 `[PASS]`/`[FAIL]` 输出宏（`TEST_PASS`、`TEST_FAIL`、`ASSERT_EQ`、`ASSERT_TRUE`、`ASSERT_STREQ`、`TEST_SUMMARY` 等）。
- `tests/initial/run_all.sh`：自动发现并运行 `suites/*/run.sh` 的 runner，含 `--self-check`。
- `tests/initial/build_guest.sh`：用 zig 交叉编译 x86_64 guest `.so`。
- `tests/initial/suites/dummy/`：不依赖 weft 的 dummy suite，用于验证 harness（`dummy.c`、`run.sh`）；其它 suite 目录由对应任务按 `tasks.md` 添加，`run_all.sh` 自动发现。
- `cmake/WeftTests.cmake`：自动收集 `tests/unit/**/test_*.c` 注册为 CTest 可执行文件并链接 `weft_core`。
- `tests/spikes/api_header_smoke.c`：仅包含头文件并取函数地址的编译烟雾测试。

## 3. 标准命令

所有命令在仓库根 `/home/wgq/workspace/weft` 执行。

### 3.1 配置与构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
```

产物位于 `build/`（当前至少生成 `build/libweft.so`；`build/libweft-engine.so` 在任务 2.2 后生成；单元测试可执行文件在 `build/tests/unit/`）。

### 3.2 单元测试（CTest）

```bash
cmake --build build -j
ctest --test-dir build --output-on-failure -R <正则>
```

示例：`ctest --test-dir build --output-on-failure -R sig`、`-R abi_layout`、`-R registry`、`-R method_stub`、`-R unit_sig`。

说明：`cmake/WeftTests.cmake` 通过 `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)` 自动注册测试，新增测试文件后重新构建即可被发现。**若当前没有任何 `tests/unit/**/test_*.c`**，配置阶段仍成功，`ctest` 会提示未找到测试（`No tests were found!!!`），此时不能把该输出当作测试通过；应检查是否已有测试文件或是否构建到了正确目录。当前仓库已有部分单元测试（如 `unit_sig_sig`、`unit_loader_policy`）。

### 3.3 initial 测试与自检

```bash
# harness 正向 + 负向（篡改期望必须 FAIL）自检
tests/initial/run_all.sh --self-check

# 运行全部已发现的 suite
tests/initial/run_all.sh
tests/initial/run_all.sh --all

# 只编译所有 suite 的夹具
tests/initial/run_all.sh --compile-only

# 运行单个 suite（名称、目录或 run.sh 路径均可）
tests/initial/run_all.sh dummy
tests/initial/suites/<name>/run.sh
tests/initial/suites/<name>/run.sh --compile

# 调试时禁用 fork 隔离
tests/initial/run_all.sh --no-fork dummy
tests/initial/run_all.sh --no-fork
```

`--self-check` 的判定：正向运行 `suites/dummy/run.sh` 必须返回 0、输出 `[PASS]` 且无 `[FAIL]`；负向运行 `suites/dummy/run.sh --tamper` 必须返回非 0 且输出 `[FAIL]`；此外还验证 `suite_failed` 会拒绝“exit 0 但输出 `[FAIL]`”“exit 0 但无任何 marker”、接受全 `[SKIP]` suite，并验证挂起 suite 会被 per-suite timeout 终止。全部满足时 `--self-check` 返回 0，否则输出 `[FAIL] self-check: ...` 并返回非 0。

负向自检手动复现：

```bash
tests/initial/suites/dummy/run.sh --tamper; echo $?
EXPECT_OVERRIDE=6 tests/initial/suites/dummy/run.sh; echo $?
```

预期均输出 `[FAIL]` 且退出码非 0。

### 3.4 环境变量

| 变量 | 默认 | 说明 |
| --- | --- | --- |
| `WEFT_BUILD_DIR` | `<repo>/build` | suite 定位 `libweft.so`、`libweft-engine.so` 等构建产物；`run_all.sh` 会导出给 suite |
| `WEFT_NO_FORK` | 未设置 | `1` 表示禁用 fork 隔离（调试）；`run_all.sh --no-fork` 会设置并传 `--no-fork` |
| `WEFT_COMPILE_ONLY` | 未设置 | `1` 表示仅编译夹具；`run_all.sh --compile-only` 会设置并传 `--compile` |
| `EXPECT_OVERRIDE` | 未设置 | dummy suite 用于篡改期望值（负向自检） |
| `WEFT_SUITE_TIMEOUT` | `180` | `run_all.sh` 每个 suite 的超时秒数（无 `timeout` 命令时跳过） |
| `ZIG` | `zig` | `tests/initial/build_guest.sh` 使用的 zig 可执行文件路径 |
| `CC` | `cc` | dummy 等宿主 fixture 的编译器 |

示例：

```bash
WEFT_BUILD_DIR="$PWD/build-alt" tests/initial/run_all.sh dummy
tests/initial/run_all.sh --compile-only
```

## 4. guest 夹具构建

x86_64 guest `.so` 统一使用 `tests/initial/build_guest.sh`（内部调用 `zig cc -target x86_64-linux-gnu -shared -fPIC -O2`）：

```bash
tests/initial/build_guest.sh <source.c> <output.so> [extra zig cc args...]
```

例如：

```bash
tests/initial/build_guest.sh tests/initial/guest_basic.c build/guest_basic.so
```

规则：

- 源文件不存在、参数不足、找不到 zig 或编译失败返回非 0（并输出 `[FAIL] build_guest: ...` 或用法到 stderr）。
- 额外参数（如 `-lm`、`-Wl,-rpath,...`、`-I...`）原样追加给 `zig cc`。
- 环境变量 `ZIG=/path/to/zig` 可覆盖编译器。
- 纯算法可移植测试可另加编译 LoongArch 原生 oracle 对照；golden 值应固定或与 LoongArch 原生对照，避免时间依赖导致 flaky。

## 5. suite 契约

每个 suite 位于 `tests/initial/suites/<name>/`，至少包含可执行 `run.sh`；guest 源在 `tests/initial/`（如 `guest_basic.c`），suite 专属 fixture 在 suite 目录内。

`run.sh` 必须遵守：

1. **输出约定**：
   - 每行以 `[PASS]` 开头表示通过项；
   - 每行以 `[FAIL]` 开头表示失败项（附原因）；
   - `[SKIP]` 可附原因（如不支持的 ISA 扩展/环境缺失）；`run_all.sh` 不计为通过项，但返回 0 且至少有一个 `[PASS]` 或 `[SKIP]` 的 suite 可接受（全 SKIP 合法；没有任何 PASS/SKIP 的空跑判为失败）。
2. **退出码约定**：所有检查通过返回 0；任一失败返回非 0。`run_all.sh` 同时检查退出码、`[FAIL]` 行数与是否有 `[PASS]`/`[SKIP]` 行，任一不满足即判定 suite 失败。
3. **`--compile`**：仅编译 fixture 并返回 0（输出 `[PASS] ...`），供测试发现/`run_all.sh --compile-only` 使用。未实现的 suite 在红态阶段也应能 `--compile` 返回 0。
4. **`--no-fork`**：可选；仅用于调试时禁用子进程隔离。`run_all.sh --no-fork` 会设置 `WEFT_NO_FORK=1` 并把 `--no-fork` 传给 suite。
5. **fork 隔离**：实际用例建议宿主 `fork()` 出子进程执行，父进程检查子进程退出码、信号（`WIFSIGNALED`）、超时以及 fd/子进程泄漏，避免单个崩溃污染整个 runner；退出/崩溃类用例必须在隔离进程中运行。
6. **环境变量**：使用 `WEFT_BUILD_DIR` 定位构建产物（默认 `<repo>/build`）；识别 `WEFT_NO_FORK` 与 `WEFT_COMPILE_ONLY`。
7. **构建 guest**：通过 `tests/initial/build_guest.sh` 或等价的 `zig cc -target x86_64-linux-gnu -shared -fPIC` 生成 guest `.so`，产物放临时目录或 `WEFT_BUILD_DIR` 下。

`run_all.sh` 判定规则：suite 返回非 0、输出包含 `[FAIL]` 行、或没有任何 `[PASS]`/`[SKIP]` 输出，均视为失败；每个 suite 受 `WEFT_SUITE_TIMEOUT`（默认 180s）限制，超时记为失败；全部通过返回 0，否则返回 1。`--all` 为兼容保留参数，等价于运行全部 suite。

## 6. 红态检查与注意事项

- 测试契约任务（如 1.4/1.5 及其它 `*_a`/red 任务）当前只要求 `run.sh --compile` 返回 0；端到端运行预期为红或 `[SKIP]`，红态输出/退出码应被记录，不应被 `--self-check` 或 CI 当成通过。
- 新增 suite 后，运行 `tests/initial/run_all.sh <suite>` 检查其能被自动发现且输出/退出码符合契约；用 `--no-fork` 在本地调试断言，但正式结果以 fork 隔离模式为准。
- 修改测试期望时，确认失败信息明确（`ASSERT_EQ` 会打印实际与期望值），并确认篡改后确实 FAIL。
- 崩溃类用例在 fork 隔离下应检查信号（如 `WIFSIGNALED` 与具体信号）而不只是退出码；超时需有上限，避免挂起测试拖死 runner。
- 回归验证：`cmake --build build -j` 后跑对应 `ctest -R ...` 与 `tests/initial/suites/<name>/run.sh`；跨模块集成后跑 `tests/initial/run_all.sh --self-check` 与 `tests/initial/run_all.sh`。
- 进程/资源卫生：退出、fork、线程、信号类测试需检查无遗留子进程、socket、fd 或线程；重复运行（如 100 次）不应泄漏或崩溃。
- legacy `my_exit` 红测（`tests/initial/suites/exit_legacy/repro.sh`）作为回归证据保留：它预期非 0/超时；不要把它当作普通 PASS 用例，也不要在修复后删除其基线记录。
