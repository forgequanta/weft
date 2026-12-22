# Weft 测试与 TDD 指南

本文档说明 Weft 的 TDD 流程、测试分层、suite 契约、夹具构建、最终测试矩阵、消毒器
SKIP 替代策略与 x87 回退解释器性能观察。目标环境：LoongArch64、Loongnix GNU/Linux 25、
GCC 14.2、glibc 2.43、libffi 3.4.8、zig 0.17.1、宿主页 16 KiB。最终验收命令、日志路径
与清洁性证据见 `docs/acceptance.md`；公开契约与已知边界见 `docs/api.md`、
`docs/exit.md`、`docs/architecture.md`。

## 1. TDD 红 → 绿 → 重构流程

每个行为按以下循环推进：

1. **红（Red）**：先写可失败测试/测试契约并运行，确认失败原因符合预期（断言失败、缺少
   实现、预期非 0 退出码/信号/超时），保留红态证据。
2. **绿（Green）**：实现最小代码使该测试通过，不顺手扩大范围。
3. **重构（Refactor）**：测试保持通过的前提下整理代码、移除重复、补边界，再跑完整回归。

约定：

- 实现任务开始前对应测试契约/单元测试应已存在且为红（纯脚手架/文档任务除外）。
- 新契约按 **bridge 透明与 Linux 生命周期** 验证合法行为：卸载/注销后的旧指针/旧
  bridge/旧调用桩调用属于调用方 UB，测试不把 UB 行为断言为安全返回、零值或必须不崩溃；
  只验证合法顺序、资源释放与重新加载。
- 负向自检：测试必须能报 FAIL；`tests/initial/run_all.sh --self-check` 通过故意篡改期望值
  验证 harness 不是“恒通过”，并实际执行真实 suite 的 `--tamper`，要求 `[FAIL]` 且非零
  退出。

## 2. 测试分层与 mock 布局

| 层级 | 位置 | 内容 | 入口 |
| --- | --- | --- | --- |
| unit（CTest） | `tests/unit/**/test_*.c` | 纯 Weft 模块与算法：签名解析/布局、SysV 分类、libffi 桩、变参、注册表、callback dispatcher、loader 策略/dlclose/dl_api、runtime 上下文/线程/内存/fork/信号、engine 加载与私有协议 | `ctest --test-dir build --output-on-failure -R <正则>` |
| spike | `tests/spikes/` | 机制与外部能力验证：libffi closure、box64 基线、独立 engine smoke、root build smoke、NBL 行为对照、ABI/真实库探针 | 对应脚本/程序 |
| initial（端到端） | `tests/initial/` | x86_64 guest `.so`/可执行文件（zig 编译）+ 宿主 runner，逐 case `fork` 隔离；新增/现有 suite：`abi`、`basic`、`callback_reregister`、`callbacks`、`deps_check`、`dummy`、`dynarec_signal`、`errno`、`exit`、`fork`、`guest_exec`、`isa`、`loader`、`memory`、`negative`、`pthread_once`、`registry`、`signals`、`threads`；`exit_legacy` 作为 `--all` 红证 extra | `tests/initial/run_all.sh`；单 suite `tests/initial/suites/<name>/run.sh` |
| real / compat / perf | `tests/real/`、`tests/compat/`、`tests/perf/` | 真实 `libbrowserengine-x86_64.so` smoke/soak、NBL 迁移兼容测试、性能基准（环境缺失明确 `[SKIP]` 并记录原因） | 对应脚本：`tests/real/run_browser_engine.sh`、`tests/compat/test_nbl_shim_swap.sh`、`tests/perf/bench_calls.sh` |
| sanitizer / stress | `tests/sanitizer/`、`tests/stress/<domain>/` | ASan+UBSan / TSan / plain 的 smoke 与 17 个 pressure/lifecycle 目标；纯 Weft/mock engine 替代未插桩 box64 引擎依赖 | `tests/sanitizer/run_sanitizers.sh`；详见第 8 章 |

当前 mock / harness 布局：

- `tests/fixtures/mock_engine/mock_engine.c`：通用 mock `libweft-engine.so` 夹具，供
  loader/context 单元测试与 `stress_exit_fork_atexit_core` 等复用；辅助头
  `mock_engine_test_helpers.h` 提供受控复制/编译/临时布局工具。
- `tests/stress/callback/hostfunc_mock_engine.h` + `tests/stress/callback/
  mock_callback_engine.c`：callback/hostfunc 并发与生命周期夹具的 mock engine 控制面
  （编译为临时 `libweft-engine.so` 与测试可执行文件同 `$ORIGIN` 布局运行）。
- `tests/stress/runtime/runtime_mock_engine.c` + `runtime_mock_harness.h`：线程池
  跨 `weft_load`/`weft_unload` 重载的 mock engine/harness 布局。
- `tests/stress/signal/signal_mock_engine.c` + `signal_mock_engine.h` +
  `signal_mock_harness.h`：信号预解析/错误路径/合法上下文并发的 mock engine 布局。
- `tests/stress/loader/loader_mock_engine.c` + `stress_mock_lifecycle.c`：loader 合法
  生命周期/关闭失败保留调用桩/IFUNC 回滚/并发不同库的 mock engine 布局；测试自身在主
  可执行文件与子进程重新执行间通过临时目录和 `$ORIGIN` 加载。
- `tests/initial/suites/`、`tests/initial/common.h`、`tests/initial/build_guest.sh`、
  `tests/initial/run_all.sh`：initial suite 与公共断言/编译/调度 harness。
- `cmake/WeftTests.cmake`：自动收集 `tests/unit/**/test_*.c` 注册 CTest；每个测试设置
  `TIMEOUT` 与 `SKIP_RETURN_CODE=77`。
- `tests/sanitizer/run_sanitizers.sh`、`tests/sanitizer/README.md`、`tests/stress/README.md`：
  消毒器入口、压力夹具约定与覆盖清单。
- `packaging/verify_package.sh`、`tests/packaging/verify_package_selftest.sh`：打包产物/
  符号/依赖/可复现性与负向自检脚本（详见 `docs/packaging.md`）。

## 3. 标准命令

所有命令在仓库根执行。

### 3.1 配置与构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
```

根 CMake 通过 `cmake/WeftEngine.cmake` 的 ExternalProject 自动配置并构建
`third_party/box64` 的 `weft-engine` target（子构建目录 `build/box64/`）；`weft` 与
`tests/unit` 显式依赖 `weft-engine`（打包脚本只读取已有产物，不重建引擎）。产物
`build/libweft.so` 与 `build/libweft-engine.so` 同目录输出以支持 `$ORIGIN` 确定性加载；
单元测试在 `build/tests/unit/`。`third_party/box64` 缺失或引擎配置/编译失败时根构建
非零失败并诊断。构建选项 `WEFT_PREBUILT_ENGINE`（复用给定预编译引擎）与
`WEFT_SKIP_ENGINE_BUILD=ON`（要求引擎产物已存在）见 `docs/architecture.md` 与
`docs/packaging.md`。

root build smoke（校验公开 16 导出、内部引擎显式允许列表的 14 个 GLOBAL/WEAK 导出；
4 个允许 LOCAL glue 由 `packaging/verify_package.sh` 校验、`$ORIGIN` 加载及
`LD_LIBRARY_PATH` 污染隔离）：

```bash
tests/spikes/run_root_build_smoke.sh build
```

干净目录验证可直接换用独立构建目录（不影响已有 `build/`）：

```bash
rm -rf /tmp/opencode/weft-build-final-clean
cmake -S . -B /tmp/opencode/weft-build-final-clean -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build /tmp/opencode/weft-build-final-clean -j"$(nproc)"
tests/spikes/run_root_build_smoke.sh /tmp/opencode/weft-build-final-clean
```

### 3.2 单元测试（CTest）

```bash
cmake --build build -j
ctest --test-dir build --output-on-failure -R <正则>
```

`cmake/WeftTests.cmake` 通过 `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)` 自动注册
`tests/unit/**/test_*.c`；新增测试文件后重新构建即可发现（`ctest --test-dir build -N`
查看列表）。最终干净构建下共 **22 个单元测试，22/22 passed、0 failed、0 CTest SKIP**；
`unit_api_method_stub` 自身汇总会单独打印 1 条内部可选 `[SKIP]` 子项，实际源码文本为：
- 存在配对引擎时：`[SKIP] real engine integration not exercised in 3.7 unit test (mock engine ops used); libweft-engine.so present, end-to-end real-engine wiring covered by 3.8/6.6`；
- 缺失引擎时：`[SKIP] libweft-engine.so not present; mock engine ops used`。

该测试以 mock engine ops 验证 stubs，端到端真实引擎接线由 E2E 套件覆盖；这是测试
可执行文件内部可选子项，不是 CTest `SKIP_RETURN_CODE=77` 的 skipped 测试，也不计为
真实引擎通过证据。

示例：`-R unit_sig_sig`、`-R abi_layout`、`-R loader_policy`、`-R registry_registry`、
`-R method_stub`、`-R engine_loading`。

CTest 超时与缺依赖 SKIP 契约：

- `cmake/WeftTests.cmake` 为每个测试设置 `TIMEOUT`（`WEFT_TEST_TIMEOUT` 默认 120 秒）；
  死锁/挂起用例被 CTest 在超时内终止并报 `Failed`/`Timeout`。
- 缺少真实引擎或 `zig` 时，纯逻辑/算法用例仍执行，真实引擎集成部分打印可审计的
  `[SKIP] <suite>: <reason>`，汇总行单列 `skipped`，进程以退出码 77 结束；CMake 将退出码
  77 配置为 `SKIP_RETURN_CODE`，CTest 显示 `***Skipped` 并单列，不计入真实集成 PASS。
- 受控缺依赖：`WEFT_FORCE_NO_ENGINE=1` 强制视为无 `libweft-engine.so`，
  `WEFT_FORCE_NO_ZIG=1` 强制视为无 `zig`（`0`/未设置不强制）。完整环境同一组正则必须
  实际执行真实集成路径并显示 `0 skipped`。
- 当前工作树不存在尚未实现的红态契约；任何失败均不能被归为环境 SKIP。

```bash
# 受控缺引擎/缺 zig 路径：相关测试应显示 ***Skipped 并列出原因
WEFT_FORCE_NO_ENGINE=1 ctest --test-dir build --output-on-failure \
  -R 'unit_(bridge_callback|loader_dlclose|runtime_thread|runtime_memory|runtime_fork|signal_forward)'
WEFT_FORCE_NO_ZIG=1 ctest --test-dir build --output-on-failure \
  -R 'unit_(bridge_callback|loader_dlclose|runtime_thread|runtime_memory|runtime_fork|signal_forward)'

# 完整环境真实执行：应为 Passed，且测试可执行文件汇总 skipped 为 0
ctest --test-dir build --output-on-failure \
  -R 'unit_(bridge_callback|loader_dlclose|runtime_thread|runtime_memory|runtime_fork|signal_forward)'
```

### 3.3 initial 测试与自检

```bash
# harness 正向 + 负向（篡改期望必须 FAIL）自检
tests/initial/run_all.sh --self-check

# 运行全部已发现的 suite
tests/initial/run_all.sh

# 最终验收模式：全部 suite + compat/真实引擎 smoke/perf/打包验收/legacy exit 红证
WEFT_BUILD_DIR=/tmp/opencode/weft-build-final-clean tests/initial/run_all.sh --all
# 可选：同时执行真实引擎 soak（默认 30s）
WEFT_BUILD_DIR=/tmp/opencode/weft-build-final-clean \
  tests/initial/run_all.sh --all --with-soak --soak-duration 30

# 只编译所有 suite 的夹具（--all 模式也会跳过 extras）
tests/initial/run_all.sh --compile-only

# 运行单个 suite（名称、目录或 run.sh 路径均可）
tests/initial/run_all.sh dummy
tests/initial/suites/<name>/run.sh
tests/initial/suites/<name>/run.sh --compile

# 以 --dynarec 0|1|both 强制缺省/未指定 dynarec 的 weft_load 走解释器/dynarec
tests/initial/run_all.sh --dynarec 1 registry
tests/initial/run_all.sh --dynarec both basic

# 自定义套件/额外检查超时（秒）
tests/initial/run_all.sh --suite-timeout 60 dummy
tests/initial/run_all.sh --all --extra-timeout 300

# 调试时禁用 fork 隔离
tests/initial/run_all.sh --no-fork dummy
tests/initial/run_all.sh --no-fork
```

补充说明：

- `--all` 除全部 suite 外依次执行：NBL 迁移兼容脚本、真实引擎 smoke
  （`tests/real/run_browser_engine.sh --smoke`，缺失环境显式 `[SKIP]`）、性能基准
  （`tests/perf/bench_calls.sh --skip-suites --no-real-engine`）、打包验收（缺
  `build/libweft*.so` 显式 `[SKIP]`）、legacy exit 红证检查（缺 legacy
  `build/box64/libbox64.so` 显式 `[SKIP]` 且不重建 box64）。extras 单独打印
  `Extras summary: passed/skipped/failed`，任一 suite 或 extra 失败整体非零。
- 每个 suite `run.sh` 自包含 per-case `waitpid` 超时与进程组清理（直接执行单 suite 遇
  guest 死循环也会超时失败）；`run_all.sh` 使用 `setsid` + 进程组 kill 终止超时 suite，
  为每个 suite 提供受控 `TMPDIR`，退出/失败/超时后清理受控临时目录（`exit_legacy`
  红证诊断输出例外保留在 `$OUT_DIR`/`WEFT_EXIT_LEGACY_OUT`）。
- `--dynarec` 的临时 `LD_PRELOAD` 拦截器只改写 `weft_load(NULL)` 或
  `cfg->dynarec == -1`，不绕过显式 `cfg.dynarec=0/1`（及非法值）配置，并输出
  `[INFO] dynarec_interposer: ...` 审计行。
- `--self-check` 判定：正向 `dummy` 返回 0/`[PASS]`；负向 `--tamper` 返回非 0 且
  `[FAIL]`；真实 suite `abi`/`callbacks`/`loader`/`deps_check` 的 `--tamper` 均非 0 且
  `[FAIL]`；`suite_failed` 拒绝“exit 0 但输出 `[FAIL]`”“exit 0 无 marker”、接受全
  `[SKIP]` suite；挂起 suite 被 per-suite timeout 终止；全部满足时返回 0。

### 3.4 环境变量与构建选项

| 变量 | 默认 | 说明 |
| --- | --- | --- |
| `WEFT_BUILD_DIR` | `<repo>/build` | suite 定位 `libweft.so`、`libweft-engine.so` 等产物；`run_all.sh` 导出给 suite |
| `WEFT_NO_FORK` | 未设置 | `1` 禁用 fork 隔离（调试）；`run_all.sh --no-fork` 会设置 |
| `WEFT_COMPILE_ONLY` | 未设置 | `1` 仅编译夹具；`run_all.sh --compile-only` 会设置 |
| `EXPECT_OVERRIDE` | 未设置 | dummy suite 篡改期望值（负向自检） |
| `WEFT_SUITE_TIMEOUT` | `180` | `run_all.sh` 每个 suite 超时秒数；优先 `setsid` 独立进程组并 `kill` 整组 |
| `WEFT_EXTRA_TIMEOUT` | `600` | `run_all.sh --all` 每个额外检查超时秒数 |
| `WEFT_CASE_TIMEOUT` | 各 runner 默认 | 多数 suite runner per-case 超时覆盖（约 10–25s 有界） |
| `TMPDIR` | `/tmp` | 测试/脚本受控临时根；`run_all.sh` 为每 suite 设独立子目录并清理；`exit_legacy` 红证输出例外 |
| `ZIG` | `zig` | `tests/initial/build_guest.sh` 使用的 zig 路径 |
| `CC` | `cc` | 宿主 fixture 与 sanitizer probe/构建编译器 |
| `WEFT_FORCE_NO_ENGINE` | 未设置 | 单元测试受控验证：`1` 视为缺少 `libweft-engine.so`，真实引擎集成 SKIP（77） |
| `WEFT_FORCE_NO_ZIG` | 未设置 | 单元测试受控验证：`1` 视为缺少 `zig`，依赖 guest 夹具的集成 SKIP（77） |
| `WEFT_TEST_TIMEOUT` | `120` | CMake/CTest 缓存变量：每单元测试 `TIMEOUT` 秒数 |
| `WEFT_TEST_SKIP_RETURN_CODE` | `77` | CMake/CTest 缓存变量：可审计 SKIP 退出码 |
| `WEFT_SANITIZER` | 空 | CMake 缓存变量：`asan-ubsan`/`tsan`/`OFF` |
| `WEFT_SANITIZER_BUILD_ROOT` | `<repo>/build-sanitizer` | sanitizer 脚本按 kind 创建构建目录的根（也可 `--build-root`） |
| `WEFT_STRESS_ITERS` | 夹具默认 | 部分 `tests/stress/**` 迭代次数覆盖 |
| `WEFT_LIBWEFT` / `WEFT_ENGINE_PATH` | 当前构建产物 | 部分真实引擎压力夹具覆盖 `libweft.so`/`libweft-engine.so` 路径 |
| `WEFT_EVENT_LOG` / `WEFT_MEMORY_FAULT_SYMBOL` | 夹具默认 | 部分 suite 的事件日志/故障符号覆盖（按各 suite 脚本/runner 说明） |

示例：

```bash
WEFT_BUILD_DIR=/tmp/opencode/weft-build-final-clean tests/initial/run_all.sh dummy
tests/initial/run_all.sh --compile-only
```

### 3.5 sanitizer（ASan+UBSan / TSan）与压力矩阵

入口脚本：

```bash
# 默认：ASan+UBSan 与 TSan 最小并发/生命周期 smoke
tests/sanitizer/run_sanitizers.sh

# 全量压力矩阵（tests/stress/**/stress_*.c 自动发现为 17 个目标）
tests/sanitizer/run_sanitizers.sh --stress --build-root /tmp/opencode/weft-san tsan
tests/sanitizer/run_sanitizers.sh --stress --build-root /tmp/opencode/weft-san asan-ubsan

# 普通（未插桩）构建运行同一组目标
tests/sanitizer/run_sanitizers.sh --stress --plain --build-root /tmp/opencode/weft-san
```

- 构建目录默认 `build-sanitizer/<kind>/`（`--build-root` 或
  `WEFT_SANITIZER_BUILD_ROOT` 覆盖）；只构建所选目标，不重建 `build/` 或独立 clean build。
- `WEFT_SANITIZER=asan-ubsan|tsan` 仅对 `weft_sanitizer_core` 与 smoke/`stress_*` 目标
  施加 sanitizer flags；发布用 `weft_core`/`libweft.so` 不插桩，独立 `libweft-engine.so`
  （box64）按设计也不插桩。
- 目录/命名约定见 `tests/stress/README.md`：`tests/stress/<domain>/stress_<case>.c` 自动
  注册为 `stress_<domain>_<case>`；输出 `[PASS]`/`[FAIL]`、有界运行、遵循 `TMPDIR`。
- 入口脚本识别 fixture 的平台/环境 `[SKIP]` 返回码 77：单列 `[SKIP]`，不计 PASS；摘要为
  `passed=... skipped=... failed=...`，仅在存在 FAIL 时返回非零。
- 本宿主 LoongArch64 + GCC 14.2 同时支持 ASan+UBSan 与 TSan（脚本先以最小线程化 probe
  验证）。若其它主机缺少 sanitizer runtime，脚本输出明确 `[SKIP] sanitizer.<kind>: ...`
  与编译器日志并返回非零，不伪装通过；应换支持 runtime 的 `CC`（如 `CC=clang`）重跑或
  记录平台限制与替代验证。
- 直接 CMake/CTest 入口（以 ASan+UBSan 为例）：

```bash
cmake -S . -B build-sanitizer/asan-ubsan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DWEFT_SANITIZER=asan-ubsan
cmake --build build-sanitizer/asan-ubsan \
  --target weft_sanitizer_smoke_concurrency_lifecycle -j
ctest --test-dir build-sanitizer/asan-ubsan --output-on-failure -R weft_sanitizer_smoke
```

## 4. guest 夹具构建

x86_64 guest `.so` 统一使用 `tests/initial/build_guest.sh`（内部调用
`zig cc -target x86_64-linux-gnu -shared -fPIC -O2`）：

```bash
tests/initial/build_guest.sh <source.c> <output.so> [extra zig cc args...]
```

例如：

```bash
tests/initial/build_guest.sh tests/initial/guest_basic.c build/guest_basic.so
```

规则：

- 源文件不存在、参数不足、找不到 zig 或编译失败返回非 0（输出 `[FAIL] build_guest: ...`
  或用法到 stderr）。
- 额外参数（如 `-lm`、`-Wl,-rpath,...`、`-I...`）原样追加给 `zig cc`。
- `ZIG=/path/to/zig` 可覆盖编译器。
- 可移植算法测试可加编译 LoongArch 原生 oracle 对照；golden 值固定或与原生对照，避免
  时间依赖导致 flaky。

## 5. suite 契约

每个 suite 位于 `tests/initial/suites/<name>/`，至少包含可执行 `run.sh`；guest 源在
`tests/initial/`，suite 专属 fixture 在 suite 目录内。

`run.sh` 必须遵守：

1. **输出约定**：每行以 `[PASS]` 表示通过项；`[FAIL]` 表示失败项（附原因）；`[SKIP]`
   可附原因（工具链/环境限制）。`run_all.sh` 不计 `[SKIP]` 为通过，但返回 0 且至少有一个
   `[PASS]` 或 `[SKIP]` 的 suite 可接受（全 SKIP 合法；没有任何 PASS/SKIP 的空跑失败）。
2. **退出码约定**：所有检查通过返回 0；任一失败返回非 0。`run_all.sh` 同时检查退出码、
   `[FAIL]` 行数与是否有 `[PASS]`/`[SKIP]` 行。
3. **`--compile`**：仅编译 fixture 并返回 0（输出 `[PASS] ...`），供 `--compile-only` 与
   测试发现使用。
4. **`--no-fork`**：可选；仅调试时禁用子进程隔离。`run_all.sh --no-fork` 设置
   `WEFT_NO_FORK=1` 并传 `--no-fork`。
5. **fork 隔离**：实际用例建议宿主 `fork()` 子进程执行，父进程检查退出码、信号
   （`WIFSIGNALED`）、超时与 fd/子进程泄漏。
6. **环境变量**：使用 `WEFT_BUILD_DIR` 定位产物（默认 `<repo>/build`）；识别
   `WEFT_NO_FORK` 与 `WEFT_COMPILE_ONLY`。
7. **构建 guest**：通过 `tests/initial/build_guest.sh` 或等价 zig 命令生成 guest `.so`，
   产物放临时目录或 `$WEFT_BUILD_DIR` 下。
8. **超时与进程组**：所有 `waitpid` 有 per-case deadline；child/parent 使用 `setpgid`
   建立独立进程组，超时或 child 被信号终止后 `kill(-pid, SIGKILL)`（忽略 `ESRCH`）并
   回收，不留下 guest 孙进程。
9. **临时目录**：硬编码 `/tmp/...` 禁止作为测试临时根；除 `exit_legacy/repro.sh` 保留
   红证诊断外，使用 `TMPDIR` + `mktemp`/`mkdtemp`/`mkstemp` 创建并在成功/失败/信号/崩溃
   路径清理。`mktemp` 失败显式 `[FAIL]` 并退出非零。
10. **SKIP 可审计**：所有 `[SKIP]` 必须带明确原因（工具链/环境不支持），不得用 SKIP
    掩盖断言失败；真实引擎/工具链可用时的正向验收必须实际执行而非 SKIP。

`run_all.sh` 判定规则：suite 返回非 0、输出含 `[FAIL]` 行、或没有任何 `[PASS]`/`[SKIP]`
输出，均失败；每个 suite 受 `WEFT_SUITE_TIMEOUT`/`--suite-timeout`（默认 180s）限制，超时
终止整个 suite 进程组并记失败；全部通过返回 0。

## 6. 测试编写注意事项

- 新 suite 加入后用 `tests/initial/run_all.sh <suite>` 检查自动发现与输出/退出码契约；
  `--no-fork` 仅用于本地调试，正式结果以 fork 隔离模式为准。
- 修改期望时确认失败信息明确（`ASSERT_EQ` 打印实际/期望值），并确认篡改后确实 FAIL。
- 崩溃类用例在 fork 隔离下检查信号（`WIFSIGNALED` 与具体信号）而非仅退出码；`fork`
  suite 的 vfork/clone 子进程被任意信号（含 SIGSEGV）杀死一律 FAIL，只有显式返回不支持
  才允许 `[SKIP]`；崩溃诊断必须同时包含 guest PC、guest ELF 路径与故障符号及非零偏移
  （`signals` 与 `memory` 标准一致；`memory` 故障符号可用
  `-DWEFT_MEMORY_FAULT_SYMBOL=...` 或 `WEFT_MEMORY_FAULT_SYMBOL` 覆盖，默认
  `mem_access_illegal`）；raw `weft_dlsym` 地址必须断言不是可直接调用的宿主函数指针。
- 生命周期测试遵守新契约：只覆盖合法顺序/静默卸载/正常 reload 与关闭失败保留；不要
  重新引入“旧指针返回安全错误/零值/不崩溃”或跨线程并发最终卸载的重叠断言。
- 进程/资源卫生：退出、fork、线程、信号类测试检查无遗留子进程、socket、fd 或线程；
  重复运行不应泄漏或崩溃。
- legacy `my_exit` 红证（`tests/initial/suites/exit_legacy/repro.sh`）精确匹配旧
  `libbox64.so` 基线行为（SIGSEGV/SIGBUS、隐藏崩溃标记或超时）；默认 clean CMake
  构建不生成 `libbox64.so`，该 extra 在缺少基线时明确 `[SKIP]` 且不重建 box64。

## 7. 关键端到端覆盖矩阵（新契约）

`tests/initial/**` 下表用例均通过 `libweft.so` + `libweft-engine.so` 与真实 x86_64
guest `.so` 执行（非 mock-only）；CTest/sanitizer 仅作补充证据，不替代真实 E2E 结论。
环境/工具链缺失的 `[SKIP]` 由用例带原因输出，不计入 PASS。完整最终结果见
`docs/acceptance.md`。

| # | 验收能力 | 真实 E2E 用例/命令（`WEFT_BUILD_DIR=/tmp/opencode/weft-build-final-clean`） | 结果/证据与说明 |
| --- | --- | --- | --- |
| 1 | Bridge 透明性/ABI 调用等价 | `callbacks` suite（`callbacks.scalar`/`float`/`string`/`struct`/`inout`/`reenter`/`threads`/`null_error` 等）；`abi` suite（`abi.hello`/`float_*`/`struct_*`/`union`/`inout`/`long_double`/`va_*` 等）；单元 `unit_bridge_callback`、`unit_bridge_callback_abi_consistency_43`、`unit_abi_*` | **PASS**（callbacks 13/13、abi 41/41）；经 bridge 的参数传递/返回值/错误/重入与按同签名直接宿主调用一致；`abi.va_list_a_rejected` 验证不支持签名显式错误 |
| 2 | `register_hostfunc_with_callback_arg` 变参真实调用 | `callbacks.vaargs`（guest `cb_va_arg` 传 guest x86_64 `va_list`，host 回调读 `int`/`double` 返回 230；校验 callback 次数/选中 `fmt` 参数/越界索引拒绝）；`unit_bridge_vaargs_policy`、`unit_abi_vaargs` | **PASS**（callbacks 13/13）；真实 `weft_register_hostfunc_with_callback_arg` + 真实引擎回调桥，不是 mock-only |
| 3 | 注销解析可见性与立即失效 | `registry.unregister_resolution.{interp,dynarec}`、`registry.public_api`、`callbacks.unregister`；单元 `unit_registry_registry`、`unit_bridge_callback_lifecycle` | **PASS**（registry 33/33、callbacks 13/13）；注销后按名字解析失败、不回退旧入口；旧指针/旧 bridge 调用按 UB 注释不作为安全返回断言 |
| 4 | 关闭失败保留调用桩与合法关闭 | 单元 `unit_loader_dlclose`（mock 故障注入：最终 `dlclose` 失败保留 handle/解析可见性/显式桩，非最终/无关/共享依赖不误清理）；压力 `stress_loader_mock_lifecycle`（explicit+global stub retention、retry success、unrelated/non-final close、IFUNC LINKMAP/resolver-call rollback、并发不同库）；真实 E2E `loader.dlclose_dependency`、`loader.global_stub_shared_dependency`、`loader.global_hostfunc_pseudo`、`loader.unload_stub_lifetime`、`threads.target_unloading_isolation`、`threads.global_stub_unload_lifetime` | **PASS**；真实引擎关闭失败路径由 mock engine/故障夹具覆盖 API 逻辑并验证失败后既有桩可继续调用；成功最终关闭释放对应桩并允许 reload，旧桩误用仅文档边界说明 |
| 5 | 合法重载/资源释放/上下文生命周期 | `basic` suite（`basic.load_unload`/`repeated_dlopen_dlclose`/`unload_cleans_handles`）、`threads` suite（`threads.pool_reload_after_unload`/`worker_exit_after_unload`/`active_call_then_unload`/`slow_worker_quiesced_unload`/`unload_commit_many_threads`/`dlclose_concurrent_same_path_dlopen`）、`loader.wrapped_resource_cycle`/`loader.realloc_fini_reentry`、`unit_runtime_context`、`unit_runtime_thread` | **PASS**（basic 7/7、threads 32/32、loader 46/46 通过项、unit 22/22）；调用方静默后最后 `weft_unload` 直接清理并释放资源，无 active pin/BUSY 等待协议；`threads.active_call_then_unload` 等只在 stop/join 后卸载 |
| 6 | hostfunc/registry 合法并发 | `callbacks.threads`、`callbacks.concurrent_registry`（4 host 线程真实 guest→host 分发 6k 次 + 300 轮不同条目注册/注销）、`registry.threaded`、`registry.public_api`；压力 `stress_callback_bridge_contract`/`stress_callback_lifecycle`/`stress_bridge_registry_lifecycle`/`stress_callback_hostfunc_concurrent` | **PASS**（callbacks 13/13、registry 33/33；压力 plain/ASan/TSan PASS）；并发注销/分发同一条目属调用方 UB 不测试，覆盖不同条目合法并发与锁外回调 |
| 7 | 默认策略/搜索路径隔离与 75 项共享表 | `loader.explicit_paths_isolation`、`loader.explicit_paths_origin_rpath`、`loader.env_not_searched`、`loader.default_env_not_searched`、`loader.blank_paths_use_default`、`loader.explicit_path_libc_wrapped`、`loader.runtime_category_libstdcxx`/`libgcc`、`loader.direct_engine_policy`（75 项 root policy 与 box64 默认表逐项一致，`libxcb-render*` emulated）；`registry` 优先级两类 dynarec；`unit_loader_policy` | **PASS**（loader 46/46 通过项、2 工具链 SKIP；unit policy PASS）；`library_paths` 显式隔离宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD`/`BOX64_*`/`SDL_VIDEO_GL_DRIVER`；共享头 `include/weft_default_policy_table.h` 为单一来源，无公开强制分类配置 |
| 8 | 依赖引用/NODELETE/NOLOAD/flags | `loader.refcount`、`loader.dlclose_dependency`、`loader.noload_nodelete`、`loader.flags_lazy_local_deepbind`、`loader.atfork_release`/`atfork_nodelete`/`atfork_refs`、`loader.path_alias_close_busy`/`path_alias_independent`、`threads.dlopen_refcount_nodelete_tls` | **PASS**；覆盖重复引用、依赖析构时机、NODELETE 保持映射、NOLOAD 查询、路径别名同库互斥/不同库独立，以及真实引擎 `unit_loader_dlclose` |
| 9 | 信号宿主 handler 链/条件恢复/合法生命周期 | `signals` suite（`signals.host_sigusr1_sigterm_preserved`、`guest_async_handler_restored`、`host_dispatch_live_handler`、`emit_signal_siginfo_uc_*`、`host_sigsegv_chain`、`host_sigsegv_after_unload`、`guest_siginfo_handler_uc`、`crash_log_diagnostics` 等）；单元 `unit_signal_forward`；压力 `stress_signal_*`（mock engine） | **PASS**（signals 15/15）；宿主 handler 共存、条件恢复与链式转发正确；公开快路径无锁/无分配/无 `dlopen`/无格式化；不宣称 box64 内部路径完全 async-signal-safe |
| 10 | 内存边界/`madvise` 4 KiB+16 KiB/`brk` | `memory` suite（`map_fixed_*`、`madvise_host_*`、`madvise_guest_allowed`/`edges`、`brk_*`、`premap_aslr`）；单元 `unit_runtime_memory`（含受控 `box64_pagesize=4096` 分支：宿主/ELF/file 拒绝、两阶段私有清零、非法页大小 fail-closed） | **PASS**（memory 19/19）；4 KiB 与 16 KiB 宿主页统一逐 guest 页校验，不支持页大小显式 fail-closed，无弱路径 |
| 11 | fork/atfork 快照与并发保护 | `fork` suite（`fork.atfork_pthread`/`atfork_register`、`fork.atfork_concurrent_register_unload_fork` 300 次注册+并发 fork+卸载移除、`fork.atfork_single_registration`、`guest_vfork_child_call`/`clone_child_call`、`parent_after_cases`）；单元 `unit_runtime_fork`（`test_preallocated_atfork_no_heap`、并发注册、回调顺序/注销）；压力 `stress_exit_fork_atexit_core` | **PASS**（fork 14/14、unit fork PASS、stress plain/ASan/TSan PASS）；root fork 不可变引用计数快照无 atfork 堆分配；guest atfork 表锁/快照/卸载移除；旧子表丢弃为文档化 child 残留边界 |
| 12 | 多线程退出/TLS 清理/atexit 并发 | `exit` suite（`exit.multithread`、`host_concurrent`、`multithread_cleanup_race`、`multithread_atexit_register`、`cxa_finalize_multithread`/`while_register`、`reentrant`、`tls_dtor_before_dso_close`/`registered_in_fini`）；`threads.mt_tls_cleanup_race`/`fini_tls_cleanup`；压力 `stress_exit_cleanup`（真实引擎 ASan/plain）与 `stress_exit_fork_atexit_core`（TSan 替代） | **PASS**（exit 21/21、threads 32/32；stress ASan/plain PASS、TSan 替代 PASS）；TLS 析构仅 owner 线程执行，最终卸载先当前线程目标 ELF TLS 析构再 unmap |
| 13 | x87/long double 精度与 LA64 回退正确性 | `abi.x87_precision_cw`、`abi.long_double`、`isa.x87_longdouble`、`unit_abi_layout`/`unit_abi_classify`/`unit_bridge_callback`；见 8.4 性能观察 | **PASS**；精度/舍入/NaN 位处理按契约通过，LA64 dynarec 对 x87 回退解释器保证精度，性能取舍非门禁 |
| 14 | dynarec=1 加载/调用/卸载 | `registry` 每用例同时 `interp` 与 `dynarec` 两轮；`loader.wrapped_resource_cycle`；`unit_loader_dlclose`（dynarec=0/1）；真实 `libbrowserengine` smoke/soak dynarec=0/1 | **PASS**；真实库 smoke/soak 两种 dynarec 均无 crash/be-server/socket |

### 7.1 最终基线（干净构建与 SKIP 列表）

最终干净构建 `/tmp/opencode/weft-build-final-clean`（标准默认 CMake
`RelWithDebInfo`，完整 box64 `weft-engine` ExternalProject 构建）：

- `ctest --test-dir /tmp/opencode/weft-build-final-clean --output-on-failure`：
  **22/22 passed、0 failed、0 CTest SKIP**（日志 `/tmp/opencode/g8b-ctest.log`）。
- `WEFT_BUILD_DIR=/tmp/opencode/weft-build-final-clean tests/initial/run_all.sh --all`：
  **14/14 suites passed、0 failed**；**Extras: 4 passed、1 skipped、0 failed（total 5）**
  （日志 `/tmp/opencode/g8b-run-all.log`）。
- 单 suite 通过项：abi 41、basic 7、callbacks 13、deps_check 7、dummy 2、exit 21、
  fork 14、isa 23（+1 SKIP）、loader 46（+2 SKIP）、memory 19、negative 6、registry 33、
  signals 15、threads 32。
- 合法 SKIP 单列表（均为工具链/环境限制，不计 PASS）：
  - `isa.tls_local_exec`：工具链拒绝 x86_64 DSO 中 `R_X86_64_TPOFF32` local-exec TLS；
  - `loader.compile.tls_local_exec`：同上，链接阶段拒绝 local-exec TLS；
  - `loader.tls.local_exec`：工具链无法在 DSO 中生成 local-exec TLS；
  - `run_all.extra.legacy.exit_red`：clean CMake 构建不生成
    `build/box64/libbox64.so`，脚本不重建 box64，因此显式 SKIP；红证基线检查保留。
- extras：`compat`（shim wrapper/错误、`shim.callback_unregister_contract`、
  shutdown/reload、basic/vaargs/bad signature/errors/repeat load-unload）、`real.smoke`
  （真实 `libbrowserengine-x86_64.so` dynarec 0/1）、`perf`（`add`/`hello`/startup/RSS/
  100 次 load-unload stability）、`packaging.verify`（13 checks）均 PASS；另单独执行
  30s soak dynarec=0/1 PASS（`/tmp/opencode/g8-real-soak30.log`）。
- `tests/spikes/run_root_build_smoke.sh <clean-build>` 验证 16 个公开导出、引擎显式
  允许列表的 14 个 GLOBAL/WEAK 导出（当前列表 14 项接口）、`$ORIGIN` 加载与宿主环境
  变量隔离；其中 LOCAL glue（`calloc`/`dlopen`/`dlsym`/`free`）不在 root smoke 的
  14 导出计数内，由 `packaging/verify_package.sh`（13 checks PASS）单独校验。
  本次 clean build 实际运行：

  ```bash
  TMPDIR=/tmp/opencode bash tests/spikes/run_root_build_smoke.sh \
    /tmp/opencode/weft-build-final-clean
  ```

  PASS（rc=0，日志 `/tmp/opencode/g8b-root-smoke.log`）：`exports:
  libweft.so=16 libweft-engine.so=14 (explicit allowlist)`、`$ORIGIN` 加载/卸载成功、
  缺少同目录引擎时拒绝经 `LD_LIBRARY_PATH` 加载。

## 8. ASan+UBSan / TSan / Plain 矩阵与 x87 性能观察

### 8.1 环境与构建布局

- 环境：LoongArch64（Loongnix GNU/Linux 25），内核 `6.6.52-loong64`，GCC `14.2.0-19`，
  GNU ld 2.44，CMake 3.31.6，bash，宿主页 16 KiB；libasan/libubsan/libtsan 可用
  （消毒器 probe 均通过）。
- 消毒器仅作用于 `weft_sanitizer_core` 与 smoke/`stress_*` 目标；`libweft.so` 与独立
  `libweft-engine.so` 不插桩。真实引擎夹具在 ASan+UBSan/plain 下验证真实 `libweft.so` +
  引擎路径；TSan 下未插桩 box64/JIT/信号 runtime 不能共存的目标显式 SKIP（不计 PASS），
  并由纯 Weft/mock engine 目标在 TSan 下覆盖。最终日志保留在 `/tmp/opencode/`：
  `g8c-final-plain.log`、`g8c-final-asan.log`、`g8c-final-tsan.log`、
  `g8-san-smoke-san.log`、`g8-san-smoke-plain.log`、`g8-x87-bench.log`。

### 8.2 实际命令与最终结果

```bash
# 默认 smoke（ASan+UBSan 与 TSan 最小并发/生命周期）
tests/sanitizer/run_sanitizers.sh
# -> sanitizer summary: passed=2 skipped=0 failed=0（RC=0；ASan+UBSan + TSan 各 1）
tests/sanitizer/run_sanitizers.sh --plain
# -> sanitizer summary: passed=1 skipped=0 failed=0（RC=0）

# ASan+UBSan 全量压力矩阵（17 个 stress_* 目标）
tests/sanitizer/run_sanitizers.sh --stress asan-ubsan
# -> RC=0：passed=17 skipped=0 failed=0；无 heap-use-after-free/buffer-overflow/UBSan 报告

# TSan 压力矩阵（修正后最终矩阵）
tests/sanitizer/run_sanitizers.sh --stress tsan
# -> RC=0：passed=13 skipped=4 failed=0；SKIP 单列不计 PASS；无 TSan race report

# 普通（未插桩）对照
tests/sanitizer/run_sanitizers.sh --stress --plain
# -> RC=0：passed=17 skipped=0 failed=0
```

### 8.3 压力矩阵（17 个 `stress_*` 目标）

| 目标 | 覆盖能力 | ASan+UBSan | TSan | Plain | 说明/替代 |
| --- | --- | --- | --- | --- | --- |
| `stress_abi_engine_reentrant` | 真实引擎嵌套 guest↔host、TLS resize、deferred signal、卸载重载 | PASS | SKIP (77) | PASS | TSan 不能与未插桩 box64 engine/JIT 信号路径共存；替代为 ASan+UBSan/plain + 纯 Weft TSan 栈/ABI 夹具（`stress_abi_large_stack_args`、`stress_stack_engine_stack_bounds`） |
| `stress_abi_large_stack_args` | 256 参数（250 栈槽）+ 16 KiB by-value 结构体解包，4 线程并发 | PASS | PASS | PASS | 每线程 30 次迭代，含保护页边界 |
| `stress_bridge_alternate_concurrent` | 并发 alternate 不可变快照读/写与 `cleanAlternate` 回收 | PASS | PASS | PASS | 4 readers + 2 writers，writer 每轮发布唯一 key 快照；直接编译 box64 `alternate.c` 并检查映射一致性与清理 |
| `stress_bridge_registry_lifecycle` | 并发 registry dispatch 与注销/重读生命周期 | PASS | PASS | PASS | 300 轮、1200 dispatches；纯 Weft/mock callback engine |
| `stress_callback_bridge_contract` | bridge 透明性、ABI 一致性、注销解析可见性、dl_api ops 生命周期 | PASS | PASS | PASS | 含 fork 子进程隔离；纯 Weft/mock callback engine |
| `stress_callback_hostfunc_concurrent` | 并发 hostfunc 注册/注销/分发/解析（不同条目） | PASS | PASS | PASS | 4 个并发 worker ×120 轮（每轮 register/resolve/dispatch/unregister，各 480 次；日志 `iterations=120 registers=480 unregisters=480 dispatches_ok=480 resolves_ok=480`）；mock callback engine |
| `stress_callback_lifecycle` | registry/state 生命周期、在途 dispatch 与 destroy | PASS | PASS | PASS | 300 轮；纯 Weft/mock callback engine |
| `stress_exit_cleanup` | 真实 guest 并发 exit/atexit/`__cxa_finalize` | PASS | SKIP (77) | PASS | TSan 与未插桩 box64 信号/exit 路径冲突；替代为 ASan+UBSan/plain + TSan `stress_exit_fork_atexit_core` |
| `stress_exit_fork_atexit_core` | 纯 Weft/mock engine fork/atfork、child atexit/unload | PASS | PASS | PASS | 10 轮 atfork 注册/顺序与子进程 atexit unload；TSan 覆盖 fork/atexit 核心 |
| `stress_loader_engine_unload` | 真实引擎合法 load/dlopen/dlsym/dlclose/unload 循环 | PASS | SKIP (77) | PASS | 12 个合法周期；TSan 替代为 `stress_loader_mock_lifecycle` |
| `stress_loader_mock_lifecycle` | 纯 Weft loader + mock engine：合法 reload cycles、关闭失败保留显式/全局桩与重试、无关/非最终 close、IFUNC LINKMAP 与 resolver-call 回滚、并发不同库 open/resolve/call/close | PASS | PASS | PASS | 重点覆盖新契约关闭失败保留桩与合法生命周期；TSan 下覆盖 loader 契约且不依赖未插桩引擎 |
| `stress_loader_old_stub` | 真实引擎 8 轮合法 reload/stub cycles 与 5 轮 IFUNC rollback | PASS | SKIP (77) | PASS | 只验证合法顺序/资源释放与回滚；TSan 替代为 `stress_loader_mock_lifecycle` |
| `stress_runtime_threadpool_reload` | 持久 host 线程池跨 12 轮 context load/unload 注册/分发/注销 | PASS | PASS | PASS | 4 线程池、192 ops；runtime mock harness |
| `stress_signal_signal_fastpath` | 信号 bridge 预解析、valid/error 路径无锁/无分配/无 `dlopen`/无格式化 | PASS | PASS | PASS | sanitizer 构建关闭与运行时冲突的 malloc/format interposer，计数由 plain 完整验证；signal mock engine |
| `stress_signal_signal_lock_deadlock` | 持 registry 锁时信号错误路径不自锁/不格式化 | PASS | PASS | PASS | fork 子进程超时隔离；signal mock engine |
| `stress_signal_signal_unload_race` | 合法上下文下并发 `weft_handle_signal` 调用在静默卸载前完成；20 轮合法 load/handler/unload cycle、4000 次调用 | PASS | PASS | PASS | signal mock engine；不测试卸载与信号处理重叠（新契约属调用方 UB） |
| `stress_stack_engine_stack_bounds` | 页边界栈读取/保护页拒绝 | PASS | PASS | PASS | lazy frame read + PROT_NONE guard page |

### 8.4 TSan SKIP 替代策略与已知边界

4 个 TSan SKIP（rc=77，单列 skipped，绝不计 PASS；均有替代验证）：

1. `stress_abi_engine_reentrant`：依赖未插桩 box64 engine/JIT/信号路径，TSan runtime
   拦截信号/线程上下文产生 `DEADLYSIGNAL`；替代为 ASan+UBSan/plain PASS + 纯 Weft TSan
   嵌套/大栈/栈边界压力。
2. `stress_exit_cleanup`：TSan 与 box64 guest signal/exit 路径冲突；替代为 ASan+UBSan/
   plain PASS + `stress_exit_fork_atexit_core` 在 TSan 下覆盖 fork/atfork/atexit/child
   unload。
3. `stress_loader_engine_unload`：依赖未插桩 box64 引擎；替代为 ASan+UBSan/plain PASS +
   `stress_loader_mock_lifecycle` 在 TSan 下覆盖合法重载/关闭失败保留/IFUNC 回滚/并发
   不同库生命周期。
4. `stress_loader_old_stub`：依赖未插桩 box64 引擎/JIT；替代同上，由
   `stress_loader_mock_lifecycle` 覆盖合法 reload/stub 与 IFUNC 回滚语义（不再验证旧指针
   安全失败）。

说明与限界：

- sanitizer 构建下 `stress_signal_signal_fastpath` 关闭 malloc/format interposer（会破坏
  ASan/TSan 运行时拦截器），stub mock 的 valid/error 信号路径仍运行；plain 构建保留
  interposer 并验证无 lock/alloc/dlopen/format。
- `unit_api_method_stub` 汇总为 2267 passed / 0 failed / 1 skipped；该测试内部打印
  1 条内部可选 `[SKIP]` 子项，源码文本在存在配对引擎时为
  `[SKIP] real engine integration not exercised in 3.7 unit test (mock engine ops used); libweft-engine.so present, end-to-end real-engine wiring covered by 3.8/6.6`，
  缺失时为 `[SKIP] libweft-engine.so not present; mock engine ops used`；它说明 stubs
  以 mock engine ops 验证、端到端真实引擎接线由 E2E 套件覆盖；这不是 CTest 层 SKIP，
  不影响 CTest 22/22 判定，也不计为真实引擎通过证据。
- 32 位线程栈仅 `BOX32=ON` 编译级/代码路径，仓库无 32 位 guest fixture/suite 运行时
  机制；不宣称 32 位运行时红转绿证据。
- TSan 不覆盖未插桩 box64/引擎/JIT/信号内部路径；本矩阵不宣称完整 async-signal-safe
  或任意跨卸载重叠安全。公开快路径与内部边界的契约见 `docs/api.md` 3.6 与
  `docs/architecture.md` 3.4/7.4。

### 8.5 x87 回退解释器性能观察（非门禁）

LA64 dynarec 对 x87 指令回退解释器以保证 80-bit 精度。在 LoongArch64 宿主上以临时
500k 迭代 guest microbenchmark、5 次试验中位数观测（非计时断言，不纳入 PASS/FAIL）：

| workload | `dynarec=0` | `dynarec=1` | 观察 |
| --- | --- | --- | --- |
| x87 `long double` loop | 697.1 ms | 726.4 ms | dynarec=1 约慢 4%（x87 走 fallback interpreter，无 JIT 加速） |
| SSE `double` loop | 66.6 ms | 2.01 ms | dynarec=1 约快 33x |
| x87 vs SSE JIT | — | — | 同一微基准中 x87 路径约比等价 SSE JIT 慢 360x |

该结果是已知性能取舍的记录（原始日志 `/tmp/opencode/g8-x87-bench.log`），不影响正确性
结论：`abi.x87_precision_cw`、`abi.long_double`、`isa.x87_longdouble` 在最终干净构建
均 PASS；后续若优化 x87 热路径应作为单独性能任务并以相同微基准对比，不改变本 change
的正确性/生命周期契约。
