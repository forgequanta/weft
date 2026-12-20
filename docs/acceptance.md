# Weft 最终集成验收报告（任务 7.5）

日期：2026-12-20
宿主机：LoongArch64（Loongson-3A6000，8 vCPU/8 线程），Loongnix GNU/Linux 25，
内核 `6.6.52-loong64`，gcc `14.2.0-19.lnd.1+b1`，glibc 2.43，GNU ld 2.44，
CMake 3.31.6，zig 0.17.1，openspec 2.4.1，宿主页 `16 KiB`（16384 bytes）；
`/usr/bin/Xvfb` 可用。

最终代码状态：
- 仓库根 `/home/wgq/workspace/weft` 未 commit，包含 1.x–7.4 累积改动；7.5 仅更新本报告。
- `third_party/box64` 子模块 HEAD：`f30ab73a36acf200900a676b50aa9ab640cf48ef`
  （`weft-loader: emulate incomplete libxcb-render wrappers`；相对基线
  `f9d704df57af33b0c4409cb00e9ef4cb46a2e648` 共 52 个线性提交），工作树干净。
- 7.5 执行期间 7.4 只读复核并行；观察到 `docs/review-findings.md`、
  `docs/architecture.md`、`docs/api.md` 等文档在 2026-12-20 00:16–00:17 更新，
  最终 `openspec validate --strict/--all` 与 `git diff --check` 在更新后的文档快照上
  执行通过。本报告只归档本次验收快照，不修改 7.4 文档或 `tasks.md` 勾选状态。
- 最终验收未重建/覆盖 legacy 基线：`build/box64/libbox64.so` 保持原有
  `2026-12-17 01:38:52 +0800`、107,107,904 bytes、sha256
  `a6721cc844887b1d589cfe7401d34b1ad57ac66805e1048db150f2e1cd925bc1`
  （验收前后一致）。

## 1. 干净构建（`build-clean`）

执行命令（日志 `/tmp/opencode/r75_clean_build.log`）：

```bash
cd /home/wgq/workspace/weft
rm -rf build-clean
cmake -S . -B build-clean -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-clean -j"$(nproc)"
```

结果：

- `R75_CONFIGURE_RC=0`，`R75_BUILD_RC=0`，命令返回码 0。
- 起止：`2026-12-20 00:10:47 +0800` → `2026-12-20 00:26:44 +0800`，
  总耗时 **957s**（约 16 分钟；含 box64 `weft-engine` ExternalProject 编译与
  LTO 链接）。
- 产物：
  - `build-clean/libweft.so`：1,213,128 bytes，sha256
    `8f685421befa2d81da7944a28f006c08bbb0e9d73f6a88df28e186086c5d8454`
  - `build-clean/libweft-engine.so`：106,750,240 bytes，sha256
    `8899f04e6b973aa026de4e31c72a9a8af691ebd73eaab27b3f792b702af37a4b`
- 根构建烟雾测试（日志 `/tmp/opencode/r75_root_smoke.log`）：

```bash
tests/spikes/run_root_build_smoke.sh build-clean
# RC=0（约 1s）
[PASS] exports: libweft.so=16 libweft-engine.so=13
[PASS] weft_load(NULL) loaded libweft-engine.so from $ORIGIN
[PASS] weft_unload() succeeded
run_root_build_smoke: PASS
```

- 干净构建的 `build-clean/box64/` 仅生成本次 `weft-engine` 子构建，不重新编译
  legacy `libbox64.so`。为让 `run_all.sh --all` 的 legacy exit 红证复用不可变基线，
  现场创建符号链接（不修改源码/不重建 box64）：
  `build-clean/box64/libbox64.so -> ../../build/box64/libbox64.so`；
  `sha256sum` 仍为上述 `a6721c...`。7.5 未修改 `tests/initial/run_all.sh`。

## 2. CTest（`build-clean`）

命令与日志：

```bash
ctest --test-dir build-clean --output-on-failure
# 日志：/tmp/opencode/r75_ctest.log；RC=0；外层耗时 28s（CTest 27.35s）
```

结果：**100% tests passed, 0 tests failed out of 20**。

| # | 测试 | 结果 | 用时 |
| --- | --- | --- | --- |
| 1 | `unit_abi_classify` | Passed | 0.00s |
| 2 | `unit_abi_layout` | Passed | 0.00s |
| 3 | `unit_abi_vaargs` | Passed | 0.00s |
| 4 | `unit_api_method_stub` | Passed | 0.21s |
| 5 | `unit_bridge_callback` | Passed | 0.61s |
| 6 | `unit_bridge_callback_abi_consistency_43` | Passed | 0.00s |
| 7 | `unit_bridge_callback_lifecycle` | Passed | 4.39s |
| 8 | `unit_bridge_vaargs_policy` | Passed | 0.00s |
| 9 | `unit_loader_deadcode` | Passed | 0.00s |
| 10 | `unit_loader_dl_api` | Passed | 0.15s |
| 11 | `unit_loader_dlclose` | Passed | 0.49s |
| 12 | `unit_loader_policy` | Passed | 0.00s |
| 13 | `unit_registry_registry` | Passed | 0.29s |
| 14 | `unit_runtime_context` | Passed | 0.32s |
| 15 | `unit_runtime_fork` | Passed | 0.49s |
| 16 | `unit_runtime_memory` | Passed | 0.35s |
| 17 | `unit_runtime_thread` | Passed | 19.69s |
| 18 | `unit_sig_sig` | Passed | 0.00s |
| 19 | `unit_signal_forward` | Passed | 0.35s |
| 20 | `unit_stub_ffi_stub` | Passed | 0.01s |

## 3. 端到端 suites 与 extras（`run_all.sh --all`，指向 `build-clean`）

命令（日志 `/tmp/opencode/r75_run_all_all.log`；RC=0；耗时 **87s**）：

```bash
WEFT_BUILD_DIR="$PWD/build-clean" \
WEFT_EXIT_LEGACY_OUT="$PWD/build-clean/exit_legacy" \
tests/initial/run_all.sh --all
```

结果：**Summary: 14/14 suites passed, 0 failed**；
**Extras summary: 5 passed, 0 skipped, 0 failed (total 5)**。
日志共 349 个 `[PASS]`、3 个 `[SKIP]`、0 个 `[FAIL]`。

### 3.1 suites 明细

| Suite | 结果 | PASS/SKIP/FAIL | 说明 |
| --- | --- | --- | --- |
| `abi` | PASS | 41/0/0 | 含 x87 精度、`large_stack_frame_160k`、`seccomp_large_frame_8m` |
| `basic` | PASS | 7/0/0 | load/unload 与基础调用 |
| `callbacks` | PASS | 13/0/0 | `callbacks.vaargs`、`callbacks.concurrent_registry` 等真实 E2E |
| `deps_check` | PASS | 7/0/0 | 依赖/符号负向与正向 |
| `dummy` | PASS | 2/0/0 | harness 正/负向基础 |
| `exit` | PASS | 21/0/0 | exit/atexit 生命周期与退出策略 |
| `fork` | PASS | 13/0/0 | atfork/child 恢复与限制边界 |
| `isa` | PASS | 23/1/0 | SKIP：`isa.tls_local_exec` |
| `loader` | PASS | 53/2/0 | SKIP：`loader.compile.tls_local_exec`、`loader.tls.local_exec` |
| `memory` | PASS | 19/0/0 | host/guest 内存边界与 `madvise`/`brk` |
| `negative` | PASS | 6/0/0 | 非法参数/配置负向 |
| `registry` | PASS | 31/0/0 | 含 `hard_resolver_error.{interp,dynarec}`、并发/真实解析 |
| `signals` | PASS | 15/0/0 | 宿主同步/异步信号共存、恢复与 `host_dispatch` |
| `threads` | PASS | 34/0/0 | 卸载/重载、TLS 清理、并发 owner 竞争与拒绝窗口 |

必要 SKIP（均不计为 PASS，原因明确）：

- `isa.tls_local_exec`：工具链在 x86_64 DSO 中拒绝
  `R_X86_64_TPOFF32` local-exec TLS relocation；
- `loader.compile.tls_local_exec`：同上，链接阶段拒绝 local-exec TLS；
- `loader.tls.local_exec`：工具链无法在 DSO 中生成 local-exec TLS。

### 3.2 extras 明细（全部使用 `build-clean` 产物）

| Extra | 结果 | 关键证据 |
| --- | --- | --- |
| `compat` | PASS | `tests/compat/test_nbl_shim_swap.sh`：shim wrapper、运行时错误、callback 安全注销、shutdown/reload、basic/vaargs/bad sign、errors no abort、repeat load/unload 全部 PASS |
| `real.smoke` | PASS | 日志显示 `real: build=/home/wgq/workspace/weft/build-clean/libweft.so (+libweft-engine.so)`；dynarec=0/1 version/free_loop/global_init 回调全 PASS |
| `perf` | PASS | 使用 `build-clean`；dynarec=0/1 `add+hello`/startup/RSS/100 次 load-unload stability 全 PASS；输出 `build-clean/acceptance/perf/` |
| `packaging.verify` | PASS | 使用 `build-clean`；两次构建哈希一致、payload 仅允许 11 文件、16/13 导出与依赖检查、SDK/deb 洁净 smoke 全 PASS |
| `legacy.exit_red` | PASS | 复用 `build-clean/box64/libbox64.so` 符号链接（sha256 不变）；attempt 1 复现 `rc=42 kind=hidden-crash`（含 `Sigfault/Segbus while quitting, exiting silently` 标记）；红证样本保存在 `build-clean/exit_legacy/repro_sample.log` |

`real.smoke` 在 `run_all --all` 中 Dynarec=0/1 均通过（version=`1.3.7.42`、
status=`47`、1000 次 `get_param_by_id`+`free` RSS 增量 0 KiB、
`event_cb_calls=1` type=58）；`--with-soak` 未在 `--all` 中请求，已按任务要求
另行直接运行 30s soak（见第 4 节）。

## 4. 真实 `libbrowserengine-x86_64.so` smoke 与 30s soak（clean build）

两条命令均显式使用 `WEFT_BUILD_DIR=$PWD/build-clean`：

```bash
WEFT_BUILD_DIR="$PWD/build-clean" tests/real/run_browser_engine.sh --smoke
# RC=0；耗时约 4s；日志 /tmp/opencode/r75_real_smoke.log

WEFT_BUILD_DIR="$PWD/build-clean" tests/real/run_browser_engine.sh --soak --duration 30
# RC=0；耗时约 65s（dynarec=0/1 各 30s）；日志 /tmp/opencode/r75_real_soak30.log
```

smoke 结果（dynarec=0 与 dynarec=1）：

- 真实引擎：`/opt/baidunetdisk/libbrowserengine-x86_64.so`（x86-64 ELF）；
  被加载构建为 `/home/wgq/workspace/weft/build-clean/libweft.so (+libweft-engine.so)`。
- `browser_engine_get_version()` = `1.3.7.42`；`get_param_by_id(0)` 返回非空临时
  HOME 配置路径、status=47；1000 次 `get_param_by_id` + `browser_engine_free`
  全成功，RSS 增量 0 KiB（dyn0 68624→68624 KiB，dyn1 104672→104672 KiB）。
- `browser_engine_global_init` / `global_uninit` 返回 0；真实触发
  `event_cb_calls=1`、type=58、payload=`{"status":"0","text":"百度网盘"}`；
  `log_cb_calls=0` 为无隔离 HOME 可选日志配置时的预期分支，非伪造。
- 无超时/信号；`netdisk_service` 的 guest x86 execve 按嵌入式 Weft 设计输出明确
  诊断并退出，由 runner 清理直接子进程。

soak 结果：

```text
[INFO] real.soak: dynarec=0 duration=30s display=:97 home=/tmp/weft-real.PsOLwi/run-dyn0/home
[PASS] real.soak.dyn0: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[INFO] real.soak: dynarec=1 duration=30s display=:97 home=/tmp/weft-real.PsOLwi/run-dyn1/home
[PASS] real.soak.dyn1: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[PASS] real.browser_engine_soak
```

两种模式均观察到 `browser engine version: 1.3.7.42`，30s 内无
`SIGSEGV`/`SIGABRT`/core 标记，无 `be-server` 进程，XDG runtime 无遗留 socket，
脚本清理应用与 Xvfb，无遗留临时目录/进程。真实库限制与根因详见
`docs/real-browserengine.md`：默认 wrapped 表需将不完整的
`libxcb-render.so`/`libxcb-render-util.so` 改归 emulated（box64
`f30ab73a3` + 根 `src/loader/policy.c`）；soak 使用临时空 HOME，未覆盖自动登录
业务路径，`netdisk_service` x86 CLI re-exec 限制保留。

## 5. 打包验证（独立执行，`build-clean`）

```bash
WEFT_BUILD_DIR="$PWD/build-clean" packaging/verify_package.sh
# RC=0；耗时约 38s；日志 /tmp/opencode/r75_packaging.log
```

结果：**PASS: weft packaging verification complete (13 checks)**。

- 两次 clean package 构建哈希完全一致；
- 产物：`build-clean/packaging/weft-sdk-0.1.0-loongarch64.tar.gz`
  （25,017,677 bytes，sha256
  `931a81abf639368164325eca1c32d01813b7cef08e52d9fc9d6223a4d6f76f45`）、
  `build-clean/packaging/weft_0.1.0_loong64.deb`
  （14,159,512 bytes，sha256
  `10b3fdd4007f85e3cb0c5662fbeecfc8724edbb6ad33a702ca8151aea08f68c2`）；
- SDK/deb 仅含允许的 11 个 payload 文件（+ SDK manifest）；二进制与
  `build-clean/libweft*.so` 逐字节一致；仅预期 ELF 共享库；deb control 仅
  control/postinst/postrm；
- 许可证/NBL 审计完整（NOTICES、box64 MIT LICENSE、Weft NOTICE 与仓库原件一致），
  无 NBL/box64 二进制输入；
- 精确符号/依赖：`libweft.so` 16 个公开导出、`libweft-engine.so` 13 个
  `weft_engine_*` 全局导出 + 允许的 4 个 LOCAL glue（`calloc/dlopen/dlsym/free`），
  `DT_NEEDED`/`ldd` 无 `libbox64`/`libnbl`/`libpython3`；RPATH 仅 `$ORIGIN`；
- SDK 与 deb 洁净 staged smoke 均通过（guest `add(3,4)=7`，`$ORIGIN` 引擎加载与
  unload 成功）。

许可证文件 sha256：`THIRD-PARTY-NOTICES.txt`
`9f1e57f82cf65bfcab130598863e877b57a0d45dc9fb27c701588231e06c6d6b`、
`third_party/box64/LICENSE`
`18731c3637a3dfc5859be67db7d315d438c531396a4ed15a9c88421b520e7883`、
`packaging/Weft-NOTICE.txt`
`138015971eb56bd97f74f8a2bd5769fb8efd016c3e746e49ee8571327aae3490`。

## 6. OpenSpec 与版本/差异检查

```bash
openspec validate weft-runtime-hardening --strict
# RC=0：Change 'weft-runtime-hardening' is valid
# 日志：/tmp/opencode/r75_openspec_strict.log

openspec validate --all
# RC=0：5 passed, 0 failed (5 items)
# 日志：/tmp/opencode/r75_openspec_all.log
```

- `git diff --check`（根仓库）：RC=0；
- `git -C third_party/box64 diff --check`：RC=0；
- box64 HEAD `f30ab73a36acf200900a676b50aa9ab640cf48ef`，子模块工作树干净；
- 7.4 状态核对：`docs/review-findings.md` 共 74 个 Finding 标题、74 个最终状态、
  0 个 `待讨论`；`docs/testing.md` 已记录 7.2/7.3/7.4 结果与本轮 20/20、14/14、
  extras 5/5 基线。

## 7. 消毒器最终证据（7.2 收尾复核）

7.2 最终构建目录保留在 `/tmp/opencode/r72-final/`（独立于 `build/` 与
`build-clean/`）。核对当前生产/测试源文件与 7.2 最终日志时间戳：`src/**`、
`include/**`、`tests/sanitizer/**`、`tests/stress/**`、
`third_party/box64/libweft/**` 均无晚于 `/tmp/opencode/r72_final_asan.log`
的修改（后续 7.3/7.4/7.5 仅涉及 `src/loader/policy.c` 在 7.2 重建前已包含、
`tests/real/**`、`docs/**`、`tests/initial/suites/loader/loader_runner.c` 等）。
为确认最终代码快照一致，在现有独立 sanitizer build root 上增量复跑完整压力矩阵：

| 矩阵 | 最终复跑日志 | 结果 |
| --- | --- | --- |
| ASan+UBSan `--stress asan-ubsan` | `/tmp/opencode/r75_asan_rerun.log`（RC=0，约 6s） | **passed=15 skipped=0 failed=0**；无 heap-use-after-free/buffer-overflow/UBSan 报告 |
| TSan `--stress tsan` | `/tmp/opencode/r75_tsan_rerun.log`（RC=0，约 4s） | **passed=11 skipped=4 failed=0**；无 TSan race report |
| Plain `--stress --plain` | `/tmp/opencode/r75_plain_rerun.log`（RC=0，约 5s） | **passed=15 skipped=0 failed=0** |

TSan 4 个平台 SKIP（不计 PASS，均有替代验证）：

1. `stress_abi_engine_reentrant`：TSan 运行时不能与未插桩 box64 引擎/JIT 信号路径
   共存；替代为 ASan+UBSan/plain PASS + 纯 Weft TSan 压力；
2. `stress_exit_cleanup`：TSan 与 box64 guest signal/exit 路径冲突；替代为
   ASan+UBSan/plain PASS + `stress_exit_fork_atexit_core` TSan PASS；
3. `stress_loader_engine_unload`：依赖未插桩 box64 引擎信号/JIT；替代为
   ASan+UBSan/plain PASS + 纯 Weft snapshots TSan 压力；
4. `stress_loader_old_stub`：依赖未插桩 box64 引擎/JIT；替代为 ASan+UBSan/plain
   PASS + 纯 Weft stale-hook/resolver TSan 压力。

已修复数据竞争：`src/runtime/context.c` 的 `singleton_ctx_reset` 曾整结构体
`memset` 写 `_Atomic state` 与并发 `weft_ctx_is_live` 原子读竞争；当前已分离
原子状态与普通字段，`stress_signal_signal_unload_race` 在 TSan 下通过
（本轮 200 cycles/5226 handler attempts 无违规）。7.2 原始最终日志仍保留：
`/tmp/opencode/r72_final_smoke.log`（2/2）、`r72_final_asan.log`（15/15）、
`r72_final_tsan.log`（11/4 SKIP）、`r72_final_plain.log`（15/15）。

## 8. 红 → 绿证据索引

| 主题/任务 | 红态/历史证据 | 转绿实现/提交 | 最终验证证据 |
| --- | --- | --- | --- |
| 1.x 根构建/导出/打包/测试卫生 | `docs/review-findings.md` TST-01–08、1.5 假产物负向自检、历史无 `libweft-engine.so`/17→20 ctest 缺口 | 根 CMake `WeftEngine.cmake`、`packaging/verify_package.sh`、`tests/sanitizer/run_sanitizers.sh` | 本报告第 1、2、5、6 节；`/tmp/opencode/r75_clean_build.log`、`r75_root_smoke.log`、`r75_packaging.log` |
| 2.x ABI 握手/单例 context/TLS/atfork | 2.1–2.9 红态用例与 `docs/review-findings.md` ARC-01/02/03/LIF-08/09/11/LIF-21 | box64 `e3cc4886d`、`c3cafdb90`、`98f1d02c4`、`bffc8613a` 等；Weft context/error/thread/fork 实现 | `ctest` 20/20（`unit_runtime_context/fork/memory/thread/signal_forward`）；`/tmp/opencode/r75_ctest.log` |
| 3.x callback/registry 生命周期、ABBA、旧 stub | 历史 ASan `heap-use-after-free`（LIF-02）、TSan race（LIF-02）、`docs/testing.md` 第 7/8 章 | box64 `91a9a9744`、`503b4f6c5`、`61dfc1d69`、`ff67364f9` 等 | `callbacks` 13/13、`registry` 31/31；ASan+UBSan/TSan `stress_bridge_registry_lifecycle`、`stress_callback_*` PASS（第 7 节） |
| 4.x 签名/ABI/vaargs/x87/调用帧与返回值 | 4.1/4.3/4.5/4.7/4.9 红态与 review ARC-08/09/10/11、ABI-01–13 | box64 `5945805a2`、`3059ae766`、`a871d4730`、`bffc8613a`、`bf996b8d4` 等；Weft `abi/`、`stub/ffi`、`bridge/vaargs` | `abi` 41/0、`callbacks` 13/13、`unit_abi_*`/`unit_stub_ffi_stub`/`unit_bridge_*` Passed；`stress_abi_large_stack_args` ASan/TSan/plain PASS |
| 5.x loader 搜索隔离/策略/IFUNC/resolver/dlclose | 5.1/5.4 红态与 review ARC-04/05/06、LDR-01–09/LIF-13/14/17 | box64 `d964faf7e`、`10e0be47b`、`6c528d8f1`、`f24529a2d`、`a20e6e9cb`、`1134852da`、`fb387b49b`、`f30ab73a3` 等 | `loader` 53 PASS/2 工具链 SKIP、`registry` 31、`stress_loader_*` ASan/plain PASS；TLS/策略/旧 stub 证据见第 3、7 节 |
| 6.x 信号/内存/exit/线程/fork 生命周期 | 6.1/6.3/6.5/6.8 红态与 review LIF-03–07/15/16/18、LDR-01/02/09、ARC-07 | box64 `74ca49341`、`f23daddf5`、`550243fc0`、`325b01a25`、`550a0cdfc`、`196502684`、`fdb4525f1`、`550a...`/`6deea4333` 等 | `signals` 15/15、`memory` 19/19、`threads` 34/34、`fork` 13/13、`exit` 21/21；`stress_signal_*`/`stress_exit_*` ASan/TSan/plain 结果见第 7 节 |
| 7.1 覆盖矩阵补齐 | 旧 `docs/testing.md` 覆盖缺口（TST-07）；`CR-`/旧 stub/vaargs 缺失 | 7.1 测试与 `ERROR_LEN=512` box64 `fb387b49b`、`docs/testing.md` 第 7/8 章 | 本轮 clean `callbacks`/`loader`/`registry` 全绿灯；`unit_api_method_stub` Passed |
| 7.2 ASan+UBSan / TSan 压力与 context race | 历史 UAF/TSan race；`singleton_ctx_reset` 数据竞争 | context `_Atomic` 分离修复（实现代码）；保留 4 个 TSan 平台显式 SKIP + 替代验证 | 第 7 节：ASan 15/0/0、TSan 11/4/0、plain 15/0/0；日志 `r75_*_rerun.log` 与 `r72_final_*` |
| 7.3 真实库 `xcb_render_*` 阻塞 → PASS | 基线 `/tmp/opencode/r73_baseline_smoke0.log`：emulated `libcairo.so.2` 缺 `xcb_render_composite_glyphs_32` 等；`docs/real-browserengine.md` 记录 | `src/loader/policy.c` 与 box64 `f30ab73a3` 将不完整 wrapped `libxcb-render.so`/`libxcb-render-util.so` 改 emulated；runner 补 `struct_size`/`abi_version` | 第 4 节 `r75_real_smoke.log`/`r75_real_soak30.log`；extras `real.smoke` PASS；`docs/real-browserengine.md` |
| 7.4 Finding 闭环与文档一致性 | 旧 review 存在待讨论/未回写项、旧 128 截断/旧 wrapped 表/旧 ctest 计数 | `docs/review-findings.md` 74 项全部最终状态；同步 api/architecture/testing/exit/packaging/real 文档；box64 `fb387b49b`/`f30ab73a3` 记录 | 74 状态/74 标题/0 待讨论；`openspec validate --strict` valid、`--all` 5/0；`git diff --check` RC=0；最终快照 00:16–00:17 后验证 |
| 真实 legacy exit 红证（2.5） | 旧 unmodified `libbox64.so` 多线程 guest `exit(42)` 崩溃/隐藏崩溃 | 保留基线红证，不重建 legacy；6.8/6.9 已在 Weft embedded 路径修复清理并发 | `tests/initial/run_all.sh --all` 中 `legacy.exit_red` PASS：attempt 1 `rc=42 hidden-crash`，`build-clean/exit_legacy/repro_sample.log`；基线 sha 前后不变 |

## 9. 已知限制与残余风险

- **非安全沙箱**：Weft 与 guest 共享进程地址空间；内存/`madvise`/`brk` 检查只防
  误伤宿主映射，不是恶意 guest 隔离边界，且存在多线程 TOCTOU 窗口；不可信代码
  需宿主进程/容器隔离。
- **ABI/回调明确不支持项**：公开 host→guest stub 不支持 `A`（va_list）参数与静态
  `V` 变参（返回 `WEFT_ERR_UNSUPPORTED`）；结构化变参仅 hostfunc 注册/callback
  方向支持；`_Complex` 不支持；`RTLD_NEXT` 在公开 `weft_dlsym*` 始终
  `WEFT_ERR_UNSUPPORTED`；显式 handle `dlsym` 采用 box64 库+依赖递归语义。
- **LIF-12 fork 延后部分**：非静默点 fork（其它线程正在执行任意 guest 操作或持
  非 Weft 锁/半更新模块状态）不保证完整进程快照；需要一致快照时应在静默点 fork
  或使用进程隔离。
- **32 位边界**：`BOX32=ON` 线程栈/清理等路径目前仅编译级 + 代码路径校验，仓库
  无 32 位 guest fixture/suite 运行时红转绿证据。
- **平台 SKIP**：TSan 对 4 个依赖未插桩 box64 引擎/JIT/信号路径的 stress 夹具
  显式 SKIP（不计 PASS），以 ASan+UBSan/plain 15/15 与纯 Weft TSan 夹具替代；
  工具链限制导致 `isa.tls_local_exec` 1 个与 `loader` 2 个 local-exec TLS SKIP。
- **真实库限制**：30s soak 使用临时空 HOME，未使用自动登录账号 HOME，不宣称
  覆盖真实业务长时登录路径；嵌入式 Weft 无 x86-exe CLI re-exec，真实库内
  `netdisk_service` helper 由 runner 诊断退出并清理；旧 NBL/box64 的两个自动登录
  负载崩溃未在临时 HOME 30s soak 复现，保留 `dynarec=0` 回退建议。
- **宿主页与 x87/loader 遗留**：主目标平台为 LoongArch64 16 KiB 页；4 KiB 宿主页
  `MADV_DONTNEED` 分支未做与 16 KiB 分支等价的逐 guest 页二次校验；部分 x87
  legacy raw 10 字节拷贝与调试 `PrintLD` 待统一清理；`ERROR_LEN=512` 诊断仍可能
  截断超长路径；box64 与 root policy/默认搜索集仍是两份需同步的静态表（后续建议
  生成共享表头消除漂移）。
- **测试/构建卫生**：隐藏内部测试 hook 依赖未 strip `.symtab`；clean build 的
  `weft-engine` LTO 链接耗时约 16 分钟；legacy `libbox64.so` 基线不在 clean
  build 中重建，而是显式复用既有不可变产物。
- **未 commit 风险**：根仓库全部改动仍在工作树（含 1.x–7.4 实现及本报告），
  合并/归档前需由主控按发布流程审查并提交；7.4 只读复核若在最终归档前再修改
  文档，应重跑 `openspec validate --strict`、`git diff --check` 及本报告相关文档
  检查。

## 10. 清理与主控交接

- 最终检查无遗留 `be-server`、`Xvfb`、`baidunetdisk`、`runner_browser_engine`、
  `bench_*`、`run_all.sh` 等测试进程；无遗留 `/tmp/weft-*` 临时目录；
  legacy 红证产物仅保留在 `build-clean/exit_legacy/`；打包验证输出保留在
  `build-clean/packaging/`；perf 输出保留在 `build-clean/acceptance/perf/`。
- 7.5 未修改生产源码、box64、CMake、`packaging/*`、`docs/` 其它文件或
  `openspec/changes/weft-runtime-hardening/tasks.md`；仅写入本报告。
- 建议主控：在 7.4 复核最终确认无新增文档修改后，勾选 `tasks.md` 的 7.4/7.5，
  按项目流程归档 `weft-runtime-hardening`；归档前如需提交根仓库，请包含根
  `src/loader/policy.c`、`tests/real/runner_browser_engine.c` 及全部 1.x–7.4
  累积改动，并保留 box64 子模块 HEAD `f30ab73a3`。
