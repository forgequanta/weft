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
- 负向自检：测试必须能报 FAIL；`tests/initial/run_all.sh --self-check` 通过故意篡改期望值验证 harness 不是“恒通过”，并实际执行真实 suite（`abi`、`callbacks`、`loader`、`deps_check`）的 `--tamper`，要求各自输出 `[FAIL]` 且返回非零。

## 2. 测试分层

| 层级 | 位置 | 内容 | 入口 |
| --- | --- | --- | --- |
| unit（CTest） | `tests/unit/**/test_*.c` | 纯 weft 模块与算法：签名解析、x86 布局/位域、SysV 分类、libffi 桩、变参、注册表、回调 dispatcher、loader 策略、dlclose/dlinfo、runtime 上下文/线程/内存/fork/信号等 | `ctest --test-dir build --output-on-failure -R <正则>` |
| spike | `tests/spikes/` | 机制与外部能力验证：libffi closure、box64 基线 `libbox64`、独立 engine smoke、callback bridge、NBL 行为对照、ABI/变参实测、真实库/dynarec/Electron 信号与地址空间探针 | 对应脚本/程序（如 `tests/spikes/run_baseline.sh` 等，按任务实现） |
| initial（端到端） | `tests/initial/` | x86_64 guest `.so`（zig 编译）+ 宿主 runner，逐 case `fork` 隔离；suite 覆盖 `dummy`、`basic`、`negative`、`isa`、`abi`、`callbacks`、`registry`、`loader`、`threads`、`signals`、`memory`、`fork`、`exit`、`exit_legacy`、`deps_check` 等 | `tests/initial/run_all.sh`；单 suite `tests/initial/suites/<name>/run.sh` |
| real / compat / perf | `tests/real/`、`tests/compat/`、`tests/perf/` | 真实 `libbrowserengine-x86_64.so` 接入冒烟/soak、NBL 迁移兼容测试、性能基准（环境缺失时明确 SKIP 并记录原因） | 对应脚本，如 `tests/real/run_browser_engine.sh --smoke`、`tests/compat/test_nbl_shim_swap.sh`、`tests/perf/bench_calls.sh` |
| sanitizer / stress | `tests/sanitizer/`、`tests/stress/<domain>/` | ASan+UBSan 与 TSan 最小并发/生命周期 smoke，以及按领域组织的 stress/回归夹具骨架（后续任务在 `tests/stress/<domain>/` 扩充） | `tests/sanitizer/run_sanitizers.sh`；详见 3.5 |

当前已存在的 harness 文件：

- `tests/initial/README.md`：initial 测试说明。
- `tests/initial/common.h`：宿主 C 断言与 `[PASS]`/`[FAIL]` 输出宏（`TEST_PASS`、`TEST_FAIL`、`ASSERT_EQ`、`ASSERT_TRUE`、`ASSERT_STREQ`、`TEST_SUMMARY` 等）。
- `tests/initial/run_all.sh`：自动发现并运行 `suites/*/run.sh` 的 runner，含 `--self-check`。
- `tests/initial/build_guest.sh`：用 zig 交叉编译 x86_64 guest `.so`。
- `tests/initial/suites/<name>/`：各 initial suite（含不依赖 weft 的 `dummy`），由 `run_all.sh` 自动发现并运行；suite 自身契约见第 5 节。
- `cmake/WeftTests.cmake`：自动收集 `tests/unit/**/test_*.c` 注册为 CTest 可执行文件并链接 `weft_core`。
- `tests/spikes/api_header_smoke.c`：仅包含头文件并取函数地址的编译烟雾测试。
- `tests/spikes/root_build_smoke.c`、`tests/spikes/run_root_build_smoke.sh`：任务 1.1 根构建烟雾测试，校验双库产物、16/13 个约定导出，并用仅链接 `libweft.so` 的宿主通过 `weft_load(NULL)` 验证 `$ORIGIN` 引擎加载。
- `tests/sanitizer/run_sanitizers.sh`、`tests/sanitizer/smoke_*.c`：任务 1.6 的 ASan+UBSan/TSan 构建运行入口与最小并发/生命周期 smoke；`tests/stress/<domain>/stress_*.c` 是后续任务扩充的压力夹具骨架（命名/目录约定见 `tests/stress/README.md`）。
- `packaging/verify_package.sh`、`tests/packaging/verify_package_selftest.sh`：打包产物/符号/依赖精确验收与负向自检脚本（详见 `docs/packaging.md`）。

## 3. 标准命令

所有命令在仓库根 `/home/wgq/workspace/weft` 执行。

### 3.1 配置与构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
```

根 CMake 通过 `cmake/WeftEngine.cmake` 的 `ExternalProject` 自动配置并构建 `third_party/box64` 的 `weft-engine` target（子构建目录为 `build/box64/`，无需手工配置）；`weft` target 与 `tests/unit` 单元测试 target 对 `weft-engine` 有显式依赖（打包脚本只读取已有产物，不重建引擎）。产物位于 `build/`：`build/libweft.so` 与 `build/libweft-engine.so` 同目录生成，使 `libweft.so` 可通过 `$ORIGIN` 加载引擎；单元测试可执行文件在 `build/tests/unit/`。`third_party/box64` 子模块缺失或引擎配置/编译失败时，根配置或构建会非零失败并给出诊断，不会只产出 `libweft.so` 而静默成功。

根构建烟雾测试（校验双库存在、`nm -D` 16/13 导出以及 `weft_load(NULL)` 加载引擎）：

```bash
tests/spikes/run_root_build_smoke.sh build
```

干净目录验证可直接换用独立构建目录（不影响已有 `build/`/`build-clean/`）：

```bash
rm -rf build-doc-clean
cmake -S . -B build-doc-clean -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-doc-clean -j
tests/spikes/run_root_build_smoke.sh build-doc-clean
```

### 3.2 单元测试（CTest）

```bash
cmake --build build -j
ctest --test-dir build --output-on-failure -R <正则>
```

示例：`ctest --test-dir build --output-on-failure -R unit_sig_sig`、`-R abi_layout`、`-R loader_policy`、`-R registry_registry`、`-R method_stub`。

说明：`cmake/WeftTests.cmake` 通过 `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)` 自动注册 `tests/unit/**/test_*.c` 测试，新增测试文件后重新构建即可被发现；可用 `ctest --test-dir build -N` 查看当前完整列表。**若当前没有任何匹配的测试源**，配置阶段仍成功，`ctest` 会提示未找到测试（`No tests were found!!!`），此时不能把该输出当作测试通过；应检查是否已有测试文件或是否构建到了正确目录。

CTest 超时与缺依赖 SKIP 契约：

- `cmake/WeftTests.cmake` 为每个注册的测试设置 `TIMEOUT`（缓存变量 `WEFT_TEST_TIMEOUT`，默认 120 秒），死锁/挂起用例由 CTest 在超时内终止并报 `Failed`/`Timeout`，不会拖到 CTest 默认超时。
- 缺少真实引擎或 `zig` 时，相关测试仍执行纯逻辑/算法用例，但真实引擎集成部分打印可审计的 `[SKIP] <suite>: <reason>`，汇总行单列 `skipped` 计数，进程以退出码 77 结束；CMake 将该退出码配置为 `SKIP_RETURN_CODE`（缓存变量 `WEFT_TEST_SKIP_RETURN_CODE`，默认 77），因此 CTest 显示 `***Skipped` 并在 `The following tests did not run (Skipped)` 中单列，不计入真实集成 PASS 计数，也不把被跳过检查伪装成通过。
- 受控验证缺依赖路径：`WEFT_FORCE_NO_ENGINE=1` 强制视为 `libweft-engine.so` 不可用，`WEFT_FORCE_NO_ZIG=1` 强制视为无 `zig`（`0`/未设置表示不强制）。查看具体 SKIP 原因可用 `ctest --test-dir build -V -R <正则>` 或直接运行对应测试可执行文件。
- 完整环境（存在 `build/libweft-engine.so` 与 `zig`）下同一组正则必须实际执行真实集成路径并显示 `0 skipped`，不能把 SKIP 结果作为真实引擎验收证据。
- 若当前工作树加入了尚未实现的 TDD 红测契约（见第 6 节），对应新增断言在实现落地前会按任务预期失败；对应实现任务完成后同一命令必须实际 Passed，不能把这类失败误记为环境缺依赖 SKIP。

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
tests/initial/run_all.sh --all
# 可选：同时执行真实引擎 soak（默认 30s）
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

- `--all` 除全部 suite 外还依次执行：NBL 迁移兼容脚本、真实引擎 smoke（`tests/real/run_browser_engine.sh --smoke`，缺失环境显式 `[SKIP]`）、性能基准（`tests/perf/bench_calls.sh --skip-suites --no-real-engine`）、打包验收（缺 `build/libweft*.so` 显式 `[SKIP]`）、legacy exit 红证检查（缺 legacy `build/box64/libbox64.so` 显式 `[SKIP]` 且不重建 box64）；`--all` 的 extras 单独打印 `Extras summary: passed/skipped/failed`，任一 suite 或 extra 失败整体返回非零。
- 每个 suite `run.sh` 必须自包含 per-case `waitpid` 超时与进程组清理（直接执行单 suite 遇到 guest 死循环也会超时失败，不无限挂起）；`run_all.sh` 使用 `setsid` + 进程组 `kill` 终止超时 suite，并为每个 suite 提供受控 `TMPDIR`，超时后不保留孤儿进程并清理 run_all 受控临时目录（`exit_legacy/repro.sh` 有意保留在 `$OUT_DIR` 的红证诊断输出例外，见 3.4）。suite 脚本 `mktemp` 失败必须输出 `[FAIL]` 并非零退出。
- `--dynarec` 的临时 `LD_PRELOAD` 拦截器只改写 `weft_load(NULL)` 或 `cfg->dynarec == -1`，不绕过显式 `cfg.dynarec=0/1`（以及非法值）的配置；强制发生时会输出 `[INFO] dynarec_interposer: prog=... dynarec=<0|1>` 审计行。`registry/public_api_runner` 使用默认 `-1`，因此 `--dynarec 1 registry` 的公共 API 路径实际使用 dynarec。

`--self-check` 的判定：正向运行 `suites/dummy/run.sh` 必须返回 0、输出 `[PASS]` 且无 `[FAIL]`；负向运行 `suites/dummy/run.sh --tamper` 必须返回非 0 且输出 `[FAIL]`；真实 suite `abi`、`callbacks`、`loader`、`deps_check` 的 `--tamper` 也必须各自返回非 0 且输出 `[FAIL]`（父 runner 的非零退出和 `[FAIL]` 不允许被吞掉）；此外还验证 `suite_failed` 会拒绝“exit 0 但输出 `[FAIL]`”“exit 0 但无任何 marker”、接受全 `[SKIP]` suite，并验证挂起 suite 会被 per-suite timeout 终止。全部满足时 `--self-check` 返回 0，否则输出 `[FAIL] self-check: ...` 并返回非 0。

负向自检手动复现：

```bash
tests/initial/suites/dummy/run.sh --tamper; echo $?
EXPECT_OVERRIDE=6 tests/initial/suites/dummy/run.sh; echo $?
tests/initial/suites/registry/run.sh --tamper; echo $?   # tamper/负向参数必须非零
for s in abi callbacks loader deps_check; do
  tests/initial/suites/$s/run.sh --tamper; echo "$s rc=$?"
done
```

预期真实 suite 的 `--tamper` 均输出 `[FAIL]` 且退出码非 0。`registry` 的 `--tamper` 当前由 `run.sh` 以未知参数返回非零并输出 `[FAIL]`；其关键弱断言 `case_lazy_unresolved_safe` 对未解析 lazy 调用要求显式失败（`rc != 0`、不调用宿主函数），静默成功会输出 `[FAIL]` 并使 runner 非零退出。当前正向 `registry` 的 `registry.lazy_unresolved_safe.{interp,dynarec}` 属于已知红，待任务 4.6 修复引擎未解析 lazy 符号传播后转绿；其它 suite 的正向失败不得用 SKIP 或篡改断言掩盖。

### 3.4 环境变量

| 变量 | 默认 | 说明 |
| --- | --- | --- |
| `WEFT_BUILD_DIR` | `<repo>/build` | suite 定位 `libweft.so`、`libweft-engine.so` 等构建产物；`run_all.sh` 会导出给 suite |
| `WEFT_NO_FORK` | 未设置 | `1` 表示禁用 fork 隔离（调试）；`run_all.sh --no-fork` 会设置并传 `--no-fork` |
| `WEFT_COMPILE_ONLY` | 未设置 | `1` 表示仅编译夹具；`run_all.sh --compile-only` 会设置并传 `--compile` |
| `EXPECT_OVERRIDE` | 未设置 | dummy suite 用于篡改期望值（负向自检） |
| `WEFT_SUITE_TIMEOUT` | `180` | `run_all.sh` 每个 suite 的超时秒数；优先用 `setsid` 启动独立进程组并轮询超时后 `kill` 整组，缺少 `setsid` 时回退 `timeout -k 5`，仅当两者都不可用时才退化为无超时运行 |
| `WEFT_EXTRA_TIMEOUT` | `600` | `run_all.sh --all` 每个额外检查的超时秒数 |
| `WEFT_CASE_TIMEOUT` | 各 runner 默认 | 多数 suite runner 的 per-case 超时秒数覆盖（默认由各 runner 保证有界，约 10–25s） |
| `TMPDIR` | `/tmp` | 测试/脚本的受控临时根（`run_all.sh` 还会为每个 suite 设置其下的独立子目录，并在结束/失败/超时后清理）。例外：`tests/initial/suites/exit_legacy/repro.sh` 的临时工作目录与 attempt 日志放在 `$OUT_DIR`（默认 `build/exit_legacy`）以保留红证诊断输出，不随普通 `TMPDIR` 临时根清理 |
| `ZIG` | `zig` | `tests/initial/build_guest.sh` 使用的 zig 可执行文件路径 |
| `CC` | `cc` | dummy 等宿主 fixture 的编译器 |
| `WEFT_FORCE_NO_ENGINE` | 未设置 | 单元测试受控验证：`1` 强制视为缺少 `libweft-engine.so`，真实引擎集成 SKIP（退出码 77） |
| `WEFT_FORCE_NO_ZIG` | 未设置 | 单元测试受控验证：`1` 强制视为缺少 `zig`，依赖 guest 夹具的集成 SKIP（退出码 77） |
| `WEFT_TEST_TIMEOUT` | `120` | CMake/CTest 缓存变量：每个单元测试的 `TIMEOUT` 秒数 |
| `WEFT_TEST_SKIP_RETURN_CODE` | `77` | CMake/CTest 缓存变量：测试报告可审计 SKIP 时使用的退出码 |
| `WEFT_SANITIZER` | 空 | CMake 缓存变量：`asan-ubsan` 或 `tsan` 为测试/工具目标启用 sanitizer；空为普通构建 |
| `WEFT_SANITIZER_BUILD_ROOT` | `<repo>/build-sanitizer` | sanitizer 脚本按 kind 创建构建目录的根路径（也可用 `--build-root`） |
| `WEFT_STRESS_ITERS` | 夹具默认 | 部分 `tests/stress/**` 夹具的迭代次数覆盖（用于复现/缩短红证运行） |

示例：

```bash
WEFT_BUILD_DIR="$PWD/build-alt" tests/initial/run_all.sh dummy
tests/initial/run_all.sh --compile-only
```

### 3.5 sanitizer（ASan+UBSan / TSan）与压力测试骨架

入口脚本：

```bash
# 默认：ASan+UBSan 与 TSan 的最小并发/生命周期 smoke（通过环境可用时应 PASS）
tests/sanitizer/run_sanitizers.sh
tests/sanitizer/run_sanitizers.sh asan-ubsan
tests/sanitizer/run_sanitizers.sh tsan

# 已知红压力夹具（当前用于保存 TDD 红证；修复生命周期问题后应转绿）
tests/sanitizer/run_sanitizers.sh --stress asan-ubsan
tests/sanitizer/run_sanitizers.sh --stress tsan

# 普通（未插桩）构建运行同一组目标
tests/sanitizer/run_sanitizers.sh --plain --stress
```

- 构建目录默认在 `build-sanitizer/<kind>/`（可用 `--build-root DIR` 覆盖）；只构建所选目标，不会重建/破坏 `build/` 与 `build-clean/`。
- CMake 选项 `WEFT_SANITIZER=asan-ubsan|tsan`（默认空）：仅对 `weft_sanitizer_core` 与 `weft_sanitizer_smoke_*` / `stress_*` 测试/工具目标施加 `-fsanitize=address,undefined` 或 `-fsanitize=thread`；发布用的 `weft_core`/`libweft.so` 目标不加 sanitizer 编译/链接选项，不污染发布产物。
- 目录与命名骨架见 `tests/stress/README.md`：按领域放入 `tests/stress/<domain>/stress_<case>.c`，CMake 自动发现为 `stress_<domain>_<case>` 目标；smoke 放在 `tests/sanitizer/smoke_*.c`。夹具必须输出 `[PASS]`/`[FAIL]`、有界运行、遵循 `TMPDIR`，可用 `WEFT_STRESS_ITERS` 覆盖迭代次数。1.6 只建立骨架与最小 smoke/红证 fixture，不预先实现其它任务的领域业务测试。
- 历史红证据（1.6 建立骨架时记录，后续 3.x 生命周期任务已修复）：`tests/stress/bridge/stress_registry_lifecycle.c` 曾通过并发 token dispatch 与 unregister+prune 竞争复现 LIF-02/注册表生命周期 UAF（ASan+UBSan `heap-use-after-free` rc=134；TSan data race rc=66）。任务 7.2 当前全量压力矩阵、平台限制与返回码见第 8 章。
- 入口脚本现在识别 fixture 的平台/环境 `[SKIP]` 返回码 77：单列 `[SKIP]`，不计入 PASS；摘要为 `passed=... skipped=... failed=...`，存在 FAIL 时返回非零。
- 直接 CMake/CTest 入口（与脚本等价，以 ASan+UBSan 为例）：

```bash
cmake -S . -B build-sanitizer/asan-ubsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DWEFT_SANITIZER=asan-ubsan
cmake --build build-sanitizer/asan-ubsan --target weft_sanitizer_smoke_concurrency_lifecycle -j
ctest --test-dir build-sanitizer/asan-ubsan --output-on-failure -R weft_sanitizer_smoke
```

- 平台限制：本仓库目标环境 LoongArch64/Loongnix GCC 14.2 当前同时支持 ASan+UBSan 与 TSan（脚本先编译并运行一个最小线程化 probe 验证）。若其它主机 `CC` 缺少 `libasan`/`libubsan`/`libtsan` 或运行时不可用，脚本输出明确的 `[SKIP] sanitizer.<kind>: ...` 原因与编译器/运行时日志，并返回非零而不是伪装通过；此时应换用支持对应 sanitizer 的 `CC`（如 `CC=clang`）重跑或记录平台限制与替代验证环境。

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
8. **超时与进程组**：所有 `waitpid` 必须有 per-case deadline；child 与 parent 均使用 `setpgid` 建立独立进程组，超时或 child 被信号（含 `SIGALRM`）终止后必须 `kill(-pid, SIGKILL)`（忽略 `ESRCH`）并回收，不留下 guest 孙进程。
9. **临时目录**：硬编码 `/tmp/...` 路径禁止用于测试临时根；除 `exit_legacy/repro.sh` 为保留红证诊断而把 `WORK_DIR`/attempt 日志写入 `$OUT_DIR`（默认 `build/exit_legacy`）外，临时目录/文件使用 `TMPDIR`（缺省 `/tmp`）+ `mktemp`/`mkdtemp`/`mkstemp` 创建，并在成功、失败、信号/崩溃路径清理（外层 setup 通过 `trap`/`atexit`/受控 `TMPDIR` 兜底）。`mktemp` 失败必须显式 `[FAIL]` 并退出非零。
10. **SKIP 可审计**：所有 `[SKIP]` 必须带明确原因（环境/工具链不支持），不得用 SKIP 掩盖断言失败；真实引擎/工具链可用时的正向验收必须实际执行而非 SKIP。

`run_all.sh` 判定规则：suite 返回非 0、输出包含 `[FAIL]` 行、或没有任何 `[PASS]`/`[SKIP]` 输出，均视为失败；每个 suite 受 `WEFT_SUITE_TIMEOUT`/`--suite-timeout`（默认 180s）限制，超时终止整个 suite 进程组并记为失败；全部通过返回 0，否则返回 1。`--all` 运行全部 suite 并追加第 3.3 节所列验收 extras（不是仅跑 suite 的别名）。

## 6. 红态检查与注意事项

- 尚未实现的测试契约/red 任务（以对应任务块为准，例如后续阶段新加的 `*_a`/red 任务）在实现落地前只要求 `run.sh --compile` 返回 0；端到端运行预期为红或 `[SKIP]`，红态输出/退出码应被记录，不应被 `--self-check` 或 CI 当成通过。已完成的 1.4/1.5 等任务按其正常验收标准执行，不再沿用该红态豁免。
- 新增 suite 后，运行 `tests/initial/run_all.sh <suite>` 检查其能被自动发现且输出/退出码符合契约；用 `--no-fork` 在本地调试断言，但正式结果以 fork 隔离模式为准。
- 修改测试期望时，确认失败信息明确（`ASSERT_EQ` 会打印实际与期望值），并确认篡改后确实 FAIL。
- 崩溃类用例在 fork 隔离下应检查信号（如 `WIFSIGNALED` 与具体信号）而不只是退出码；超时需有上限，避免挂起测试拖死 runner。`fork` suite 的 vfork/clone 子进程被任意信号（含 SIGSEGV）杀死一律记为 FAIL，只有 case 显式返回不支持才允许 `[SKIP]`；崩溃诊断必须同时包含 guest PC、guest ELF 路径与故障符号及非零偏移（`signals` 与 `memory` 标准一致；`memory` 的故障符号可用 `-DWEFT_MEMORY_FAULT_SYMBOL=...` 或 `WEFT_MEMORY_FAULT_SYMBOL` 配置，默认 `mem_access_illegal`），raw `weft_dlsym` 地址必须断言不是可直接调用的宿主函数指针（`dladdr` 无宿主符号且与 callable stub 不同）。
- legacy `my_exit` 红证（`tests/initial/suites/exit_legacy/repro.sh`）精确匹配预期基线行为：SIGSEGV/SIGBUS（rc 139/135）、rc 42 且带 `Sigfault/Segbus while quitting` 隐藏崩溃标记、或到达 guest_exit(42) 后的超时；干净的 rc 42、rc 7（guest_exit 意外返回）或其他非 42 退出码不算复现成功。
- 回归验证：`cmake --build build -j` 后跑对应 `ctest -R ...` 与 `tests/initial/suites/<name>/run.sh`；跨模块集成后跑 `tests/initial/run_all.sh --self-check` 与 `tests/initial/run_all.sh`。
- 进程/资源卫生：退出、fork、线程、信号类测试需检查无遗留子进程、socket、fd 或线程；重复运行（如 100 次）不应泄漏或崩溃。
- legacy `my_exit` 红测（`tests/initial/suites/exit_legacy/repro.sh`）作为回归证据保留：它预期非 0/超时；不要把它当作普通 PASS 用例，也不要在修复后删除其基线记录。

## 7. 关键端到端覆盖矩阵（任务 7.1）

本节记录任务 7.1 复核/补齐后的真实引擎、真实 guest 路径覆盖矩阵。`tests/initial/**` 中下表标注的用例均通过 `libweft.so` + `libweft-engine.so` 与真实 x86_64 guest `.so` 执行（非 mock-only）；CTest 中对应的 `unit_*`/`stress_*`/`sanitizer_*` 仅作补充证据，不替代真实 E2E 结论。环境/工具链缺失的 `[SKIP]` 在用例内带原因输出，不计入 PASS。

| # | 验收能力 | 真实 E2E 用例/命令（`WEFT_BUILD_DIR=build`） | 结果/证据与说明 |
| --- | --- | --- | --- |
| 1 | `register_hostfunc_with_callback_arg` 实际调用与返回值 | `callbacks` suite：`callbacks.vaargs`（guest `cb_va_arg` 传入 guest x86_64 `va_list`，host 回调读取 `int`/`double` 并返回 230；同时校验 callback 签名回调次数/选中 `fmt` 固定参数及越界索引拒绝）；`tests/initial/suites/callbacks/run.sh` | **PASS**（`callbacks` 13/13）；单元补充：`unit_bridge_vaargs_policy`、`unit_abi_vaargs`。`cb_va_arg` 使用真实 `weft_register_hostfunc_with_callback_arg` + 真实引擎回调桥，不是 registry/mock 单测 |
| 2 | 显式 `library_paths` 环境隔离（`LD_LIBRARY_PATH`/`LD_PRELOAD`/`BOX64_*`/`SDL_VIDEO_GL_DRIVER` 等不参与搜索/分类） | `loader` suite：`loader.explicit_paths_isolation`、`loader.explicit_paths_origin_rpath`、`loader.env_not_searched`、`loader.default_env_not_searched`、`loader.blank_paths_use_default`、`loader.explicit_path_libc_wrapped`；`tests/initial/suites/loader/run.sh` | **PASS**（loader 53 PASS / 2 SKIP）；污染环境同时注入 `LD_LIBRARY_PATH`、`LD_PRELOAD`、`BOX64_LD_LIBRARY_PATH`、`BOX64_PATH`、`BOX64_LD_PRELOAD`、`SDL_VIDEO_GL_DRIVER`。`explicit_paths_isolation` 在宿主缺少默认 `libffi.so.6` 时按环境 `[SKIP]`（不计 PASS） |
| 3 | 默认 wrapped/emulated 策略（含基础运行时 libc/libstdc++/libgcc_s 等） | `loader` suite：`loader.explicit_path_libc_wrapped`（`libc.so.6`/非 essential wrapped 候选）、`loader.runtime_category_libstdcxx`、`loader.runtime_category_libgcc`、`loader.default_search_regression`、`loader.direct_engine_policy`（75 项 root policy 与 box64 默认表逐项一致，`libxcb-render.so.0`/`libxcb-render-util.so.0` emulated）；`registry` suite：`no_resolver_wrapped`/`no_resolver_emulated`/`priority_resolver_wrapped`/`priority_resolver_emulated`（两种 dynarec）；`tests/initial/suites/loader/run.sh`、`tests/initial/suites/registry/run.sh` | **PASS**（loader 53 PASS + 2 工具链 SKIP；registry 31 PASS/0 FAIL）；策略断言同时验证真实加载结果与 fixture probe，不把加载失败当作类别证据。无宿主机可选 wrapped 非 essential 库时 `explicit_path_libc_wrapped` 内相应子断言/SKIP 有明确原因 |
| 4 | `dlclose`/`weft_unload` 后真实旧 stub 安全失败（全局/`RTLD_DEFAULT`/伪句柄/显式 handle/hostfunc 生命周期） | `loader` suite：`loader.dlclose_dependency`、`loader.global_stub_shared_dependency`、`loader.global_hostfunc_pseudo`、`loader.unload_stub_lifetime`、`loader.wrapped_quiesce`、`loader.dlclose_ranges_oom`；`threads` suite：`threads.target_unloading_isolation`、`threads.global_stub_unload_lifetime`、`threads.hostfunc_global_and_pseudo_stub`；`tests/initial/suites/{loader,threads}/run.sh` | **PASS**；`loader.unload_stub_lifetime` 覆盖显式 handle、`RTLD_DEFAULT` 全局、`dlopen(NULL)` 伪句柄与 hostfunc 全局旧 stub 在 `weft_unload` 后重复调用均安全失败。补充真实引擎单元：`unit_loader_dlclose`（`unload_live_stub`）、`unit_api_method_stub` |
| 5 | 依赖引用/NODELETE/NOLOAD 组合 | `loader` suite：`loader.refcount`、`loader.dlclose_dependency`、`loader.noload_nodelete`、`loader.flags_lazy_local_deepbind`、`loader.atfork_release`、`loader.atfork_nodelete`、`loader.atfork_refs`、`loader.rollback_shared_dependency`；`threads` suite：`threads.dlopen_refcount_nodelete_tls`；`tests/initial/suites/{loader,threads}/run.sh` | **PASS**；覆盖重复引用、依赖析构时机、NODELETE 保持映射、NOLOAD 未加载/已加载查询、多引用 atfork 保留，以及真实引擎 `unit_loader_dlclose`（dynarec=0/1） |
| 6 | dynarec=1 卸载/JIT | `tests/initial/run_all.sh --dynarec 1 registry`（全部 registry 用例强制 default dynarec=1，含真实 JIT 加载/调用/卸载/重载）；`registry` suite 默认每用例同时 `interp` 与 `dynarec` 两轮；`unit_loader_dlclose` 真实引擎 dynarec=0/1 卸载+重载；`loader.wrapped_resource_cycle` | **PASS**（registry 用例两模式均 PASS，`run_all --dynarec 1 registry` 通过）；`wrapped_resource_cycle` 使用 `dynarec=0` 隔离 bridge 资源测量，dynarec 自身代码缓存增长与 bridge 泄漏分开记录 |
| 7 | `host_dispatch_signal=1` 宿主链 | `signals` suite：`signals.host_dispatch_live_handler`、`signals.guest_siginfo_handler_uc`、`signals.emit_signal_siginfo_uc_default`、`signals.emit_signal_siginfo_uc_host_dispatch`、`signals.host_sigsegv_chain`、`signals.host_sigsegv_after_unload`、`signals.host_dispatch_unhandled`、`signals.host_dispatch_guest_crash_forward`、`signals.host_sigusr1_sigterm_preserved`；`tests/initial/suites/signals/run.sh` | **PASS**（signals 15/15）；补充单元/压力：`unit_signal_forward`、`stress_signal_*`（mock/压力，不作为唯一 E2E 证据） |
| 8 | 大栈参数/seccomp | `abi` suite：`abi.large_stack_args_9k`、`abi.large_stack_args_16k`、`abi.large_stack_frame_160k`、`abi.seccomp_large_frame_8m`、`abi.va_many`、`abi.va_mix`；`tests/initial/suites/abi/run.sh` | **PASS**（abi 41 passed/0 failed）；真实 seccomp filter 禁止 `process_vm_readv` 后仍完成 8MiB frame 调用；补充单元：`unit_abi_vaargs`、`unit_stub_ffi_stub` |
| 9 | 多线程 callback 注册/分发/注销压力 | `callbacks` suite：`callbacks.threads`（guest 8 线程 10k 次 callback 分发 + background callback）、`callbacks.concurrent_registry`（4 host 线程持续真实 guest→host 分发 6k 次，同时 toggler 300 轮 `weft_unregister_hostfunc`/`weft_register_hostfunc`，验证无崩溃/无错误返回/存在真实宿主调用成功率）；`registry` suite：`registry.threaded`（真实 loader 解析与后台 registry 注册/查找/注销并发）；`tests/initial/suites/{callbacks,registry}/run.sh` | **PASS**（callbacks 13/13、registry 31/31）；补充压力/消毒器：`stress.callback.bridge_contract`、`stress.callback.lifecycle`、`stress_bridge_registry_lifecycle`（`tests/stress/**`，属于压力/内存/生命周期证据，不单独替代 E2E） |
| 10 | 多线程 exit/atexit | `exit` suite：`exit.multithread`、`exit.host_concurrent`、`exit.multithread_cleanup_race`、`exit.multithread_atexit_register`、`exit.cxa_finalize_multithread`、`exit.cxa_finalize_while_register`、`exit.reentrant`、`exit.tls_dtor_before_dso_close`、`exit.tls_dtor_registered_in_fini`；`threads` suite：`threads.mt_tls_cleanup_race`；`tests/initial/suites/{exit,threads}/run.sh` | **PASS**（exit 21/21、threads 34/34）；补充压力：`stress_exit_cleanup`（`exit.stress.cleanup_race` / `exit.stress.finalize_threads`；only-weft 无引擎时明确 `[SKIP]` RC=77） |

### 7.1 本轮测试/工具卫生修复

- **method stub closure 计数竞争（测试自身）**：`tests/unit/api/test_method_stub.c` 的 `g_closure_alloc_calls`/`g_closure_free_calls` 改为 `_Atomic int` + `atomic_fetch_add_explicit(..., memory_order_relaxed)`/`atomic_store_explicit`/`atomic_load_explicit`，消除并发 closure 创建测试中的非原子计数器数据竞争；不改变生产语义。验证：`cmake --build build -j`、`ctest --test-dir build --output-on-failure -R unit_api_method_stub`。
- **长诊断路径 `ERROR_LEN` 截断**：`third_party/box64/src/wrapped/wrappedlibdl.c` 将 `ERROR_LEN` 从 128 提升到 512（box64 commit `fb387b49b673ec65be3200e498f8e805746dbd8d`，parent `6deea43330d82bc29c7189c30163f0ec9b9944e8`），修复长临时目录路径下 `registry.hard_resolver_error.interp/.dynarec` 的 `dlerror` 截断。验证：`tests/initial/suites/registry/run.sh`（31 PASS/0 FAIL）及 `tests/initial/run_all.sh --all`。**7.4 已同步**：`docs/api.md`、`docs/architecture.md`、`docs/exit.md` 中旧的 128 字节截断限制说明已统一更新为 `ERROR_LEN=512` 并保留 512 字节长度上限边界。
- **负向/隔离卫生**：新增/扩展用例继续遵守 per-case fork + `setpgid`/timeout/kill、`TMPDIR` 临时根清理；未改变 `tests/initial/run_all.sh --self-check`/`--tamper` 契约。

### 7.2 当前验证基线与环境 SKIP

本轮完整验证命令与结果：

- `cmake --build build -j`：PASS；`build/libweft.so` 与 `build/libweft-engine.so` 非空并由真实运行使用。
- `ctest --test-dir build --output-on-failure`：20/20 passed（`unit_api_method_stub` 已消除计数器竞争）。
- `tests/initial/run_all.sh --all`：**14/14 suites passed, 0 failed**（loader 53 PASS + 2 SKIP：`loader.compile.tls_local_exec`/`loader.tls.local_exec`：工具链无法在 DSO 生成 local-exec TLS，预期 SKIP；registry 31/31 含修复后的 `hard_resolver_error.{interp,dynarec}`）。**Extras：5 passed, 0 skipped, 0 failed**：7.3 已定位并修复默认 wrapped 表不完整问题（`libcairo` 所需 `xcb_render_composite_glyphs_32` 等符号缺失，将 `libxcb-render.so`/`libxcb-render-util.so` 改归 emulated；box64 `f30ab73a3` + root `src/loader/policy.c`，默认 wrapped 表 77→75），extras 5/5 PASS（详见 `docs/real-browserengine.md`）与下文 7.3 结果。
- 单独计数：`unit_runtime_thread` 134/0/0；threads 34/34；loader 53 PASS/0 FAIL/2 SKIP；registry 31/0（含 `--dynarec 1 registry` 两模式验证）；exit 21/21；memory 19/19；signals 15/15；fork 13/13；abi 41/0；callbacks 13/0。
- 压力/烟雾：`stress_exit_cleanup` RC=0，仅 weft 无引擎 `[SKIP]` RC=77；`tests/spikes/run_root_build_smoke.sh build` PASS（导出 16/13）；`openspec validate --all` 5 passed/0 failed。
- 真实库/环境 SKIP：`loader.explicit_paths_isolation` 在宿主没有默认 x86 `libffi.so.6` 时报告明确 `[SKIP]`；`loader.tls.local_exec` 两 SKIP 为工具链限制；`isa.tls_local_exec`（`isa` suite pass=23 skip=1）同为工具链无法在 DSO 生成 local-exec TLS 的预期 SKIP，不计为 PASS；`browserengine` 真实库 smoke/soak 已由 7.3 通过：默认 wrapped 表将不完整的 `libxcb-render.so`/`libxcb-render-util.so` 改归 emulated（box64 `f30ab73a3` 与 root `src/loader/policy.c`，wrapped 表 77→75），`--smoke` dynarec=0/1 与 `--soak --duration 30` dynarec=0/1 PASS，extras 5/5 PASS（详见 `docs/real-browserengine.md`）。

### 7.3 后续任务完成状态（7.2/7.3/7.4/7.5）

- **7.2**：已完成压力夹具、消毒器入口修正与矩阵记录，见第 8 章。此前发现的 `src/runtime/context.c` `singleton_ctx_reset` 数据竞争已由 context 生命周期实现所有者修复（分离 `_Atomic state` 与普通字段，不再对 atomic 做整结构体 `memset`）；最终 TSan 矩阵为 11 PASS/4 平台 SKIP/0 FAIL（4 个引擎未插桩相关 SKIP 以 ASan+UBSan/plain 与纯 Weft TSan 夹具替代），已复测确认。
- **7.3**：已完成并复核。真实 `libbrowserengine-x86_64.so` `--smoke` dynarec=0/1 PASS（version 1.3.7.42, status 47, 1000 循环 RSS+0, global_init/uninit callback event type=58）、`--soak --duration 30` dynarec=0/1 PASS；根因默认策略把不完整的 `libxcb-render.so`/`libxcb-render-util.so` 归 wrapped 导致 `libcairo` 缺 `xcb_render_composite_glyphs_32`，最小修复 `src/loader/policy.c` 与 box64 `src/box64context.c` 同步移除两库（默认 wrapped 表 77→75，改 emulated；box64 `f30ab73a3`），`tests/real/runner_browser_engine.c` 补 `struct_size`/`abi_version`，结果与限制见 `docs/real-browserengine.md`；`loader.direct_engine_policy` 已锁定 75 项全表与两库 emulated；`run_all --all` extras 5/5 PASS。soak 脚本对提前退出（含 rc=0 已打印版本）判 FAIL 防伪 PASS。
- **7.4**：已完成：`docs/review-findings.md` 74 项全部写入最终状态与证据（无未讨论发布条目），同步 `docs/api.md`/`docs/architecture.md`/`docs/exit.md`/`docs/packaging.md`/`docs/real-browserengine.md` 的 `ERROR_LEN=512`、6.10 最终边界、75 项默认表、7.1/7.2/7.3 计数与真实库结果。
- **7.5**：待从干净 build 目录执行完整最终集成验证（`ctest`、`run_all.sh --all`、`packaging/verify_package.sh`、`openspec validate --strict`）并归档验收证据。

## 8. 任务 7.2 ASan+UBSan / TSan 压力验证矩阵

### 8.1 环境与构建目录

- 环境：LoongArch64（Loongnix GNU/Linux 25），内核 `6.6.52-loong64`，GCC `14.2.0-19.lnd.1+b1`，GNU ld 2.44，CMake 3.31.6，宿主页 `16 KiB`，libasan/libubsan/libtsan 可用（消毒器 probe 均通过）。
- 构建目录（独立于主 `build/` 与 7.1/7.3 构建，均在 `/tmp/opencode/r72-final/` 下）：
  - ASan+UBSan：`/tmp/opencode/r72-final/asan-ubsan`（`-DCMAKE_BUILD_TYPE=RelWithDebInfo -DWEFT_SANITIZER=asan-ubsan`；修复后已重新配置/构建最新根代码）
  - TSan：`/tmp/opencode/r72-final/tsan`（`-DWEFT_SANITIZER=tsan`）
  - 普通对照：`/tmp/opencode/r72-final/plain`（`-DWEFT_SANITIZER=OFF`）
- 消毒器仅作用于 `weft_sanitizer_core` 与压力/测试可执行文件；`libweft.so` 与独立的 `libweft-engine.so`（box64）按任务设计不插桩。因此真实引擎夹具在 ASan+UBSan/普通构建下验证测试 harness 与真实路径（使用主 `build/libweft.so`、`build/libweft-engine.so` 最新产物），在 TSan 下因 box64 信号/JIT 运行时冲突明确 SKIP，并以纯 Weft 压力夹具提供 TSan 仪器化覆盖。
- 最终矩阵日志保留在 `/tmp/opencode/`：`r72_final_smoke.log`、`r72_final_asan.log`、`r72_final_tsan.log`、`r72_final_plain.log`；主构建验证日志为 `r72_final_ctest.log`、`r72_final_rootsmoke.log`、`r72_final_loader.log`。

### 8.2 实际命令与返回码

```bash
# 默认 smoke（ASan+UBSan 与 TSan 最小并发/生命周期）
tests/sanitizer/run_sanitizers.sh --build-root /tmp/opencode/r72-final
# -> RC=0：passed=2 skipped=0 failed=0

# ASan+UBSan 全量压力矩阵（tests/stress/**/stress_*.c 自动发现）
tests/sanitizer/run_sanitizers.sh --stress --build-root /tmp/opencode/r72-final asan-ubsan
# -> RC=0：passed=15 skipped=0 failed=0；无 heap-use-after-free / buffer-overflow / UBSan 报告

# TSan 压力矩阵（修复 src/runtime/context.c 数据竞争后）
tests/sanitizer/run_sanitizers.sh --stress --build-root /tmp/opencode/r72-final tsan
# -> RC=0：passed=11 skipped=4 failed=0；stress_signal_signal_unload_race PASS，无 TSan report；SKIP 不计为 PASS

# 普通（未插桩）对照
tests/sanitizer/run_sanitizers.sh --stress --plain --build-root /tmp/opencode/r72-final
# -> RC=0：passed=15 skipped=0 failed=0
```

### 8.3 压力矩阵结果（15 个 `stress_*` 目标）

| 目标 | 覆盖能力 | ASan+UBSan | TSan | Plain | 说明 |
| --- | --- | --- | --- | --- | --- |
| `stress_abi_engine_reentrant` | 真实引擎嵌套 guest↔host、TLS resize、Deferred signal、卸载重载 | PASS | SKIP (77) | PASS | TSan 不能与未插桩 box64 engine/JIT 信号路径共存（历史/当前 DEADLYSIGNAL pc=0）；ASan+UBSan/普通通过，纯 Weft TSan 夹具替代 |
| `stress_abi_large_stack_args` | 256 参数（250 栈槽）+ 16 KiB by-value 结构体解包，4 线程并发 | PASS | PASS | PASS | 每线程 30 次迭代；含保护页边界 |
| `stress_bridge_registry_lifecycle` | 并发 token dispatch 与 unregister+prune 生命周期 | PASS | PASS | PASS | 1000 轮；历史 UAF 红证已转绿 |
| `stress_callback_bridge_contract` | ABBA 锁序、注册 rollback TOCTOU、ops.user pin | PASS | PASS | PASS | 含 fork 子进程隔离 |
| `stress_callback_hostfunc_concurrent` | 并发 hostfunc 注册/注销/分发/解析（真实 Weft callback_api + mock engine） | PASS | PASS | PASS | 4 togglers ×150 轮 + 4 dispatchers；stale token/解析失败均干净拒绝 |
| `stress_callback_lifecycle` | registry/state 生命周期、in-flight dispatch 与 destroy | PASS | PASS | PASS | 含 heap grooming 探针 |
| `stress_exit_cleanup` | 真实 guest 并发 exit/atexit/`__cxa_finalize` | PASS | SKIP (77) | PASS | TSan 下 box64 `my_box64signalhandler` 与 TSan 信号拦截冲突；普通 fork/atexit 纯 Weft 夹具在 TSan 下通过 |
| `stress_exit_fork_atexit_core` | 纯 Weft fork/atfork 状态、并发 worker 查询、子进程 atexit `weft_unload` | PASS | PASS | PASS | 10 轮 fork；并发阶段与 fork 阶段分离保证子进程单线程 |
| `stress_loader_engine_unload` | 6.7/6.9 snapshot OOM fail-closed、wrapped post-FreeBridge 窗口、owner CANCEL 竞争 | PASS | SKIP (77) | PASS | 真实引擎；3 子项均 PASS，invalid close 不清 snapshot |
| `stress_loader_old_stub` | 真实引擎旧 stub 显式/全局/伪句柄/hostfunc 重复卸载重载 + IFUNC rollback | PASS | SKIP (77) | PASS | 子进程内 8 轮旧 stub + 5 轮 rollback；UAF/UB/signal 仍会令子进程失败 |
| `stress_runtime_threadpool_reload` | 持久 host 线程池跨 12 轮 context load/unload 注册/分发/注销 | PASS | PASS | PASS | 4 线程池、192 ops；验证 generation/cleanup 计数 |
| `stress_signal_signal_fastpath` | 信号 bridge 预解析、valid/error 路径无锁/无分配/无 dlopen/无格式化 | PASS | PASS | PASS | sanitizer 构建关闭冲突的 malloc/format interposer（计数由 plain 构建验证）；plain 三项全 PASS |
| `stress_signal_signal_lock_deadlock` | 持 dl_api registry 锁时信号错误路径不自锁/不格式化 | PASS | PASS | PASS | fork 子进程超时隔离 |
| `stress_signal_signal_unload_race` | 并发 `weft_handle_signal` 与 `weft_load`/`weft_unload` 竞态 | PASS | PASS | PASS | 修复 `src/runtime/context.c singleton_ctx_reset` 后 TSan 无 report、200 cycles/5882 handler attempts 通过（见 8.4） |
| `stress_stack_engine_stack_bounds` | 页边界栈读取/保护页拒绝 | PASS | PASS | PASS | lazy frame read + PROT_NONE 守卫页 |

### 8.4 TSan 发现与跨模块问题（已修复）

- **已修复生产数据竞争（修复由 context 生命周期实现 session 完成，7.2 未修改生产源码）**：此前 `stress_signal_signal_unload_race` 在 TSan 下 rc=66，报告 `src/runtime/context.c` 的 `singleton_ctx_reset()` 整结构体 `memset` 写 `_Atomic state` 与并发 `weft_ctx_is_live()` 原子读竞争。当前 `src/runtime/context.c` 已改为：`singleton_ctx_reset()` 先以 `__atomic_store_n(&g_singleton_ctx.state, 0, __ATOMIC_RELEASE)` 失效生命周期状态，再逐项清除非原子字段（`core`/`engine`/`config`/`engine_config`/`memory_ops`/路径/日志/generation/fork_state），不再对 `_Atomic state` 做 `memset`。修复后单独该目标 200/1000 cycles PASS，且本次完整 TSan 矩阵结果为 **11 PASS / 4 平台 SKIP / 0 FAIL，RC=0**：`stress_signal_signal_unload_race` 200 cycles/5882 handler attempts PASS，日志中无 `WARNING: ThreadSanitizer`/`SUMMARY: ThreadSanitizer` 报告。`docs/testing.md` 3.5/第 8 章已同步，`docs/review-findings.md` 已按 7.4 将该问题标记为已修复并保留本证据。
- **平台限制（已明确 SKIP/替代验证，不计 PASS）**：
  - `stress_abi_engine_reentrant`、`stress_exit_cleanup`、`stress_loader_engine_unload`、`stress_loader_old_stub` 依赖未插桩的 `libweft-engine.so`（box64/JIT/信号 handler）。TSan 运行时拦截信号/线程上下文，实测在 `my_box64signalhandler`/引擎初始化路径 `DEADLYSIGNAL`（`SEGV pc=0`）。当前 TSan 构建在这些夹具入口打印明确 `[SKIP] ...` 并返回 77，脚本单独计为 skipped；替代验证为 ASan+UBSan PASS、plain PASS，以及纯 Weft 的 TSan 压力（hostfunc 并发、线程池重载、fork/atexit、signal 快路径/锁死测试、大栈参数、旧 hook/resolver 生命周期）PASS。
  - `stress_signal_signal_fastpath` 的 malloc/format 强 interposer 会破坏 ASan/TSan 运行时拦截器（ASan `CHECK failed tsd_key_inited`/TSan SIGSEGV），因此 sanitizer 构建关闭该 interposer 并仍执行 mock 引擎有效/错误信号路径；plain 构建保留 interposer，验证 valid/error 路径无 lock/alloc/dlopen/format 调用。
- **已知边界**：`unit_api_method_stub` 并发计数竞争已由 7.1 修复为原子计数；长路径 `ERROR_LEN` 已由 box64 提升至 512；32 位线程栈仅 `BOX32=ON` 编译级/代码路径，无 32 位 guest 运行时 fixture；宿主 16 KiB 页与 4 KiB 页 `madvise` 边界、隐藏测试 hook 依赖未 strip `.symtab`、以及 TSan 不覆盖未插桩 box64/引擎路径等限制仍按既有交接保留，不将 SKIP 或未插桩路径当作通过证据。`isa.tls_local_exec`（`isa` suite pass=23 skip=1）与 `loader.compile.tls_local_exec`/`loader.tls.local_exec` 为工具链 local-exec TLS 限制的明确 SKIP。

### 8.5 7.2 新增/修改的测试与入口

- 新增压力夹具：
  - `tests/stress/callback/stress_hostfunc_concurrent.c` + 共享 mock `tests/stress/callback/hostfunc_mock_engine.h`
  - `tests/stress/runtime/stress_threadpool_reload.c`
  - `tests/stress/exit/stress_fork_atexit_core.c`
  - `tests/stress/abi/stress_large_stack_args.c`
  - `tests/stress/loader/stress_engine_unload.c`
  - `tests/stress/loader/stress_old_stub.c`
- 测试兼容性修正（测试所有权内）：`stress_signal_signal_fastpath.c` 在 sanitizer 构建下禁用与运行时冲突的 malloc/format interposer；`stress_abi_engine_reentrant.c`、`stress_exit_cleanup.c` 增加 TSan 平台限制显式 SKIP；`stress_loader_*` 同样在 TSan 下显式 SKIP。
- 入口脚本：`tests/sanitizer/run_sanitizers.sh` 识别 rc=77 为平台/环境 SKIP（不计 PASS），摘要输出 `passed/skipped/failed` 计数；仍仅在存在 FAIL 时返回非零。
- 说明：以上验证使用 `/tmp/opencode/r72-final/` 独立构建目录，未污染主 `build/`；根仓库未 commit。

### 8.6 主构建回归与 7.3 policy 改动影响核查

- 7.3 改动（box64 `f30ab73a3` 将不完整的 `libxcb-render`/`libxcb-render-util` wrapped 分类改为 emulated，以及根 `src/loader/policy.c` 同步）已包含在当前主 `build/libweft.so`、`build/libweft-engine.so` 中；7.2 真实引擎压力夹具使用该构建重新运行，ASan+UBSan/plain 均 PASS，未出现因分类表变化导致的回归。7.2 压力夹具本身不直接覆盖 libxcb-render 分类用例；该 policy 变化由 7.3 与 loader suite 验证，本任务不重复声称其专项覆盖。
- 修复后主构建复核命令/结果：
  - `ctest --test-dir build --output-on-failure`：**20/20 passed**（RC=0；日志 `/tmp/opencode/r72_final_ctest.log`）。
  - `tests/spikes/run_root_build_smoke.sh build`：**PASS**，`libweft.so=16` / `libweft-engine.so=13`，`$ORIGIN` 引擎加载与 `weft_unload` 成功（RC=0；日志 `/tmp/opencode/r72_final_rootsmoke.log`）。
  - `tests/initial/suites/loader/run.sh`：**53 PASS / 2 SKIP / 0 FAIL**（RC=0；两 SKIP 为工具链 local-exec TLS：`loader.compile.tls_local_exec`、`loader.tls.local_exec`；日志 `/tmp/opencode/r72_final_loader.log`）。
  - `openspec validate weft-runtime-hardening --strict`：valid（RC=0）；`git diff --check` 与 `git -C third_party/box64 diff --check`：RC=0。
- 交接：7.3 已由并行任务完成/复核；7.4 已同步 `docs/api.md`/`docs/architecture.md`/`docs/exit.md`/`docs/packaging.md` 的 `ERROR_LEN=512`、75 项默认表与 6.10 最终边界，并在 `docs/review-findings.md` 回写全部 74 项状态、7.2 已修复数据竞争和 7.3 policy/真实库证据；7.5 仍需从干净 build 目录执行最终集成验收（本任务不提前宣称 7.5 完成）。
