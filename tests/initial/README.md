# Weft 初始端到端测试（initial suites）

本目录提供 Weft 的 TDD 端到端测试基础设施，面向“宿主进程内加载 x86_64 guest 共享库”的测试场景，同时包含不依赖 weft 实现的 dummy suite 用于验证 harness 自身。

## 文件布局

- `common.h`：宿主 C 测试使用的轻量断言与输出宏：
  - `TEST_PASS(name)` 输出 `[PASS] <name>`
  - `TEST_FAIL(name, fmt, ...)` 输出 `[FAIL] <name>: ...` 并累计失败数
  - `ASSERT_EQ`、`ASSERT_NE`、`ASSERT_TRUE`、`ASSERT_FALSE`、`ASSERT_STREQ`、`ASSERT_NOT_NULL`、`ASSERT_NULL`
  - `TEST_SUMMARY(name)`：无失败时输出 `[PASS] <name>` 并返回 0；有失败时返回 1
- `build_guest.sh`：用 `zig cc` 交叉编译 x86_64 guest `.so`。
- `run_all.sh`：自动发现并按字典序运行 `suites/*/run.sh`。
- `suites/dummy/`：dummy suite，仅依赖宿主 C 编译器，验证编译、fork 隔离、退出码检查和 `[PASS]`/`[FAIL]` 输出。
- `../cmake/WeftTests.cmake`：自动将 `tests/unit/**/test_*.c` 注册为 CTest 可执行文件并链接 `weft_core`。

## build_guest.sh 用法

```bash
tests/initial/build_guest.sh <source.c> <output.so> [extra zig cc args...]
```

- 默认调用 `zig cc -target x86_64-linux-gnu -shared -fPIC -O2`。
- 环境变量 `ZIG=/path/to/zig` 可覆盖编译器。
- 参数不足、源文件不存在或编译失败时返回非 0（并打印用法/错误到 stderr）。
- 额外参数（如 `-lm`、`-Wl,-rpath,...`、`-I...`）原样追加给 `zig cc`。

示例：

```bash
tests/initial/build_guest.sh guest_basic.c build/guest_basic.so
```

## suite 契约

每个 suite 是 `tests/initial/suites/<name>/` 目录，至少包含可执行的 `run.sh`：

1. **输出约定**：每行以 `[PASS]` 开头表示通过项，以 `[FAIL]` 开头表示失败项；`[SKIP]` 可附带原因；run_all 统计 SKIP 不计为 PASS，但返回 0 且至少有一个 PASS 或 SKIP 的 suite 视为可接受（无任何 PASS/SKIP 的静默 suite 判为失败）。
2. **返回码约定**：所有检查通过返回 0；任何失败返回非 0。
3. **`--compile`**：仅编译 fixture 并返回 0（供 `run_all.sh --compile-only` 与测试发现阶段使用），可输出 `[PASS] ...`。
4. **`--no-fork`**：可选支持；用于调试时禁用子进程隔离。`run_all.sh --no-fork` 会同时导出 `WEFT_NO_FORK=1` 并把 `--no-fork` 传给每个 suite。
5. **fork 隔离**：实际用例建议通过宿主 `fork()` 在子进程中执行，父进程检查退出码、信号（`WIFSIGNALED`）、fd/子进程状态等，避免单个崩溃污染整个 runner。
6. **环境变量**：
   - `WEFT_BUILD_DIR`：build 目录（默认 `<repo>/build`），suite 应用它定位 `libweft.so`、`libweft-engine.so` 等产物。
   - `WEFT_NO_FORK`：`1` 表示禁用 fork 隔离（调试）。
   - `WEFT_COMPILE_ONLY`：`1` 表示仅编译。
7. **构建 guest**：guest `.so` 统一通过 `tests/initial/build_guest.sh`（即 `zig cc -target x86_64-linux-gnu -shared -fPIC ...`）生成。

## run_all.sh 用法

```bash
tests/initial/run_all.sh [options] [suite ...]
```

- 无 suite 参数：按字典序自动运行 `suites/*/run.sh` 全部 suite。
- 指定 suite：可传 suite 名（如 `dummy`）、suite 目录路径或 `run.sh` 路径。
- `--self-check`：运行 harness 正向/负向自检（见下）。
- `--no-fork`：导出 `WEFT_NO_FORK=1` 并传 `--no-fork` 给 suite。
- `--compile-only`：导出 `WEFT_COMPILE_ONLY=1` 并传 `--compile` 给 suite，仅验证夹具可编译。
- `--all`：兼容保留参数，等价于运行全部 suite。
- `-h`/`--help`：显示帮助。

`run_all.sh` 使用 `set -u` 但不启用盲目 `set -e`，以便统计每个 suite 结果。判定失败条件：suite 返回非 0、输出包含 `[FAIL]` 行、没有任何 `[PASS]`/`[SKIP]` 输出（避免空跑误报通过），或超过 per-suite 超时（`WEFT_SUITE_TIMEOUT`，默认 180s）。全 `[SKIP]` 且返回 0 的 suite 视为可接受。全部通过返回 0，否则返回 1。

环境变量 `WEFT_BUILD_DIR` 可指定 build 目录（默认仓库根下的 `build/`）。

示例：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
tests/initial/run_all.sh --self-check
tests/initial/run_all.sh
tests/initial/run_all.sh dummy --compile-only
tests/initial/run_all.sh --no-fork dummy
```

## `--self-check` 的意义

`--self-check` 验证测试基础设施本身能够同时识别“通过”和“失败”，并验证 fake suite 的 marker/timeout 判定，防止出现只输出 PASS 或永远返回 0 的假绿灯：

1. **正向**：运行 `suites/dummy/run.sh`，要求返回 0、输出 `[PASS]` 且没有 `[FAIL]`。
2. **负向篡改**：运行 `suites/dummy/run.sh --tamper`（故意把期望值从 5 改成 6），要求返回非 0 且输出 `[FAIL]`；也可用 `EXPECT_OVERRIDE=6 tests/initial/suites/dummy/run.sh` 复现。
3. `--self-check` 自身只有在“正向确实 PASS 且负向确实 FAIL”时返回 0，否则输出 `[FAIL] self-check: ...` 并返回非 0。

直接查看负向路径（应输出 `[FAIL]` 且退出码非 0）：

```bash
tests/initial/suites/dummy/run.sh --tamper; echo $?
```

## CTest 单元测试（cmake/WeftTests.cmake）

根 `CMakeLists.txt` 在 `cmake/WeftTests.cmake` 存在时包含它：

- 调用 `enable_testing()`。
- 用 `file(GLOB_RECURSE ... CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/test_*.c")` 自动收集 `tests/unit/**/test_*.c`。
- 每个测试源生成唯一可执行目标名（相对路径中的 `/` 等替换为 `_`，例如 `tests/unit/sig/test_sig.c` → `unit_sig_test_sig`），链接 `weft_core`（PUBLIC include 目录自动继承），输出到 `build/tests/unit/`，并 `add_test` 注册到 CTest。
- 即使当前没有任何 `tests/unit/**/test_*.c`，配置阶段也能成功；新增测试文件后 CMake 通过 `CONFIGURE_DEPENDS` 自动重新扫描。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure -R unit_sig
```
