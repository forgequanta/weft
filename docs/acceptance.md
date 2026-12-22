# Weft 最终集成验收报告（`weft-runtime-simplification`）

- 日期：2026-12-20
- 宿主机：LoongArch64（Loongson-3A6000，8 vCPU/8 线程），Loongnix GNU/Linux 25，
  内核 `6.6.52-loong64`，GCC `14.2.0-19.lnd.1+b1`，glibc 2.43，GNU ld 2.44，
  CMake 3.31.6，zig 0.17.1，宿主页 `16 KiB`（16384 bytes），`/usr/bin/Xvfb` 可用。
- 代码状态：仓库根包含 `weft-runtime-simplification` 的未提交实现与文档改动；
  `third_party/box64` 工作树包含本 change 的未提交补丁（基线 fork HEAD 为
  `f30ab73a36acf200900a676b50aa9ab640cf48ef`）。验收期间**未修改生产源码**；初始
  clean build 后发现两处旧契约测试问题（`unit_api_method_stub` 未迁移内建强 mock；
  `compat` 保留旧“注销后调用回调”断言），由第 2 组修复测试后对 clean build 做增量
  重建并重跑（root/engine 产物时间戳与 SHA-256 未变），最终 `g8b` CTest 22/22 与
  `run_all` extras 4/1/0 才全绿；最终结果与证据见第 2/3 节。
- 证据日志均保留在 `/tmp/opencode/`；干净构建目录为
  `/tmp/opencode/weft-build-final-clean`。最终测试矩阵、覆盖说明与 x87 性能观察同步
  记录在 `docs/testing.md`；公开契约与已知边界见 `docs/api.md`、`docs/exit.md`、
  `docs/architecture.md`、`docs/review-findings.md`。

## 1. 干净构建（Clean Build）

标准默认 CMake 配置（完整 box64 `weft-engine` ExternalProject 构建）：

```bash
rm -rf /tmp/opencode/weft-build-final-clean
cmake -S . -B /tmp/opencode/weft-build-final-clean -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build /tmp/opencode/weft-build-final-clean -j"$(nproc)"
```

结果（日志 `/tmp/opencode/g8-clean-configure.log`、`/tmp/opencode/g8-clean-build.log`）：

- 配置与构建返回码均为 0（`CLEAN_BUILD_RC=0`）；`weft-engine` ExternalProject
  完整配置/编译并输出同目录引擎。
- 产物与 sha256：
  - `/tmp/opencode/weft-build-final-clean/libweft.so`（1,208,664 bytes）：
    `50406a88d22cb293bc6dd3c35c8feb20ef16d308598651dbcf512a53ca98986a`
  - `/tmp/opencode/weft-build-final-clean/libweft-engine.so`（106,638,264 bytes）：
    `a20abf020f7cf545794e84b1a5d2e3a08cf5f27011e6f9c8cf36fbd8b23003f4`
- 同目录 `libweft.so` + `libweft-engine.so` 满足确定性 `$ORIGIN` 加载、同版本私有协议
  v2 成对部署；打包验证另行确认公开 16 导出、内部引擎显式允许列表（当前 14 项接口 +
  4 个允许 LOCAL glue）、无禁用依赖/RPATH。
- clean build root smoke 补充运行（日志 `/tmp/opencode/g8b-root-smoke.log`，rc=0）：

```bash
TMPDIR=/tmp/opencode bash tests/spikes/run_root_build_smoke.sh \
  /tmp/opencode/weft-build-final-clean
```

输出 `[PASS] exports: libweft.so=16 libweft-engine.so=14 (explicit allowlist)`、
`$ORIGIN` 加载/卸载与缺少同目录引擎时拒绝从 `LD_LIBRARY_PATH` 加载；root smoke
自身只校验 14 个 GLOBAL/WEAK 引擎导出，4 个允许 LOCAL glue
（`calloc`/`dlopen`/`dlsym`/`free`）由第 5 节 `packaging/verify_package.sh`
（packaging verification PASS）校验。
- 验收过程说明：首次 `g8-ctest.log` / `g8-run-all.log` 暴露上述两处测试侧旧契约问题；
  测试修复后执行增量重建（`g8b-incremental-build.log`，主要重建 `unit_api_method_stub`
  与相关测试目标；`libweft.so`/`libweft-engine.so` 保持初始 15:31 构建时间戳，SHA-256
  仍与上面一致），随后重跑得到 `g8b-ctest.log` 22/22 与 `g8b-run-all.log`
  suites 14/14、extras 4/1/0 的最终全绿结果。

## 2. CTest（干净构建）

```bash
ctest --test-dir /tmp/opencode/weft-build-final-clean --output-on-failure
# 日志：/tmp/opencode/g8b-ctest.log；CTEST_RC=0；总耗时 7.30s
```

结果：**100% tests passed, 0 tests failed out of 22**，**0 CTest SKIP**。

| # | 测试 | 结果 | 用时 |
| --- | --- | --- | --- |
| 1 | `unit_abi_classify` | Passed | 0.00s |
| 2 | `unit_abi_layout` | Passed | 0.00s |
| 3 | `unit_abi_vaargs` | Passed | 0.00s |
| 4 | `unit_api_engine_loading` | Passed | 0.14s |
| 5 | `unit_api_engine_protocol` | Passed | 0.00s |
| 6 | `unit_api_method_stub` | Passed | 0.28s |
| 7 | `unit_bridge_callback` | Passed | 0.38s |
| 8 | `unit_bridge_callback_abi_consistency_43` | Passed | 0.00s |
| 9 | `unit_bridge_callback_lifecycle` | Passed | 0.08s |
| 10 | `unit_bridge_vaargs_policy` | Passed | 0.00s |
| 11 | `unit_loader_deadcode` | Passed | 0.00s |
| 12 | `unit_loader_dl_api` | Passed | 0.17s |
| 13 | `unit_loader_dlclose` | Passed | 0.57s |
| 14 | `unit_loader_policy` | Passed | 0.00s |
| 15 | `unit_registry_registry` | Passed | 0.03s |
| 16 | `unit_runtime_context` | Passed | 0.18s |
| 17 | `unit_runtime_fork` | Passed | 0.55s |
| 18 | `unit_runtime_memory` | Passed | 0.51s |
| 19 | `unit_runtime_thread` | Passed | 3.93s |
| 20 | `unit_sig_sig` | Passed | 0.00s |
| 21 | `unit_signal_forward` | Passed | 0.44s |
| 22 | `unit_stub_ffi_stub` | Passed | 0.01s |

说明：`unit_api_method_stub` 自身汇总为 2267 passed / 0 failed / 1 skipped，内部打印
1 条可审计 `[SKIP]` 子项：存在配对引擎时为 `[SKIP] real engine integration not
exercised in 3.7 unit test (mock engine ops used); libweft-engine.so present,
end-to-end real-engine wiring covered by 3.8/6.6`，缺失时为 `[SKIP]
libweft-engine.so not present; mock engine ops used`（mock engine ops 覆盖 stubs，
真实引擎接线由 E2E 套件覆盖）；该内部子项不是 CTest `SKIP_RETURN_CODE` 的 skipped
测试，本干净构建 CTest 层 0 skipped、该测试判定 Passed。

## 3. 端到端 suites 与 extras（干净构建）

```bash
WEFT_BUILD_DIR=/tmp/opencode/weft-build-final-clean tests/initial/run_all.sh --all
# 日志：/tmp/opencode/g8b-run-all.log；RUN_ALL_RC=0
```

结果：

- **Summary: 14/14 suites passed, 0 failed**
- **Extras summary: 4 passed, 1 skipped, 0 failed (total 5)**

### 3.1 suites 明细

| Suite | 结果 | PASS/SKIP/FAIL | 关键说明 |
| --- | --- | --- | --- |
| `abi` | PASS | 41/0/0 | 含 `abi.x87_precision_cw`、`abi.long_double`、`abi.large_stack_frame_160k`、`abi.seccomp_large_frame_8m`、`abi.va_list_a_rejected` |
| `basic` | PASS | 7/0/0 | load/unload、基础调用、重复 dlopen/dlclose、unload 清理句柄 |
| `callbacks` | PASS | 13/0/0 | bridge 透明性标量/浮点/结构体/inout/重入、多线程、`callbacks.concurrent_registry`、`callbacks.unregister`、`callbacks.vaargs` |
| `deps_check` | PASS | 7/0/0 | 依赖/符号正负向与 JSON 输出 |
| `dummy` | PASS | 2/0/0 | harness 正/负向基础 |
| `exit` | PASS | 21/0/0 | 退出策略、并发 cleanup、`cxa_finalize` 竞争、TLS 析构/fini |
| `fork` | PASS | 14/0/0 | atfork/child 恢复、`fork.atfork_concurrent_register_unload_fork` 300 次注册+并发 fork+卸载、single registration、vfork/clone |
| `isa` | PASS | 23/1/0 | `isa.x87_longdouble`；SKIP：`isa.tls_local_exec`（见 3.3） |
| `loader` | PASS | 46/2/0 | 共享 75 项策略表/搜索隔离、IFUNC/ELF/sstrip、dlclose 依赖/关闭失败/路径别名/wrapped 资源、atfork；SKIP：2 个 toolchain local-exec TLS（见 3.3） |
| `memory` | PASS | 19/0/0 | `map_fixed_*`、`madvise_host_*`/`guest_allowed`/`edges`、brk 保护与故障、premap ASLR |
| `negative` | PASS | 6/0/0 | 非法参数/配置/句柄/签名负向 |
| `registry` | PASS | 33/0/0 | interp+dynarec 两模式、`unregister_resolution`、`hard_resolver_error`、`hostdata_not_callable`、并发 `threaded`、`public_api` |
| `signals` | PASS | 15/0/0 | 宿主 handler 共存/条件恢复、`host_dispatch`、`SA_SIGINFO`/ucontext、链式转发、crash 诊断 |
| `threads` | PASS | 32/0/0 | 合法并发、pool reload、TLS/worker 清理、active call 停止后卸载、slow worker 静默后卸载、global owner race、unload many threads、未加载卸载隔离 |

### 3.2 extras 明细

| Extra | 结果 | 关键证据 |
| --- | --- | --- |
| `compat` | PASS | `tests/compat/test_nbl_shim_swap.sh`：shim wrapper、运行时错误、`shim.callback_unregister_contract`、shutdown/reload、basic/vaargs/bad runtime signature/errors no abort/repeat load-unload 全 PASS |
| `real.smoke` | PASS | 真实 `libbrowserengine-x86_64.so`；dynarec=0/1 `version`/`free_loop`/`global_init_callback` 全 PASS；`real.browser_engine_smoke` PASS |
| `perf` | PASS | `tests/perf/bench_calls.sh`：dynarec=0/1 `add+hello`、startup、RSS、100 次 load/unload stability 全 PASS；摘要 `pass_markers=10 fail_markers=0 skip_markers=0` |
| `packaging.verify` | PASS | 内嵌于 `--all` 执行，13 checks PASS（与第 5 节独立执行一致） |
| `legacy.exit_red` | SKIP | clean build 无 `build/box64/libbox64.so`，脚本不重建 box64（见 3.3；非 FAIL，不计 PASS） |

### 3.3 SKIP 汇总（不计 PASS）

本验收所有 SKIP 单列如下，均有明确原因/替代证据：

| 位置 | SKIP 项 | 原因 | 处理/替代 |
| --- | --- | --- | --- |
| suites | `isa.tls_local_exec` | 工具链/链接器拒绝 x86_64 DSO 中 `R_X86_64_TPOFF32` local-exec TLS relocation | 工具链限制，保留普通 TLS 模型测试（`isa.tls_models` PASS） |
| suites | `loader.compile.tls_local_exec` | 同一工具链链接阶段拒绝 local-exec TLS | 工具链限制 |
| suites | `loader.tls.local_exec` | 工具链无法在 DSO 生成 local-exec TLS | 工具链限制；其它 TLS 模型 PASS |
| extras | `run_all.extra.legacy.exit_red` | 默认干净 CMake 构建不生成 `box64/libbox64.so`，脚本不重建 box64 | 保留 legacy exit 红证脚本；在具备不可变基线 `libbox64.so` 的环境可单独复现 |
| sanitizer TSan | `stress_abi_engine_reentrant` | 未插桩 box64 engine/JIT/信号 runtime 与 TSan 冲突 | ASan+UBSan/plain PASS + 纯 Weft TSan ABI/栈压力替代 |
| sanitizer TSan | `stress_exit_cleanup` | 未插桩 box64 guest signal/exit 路径与 TSan 冲突 | ASan+UBSan/plain PASS + `stress_exit_fork_atexit_core` TSan PASS |
| sanitizer TSan | `stress_loader_engine_unload` | 依赖未插桩 box64 engine 信号/JIT | ASan+UBSan/plain PASS + `stress_loader_mock_lifecycle` TSan PASS |
| sanitizer TSan | `stress_loader_old_stub` | 依赖未插桩 box64 engine/JIT | ASan+UBSan/plain PASS + `stress_loader_mock_lifecycle` TSan PASS |

无其它 SKIP；CTest 层 0 SKIP。

## 4. 真实 `libbrowserengine-x86_64.so` smoke 与 30s soak

smoke 在 `run_all --all` 的 `real.smoke` 中使用干净构建产物执行，日志
`/tmp/opencode/g8b-run-all.log`；单独 soak 命令：

```bash
WEFT_BUILD_DIR=/tmp/opencode/weft-build-final-clean \
  tests/real/run_browser_engine.sh --soak --duration 30
# 日志：/tmp/opencode/g8-real-soak30.log；REAL_SOAK_RC=0
```

smoke 结果（dynarec=0/1 均 PASS）：

- `browser_engine_get_version()` = `1.3.7.42`；`get_param_by_id(0)` 返回隔离临时 HOME 下
  非空路径、status=56（环境相关库状态值，测试只断言字符串非空与 free 行为）。
- 1000 次 `get_param_by_id` + `browser_engine_free` 全成功，RSS 增量 0 KiB
  （dyn0 67952→67952 KiB，dyn1 104352→104352 KiB；引用最终日志
  `/tmp/opencode/g8b-run-all.log`）。
- `browser_engine_global_init`/`global_uninit` 返回 0，真实触发 common-event callback
  `event_cb_calls=1`、`event_type=58`、payload 非空；`log_cb_calls=0` 为无隔离 HOME 可选
  日志配置的预期分支。
- 无超时/信号；guest 内部 `netdisk_service` x86 execve 通过 `weft-exec` guest helper 启动并按宿主回收子进程
  并由 runner 清理子进程。

soak 结果（30s，dynarec=0/1 均 PASS）：

```text
[INFO] real.soak: dynarec=0 duration=30s display=:97 home=/tmp/opencode/weft-real.tTzz7z/run-dyn0/home
[PASS] real.soak.dyn0: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[INFO] real.soak: dynarec=1 duration=30s display=:97 home=/tmp/opencode/weft-real.tTzz7z/run-dyn1/home
[PASS] real.soak.dyn1: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[PASS] real.browser_engine_soak
```

两种模式均观察到 `version=1.3.7.42`，30s 内无 `SIGSEGV`/`SIGABRT`/core 标记，无
`be-server` 进程/socket，脚本清理应用与 Xvfb，无遗留临时目录/进程。真实库已知边界：

- soak 使用临时空 HOME，未覆盖自动登录账号业务长时路径；
- 嵌入式 Weft 通过同目录 `weft-exec` 启动 x86 `netdisk_service` helper，由 runner/测试清理子进程；
- 不宣称覆盖未隔离 HOME 下所有真实业务分支。

## 5. 打包验证（独立执行，干净构建）

```bash
WEFT_BUILD_DIR=/tmp/opencode/weft-build-final-clean packaging/verify_package.sh
# 日志：/tmp/opencode/g8-packaging.log；PACKAGING_RC=0
```

结果：**PASS: weft packaging verification complete (13 checks)**。

- 两次 clean package 构建哈希完全一致；
- SDK/deb 仅含允许的 12 个 payload 文件（+ SDK manifest）；二进制与
  `weft-build-final-clean/libweft*.so`/`weft-exec` 逐字节一致；仅预期 ELF 共享对象与
  `weft-exec` 可执行文件；deb control 仅 control/postinst/postrm；
- 许可证/NBL 审计完整（`THIRD-PARTY-NOTICES.txt`、box64 MIT `LICENSE`、
  `packaging/Weft-NOTICE.txt`），无 NBL/box64 二进制输入；
- 精确符号/依赖：
  - `libweft.so` 恰好 16 个公开 `weft_*` 导出（逐项白名单）；
  - `libweft-engine.so` 为内部实现库，导出全部属于显式允许列表（当前 14 个
    `weft_engine_*` 接口 + 4 个允许 LOCAL glue `calloc`/`dlopen`/`dlsym`/`free`），
    不按固定接口数量拒绝合法演进；
  - `DT_NEEDED`/`ldd` 无 `libbox64.so`/`libbox64-shared.so`/`libnbl.so`/`libpython3.so`；
    共享库 RPATH/RUNPATH 仅 `$ORIGIN` 或不存在；`weft-exec` 必须使用仅含 `$ORIGIN` 的
    `DT_RPATH` 且拒绝 `DT_RUNPATH`；
- SDK 与 deb 洁净 staged smoke 均通过（guest `add(3,4)=7`，`$ORIGIN` 引擎加载与
  unload 成功）。

## 6. 消毒器矩阵（8.2 修正后最终结果）

构建/运行入口 `tests/sanitizer/run_sanitizers.sh`，日志：

- plain stress：`/tmp/opencode/g8c-final-plain.log`（RC=0）
- ASan+UBSan stress：`/tmp/opencode/g8c-final-asan.log`（RC=0）
- TSan stress：`/tmp/opencode/g8c-final-tsan.log`（RC=0）
- sanitizer smoke：`/tmp/opencode/g8-san-smoke-san.log`、`g8-san-smoke-plain.log`

| 矩阵 | 结果 | 说明 |
| --- | --- | --- |
| ASan+UBSan + TSan smoke | **2 passed / 0 skipped / 0 failed** | 最小并发/生命周期 smoke 在两种消毒器下 PASS |
| Plain smoke | **1 passed / 0 skipped / 0 failed** | 普通构建 smoke PASS |
| ASan+UBSan `--stress`（17 目标） | **17 passed / 0 skipped / 0 failed** | 无 heap-use-after-free/buffer-overflow/UBSan 报告 |
| TSan `--stress`（17 目标） | **13 passed / 4 skipped / 0 failed** | 4 个未插桩 box64 引擎/JIT/信号 SKIP 单列（3.3），不计 PASS；无 TSan race report |
| Plain `--stress`（17 目标） | **17 passed / 0 skipped / 0 failed** | 未插桩对照；`stress_signal_signal_fastpath` 完整 interposer 计数通过 |

矩阵说明：

- 当前压力矩阵为 **17 个目标**（含新增 `stress_loader_mock_lifecycle` 与
  `stress_bridge_alternate_concurrent`）。该夹具
  使用纯 Weft loader + `loader_mock_engine.c` 强 mock 引擎，在 ASan+UBSan/TSan/plain
  下均 PASS，覆盖：合法 load/dlopen/dlsym/call/dlclose/unload 循环与资源清理、最终
  `dlclose` 失败时保留 handle/解析可见性与显式+全局调用桩并重试成功、无关/非最终关闭
  保持有效桩、eager IFUNC `RTLD_DI_LINKMAP` 与 resolver-call 失败回滚、并发不同库的
  合法 open/resolve/call/close。
- 旧矩阵中围绕已删除卸载状态机与旧指针安全返回的描述已删除；
  `stress_loader_old_stub` 现在只验证 8 轮合法 reload/stub 与 5 轮 IFUNC rollback；
  `stress_loader_engine_unload` 只验证 12 个合法引擎 load/unload 循环；
  `stress_signal_signal_unload_race` 使用 signal mock engine 验证合法上下文内并发
  handler 在静默卸载前完成、20 轮 load/handler/unload（4000 次调用），不把卸载与信号
  重叠作为安全契约测试。
- TSan 4 个 SKIP 替代证据：ASan+UBSan/plain 对应目标全 PASS；纯 Weft/mock TSan 覆盖
  包括 `stress_loader_mock_lifecycle`、`stress_exit_fork_atexit_core`、
  `stress_callback_*`/`stress_bridge_registry_lifecycle`、`stress_signal_*`（mock
  engine）、`stress_runtime_threadpool_reload`（runtime mock）、`stress_abi_large_stack_args`、
  `stress_stack_engine_stack_bounds`。SKIP 始终单列，不计 PASS。
- sanitizer 构建下 `stress_signal_signal_fastpath` 关闭与运行时冲突的 malloc/format
  interposer；plain 构建保留并验证无锁/无分配/无 `dlopen`/无格式化。
- 测试 mock 布局：callback `tests/stress/callback/hostfunc_mock_engine.h` +
  `mock_callback_engine.c`，runtime `runtime_mock_engine.c` +
  `runtime_mock_harness.h`，signal `signal_mock_engine.c` + `signal_mock_harness.h`，
  loader `loader_mock_engine.c` + `stress_mock_lifecycle.c`，通用
  `tests/fixtures/mock_engine/mock_engine.c`。

## 7. x87 回退解释器性能观察（非门禁）

LA64 dynarec 对 x87 指令回退解释器以保持 80-bit 精度，正确性由
`abi.x87_precision_cw`、`abi.long_double`、`isa.x87_longdouble` 验证（干净构建
`abi` 41/41、`isa` 23 PASS +1 local-exec TLS SKIP）。临时 500k 迭代 guest
microbenchmark、5 次试验中位数日志 `/tmp/opencode/g8-x87-bench.log`：

| workload | `dynarec=0` median | `dynarec=1` median | 观察 |
| --- | --- | --- | --- |
| x87 `long double` loop | 697.1 ms | 726.4 ms | dynarec=1 约慢 4%；x87 走 fallback interpreter，无 JIT 加速 |
| SSE `double` loop | 66.6 ms | 2.01 ms | dynarec=1 约快 33x |
| x87 相对 SSE JIT | — | — | 该微基准中 x87 路径约比等价 SSE JIT 慢 360x |

该数值仅作性能取舍记录，不是计时门禁，也不影响 sanitizer/功能验收结论；后续优化
x87 热路径应作为独立性能任务并复用同一基准对比。

## 8. 新契约与红→绿证据索引

| 主题 | 覆盖/回归证据 | 最终结果 |
| --- | --- | --- |
| bridge 透明性与 ABI 等价 | `callbacks` 13/13、`abi` 41/41、`unit_bridge_callback`、`unit_bridge_callback_abi_consistency_43`、`stress_callback_bridge_contract` | 参数/返回值/浮点/结构体/inout/long double/重入/错误与直接宿主调用一致；ASan/TSan/plain PASS |
| `weft_unregister_hostfunc` 立即可见性 | `registry.unregister_resolution.{interp,dynarec}`、`registry.public_api`、`callbacks.unregister`、`stress_callback_bridge_contract` | 注销后新解析失败、不回退旧入口；旧指针误用按 UB 不测试安全返回 |
| 关闭失败保留 handle/可见性/调用桩 | `unit_loader_dlclose`（mock 故障）、`stress_loader_mock_lifecycle`（TSan/ASan/plain PASS）、`loader.dlclose_dependency`/`unload_stub_lifetime` | 最终关闭失败保留显式+全局桩并可重试；真正关闭成功释放桩并允许 reload；无关/非最终关闭不误清理 |
| 合法生命周期/静默卸载/资源释放 | `basic`、`threads` 32/32、`loader.wrapped_resource_cycle`/`realloc_fini_reentry`、`unit_runtime_context`/`unit_runtime_thread`、`stress_runtime_threadpool_reload` | 无 active pin/BUSY 卸载协议；静默后直接清理并释放资源；旧句柄/旧桩失效属 UB |
| 无永久安全失败与无魔数/生产测试开关 | `stress_loader_mock_lifecycle`/`stress_loader_old_stub` 只测合法 reload；`docs/api.md`/`architecture.md` 与源码检查；生产路径无 `WEFT_TEST_*` getenv 开关；私有协议 `weft_engine_protocol.h` v2 | 旧 UB 断言移除；私有请求类型化 header 校验；引擎允许列表非固定数量（当前 14 项） |
| 4 KiB/16 KiB `madvise` 一致校验 | `memory` 19/19、`unit_runtime_memory` 受控 `box64_pagesize=4096` 分支与非法页大小 fail-closed | 逐 guest 页两阶段校验，宿主/ELF/file 拒绝、私有页清零、共享页保留，弱路径删除 |
| fork/atfork 并发保护 | `fork` 14/14、`unit_runtime_fork`（预分配 atfork 无堆、并发注册、顺序/注销）、`stress_exit_fork_atexit_core` TSan/ASan/plain | atfork 快照无新堆分配；guest atfork 表锁/快照/卸载移除；旧表丢弃为文档化 child 边界 |
| 共享 75 项默认策略表与搜索隔离 | `loader.direct_engine_policy`、`loader.explicit_paths_*`/`env_not_searched`/`default_env_not_searched`、`unit_loader_policy` | `include/weft_default_policy_table.h` 单一来源；无公开强制分类配置；宿主环境变量不污染搜索/分类 |
| 信号宿主共存/条件恢复 | `signals` 15/15、`unit_signal_forward`、`stress_signal_*`（mock） | 宿主 handler 链/条件恢复/`SA_SIGINFO`/ucontext 正常；公开快路径无锁/无分配；不宣称内部全路径 async-signal-safe |
| 打包/符号/可复现性 | 第 5 节 `packaging.verify` 13 checks | 16 公开导出、内部显式允许列表、无禁用依赖、可复现 SDK/deb、staged smoke PASS |
| 真实库接入 | 第 4 节 `libbrowserengine` smoke/soak dynarec=0/1 | 无 crash/be-server/socket；RSS 稳定；回调触发一次 |

## 9. 已知限制与残余风险

- **非安全沙箱**：guest 与宿主共享进程地址空间；`mmap`/`mprotect`/`madvise`/`brk` 只
  防误伤宿主映射，不是恶意 guest 隔离边界，存在多线程 TOCTOU 窗口；不可信代码需进程/
  容器隔离。
- **生命周期契约边界**：调用方必须保证最终 `weft_unload`/最终 `dlclose`/注销前无并发
  guest 调用、回调或信号处理使用目标；与这些操作重叠、注销后使用旧指针/旧 bridge/旧桩
  属于调用方 UB（可能崩溃），不承诺安全失败/零值/等待。旧 `WEFT_ERR_BUSY` 仅保留为同
  handle/清理重入/嵌套深度等防御性拒绝，不是卸载协商协议。
- **异步信号安全边界**：公开 `weft_handle_signal` 预解析快路径与固定 TLS 诊断无锁/无
  分配/无 `dlopen`/无格式化；但 box64 内部信号分发 `thread_get_emu()` 锁、配置/清理
  生命周期标志与日志/加载 API 不宣称完全 async-signal-safe，严格 TSan/seqlock 未在
  box64 内部全路径证明。
- **持久 handle/`addAlternate`**：单例 `weft_ctx` 地址 reload 复用、不提供永久 ABA
  token；callback record/bridge 稳定保留到引擎清理、alternate 映射使用 COW 快照，注销后
  同签名重新注册复用稳定桥，旧 bridge 指针直接调用仍属调用方 UB，但不再访问已释放记录。
- **x87 非目标/性能**：不追求完整 x87 指令语义/异常标志/transcendental/legacy raw
  清理；LA64 dynarec 回退解释器性能取舍见第 7 节；`HAVE_LD80BITS` 数值转换会规范化
  NaN payload/signaling 位。
- **ABI/变参边界**：公开 host→guest 桩不支持 `A`（va_list）与静态 `V` 变参（显式
  `WEFT_ERR_UNSUPPORTED`）；`_Complex` 不支持；`RTLD_NEXT` 始终 `WEFT_ERR_UNSUPPORTED`；
  宿主 va_list 镜像仅 LoongArch64 8-byte 槽；含 `long double` 聚合体在 host stub/ffi/
  va_list 路径显式不支持；32 位线程栈仅 `BOX32=ON` 编译级/代码路径，无 32 位 guest
  运行时 fixture。
- **fork/atfork 限制**：非静默点 fork 无法取得全部跨模块/guest 原生状态一致快照
  （LIF-12 保留限制）；需在静默点 fork 或进程隔离。guest atfork 子进程直接丢弃继承旧表
  指针（不检查不释放）为 child 生命周期残留边界。
- **测试/SKIP 边界**：TSan 4 个未插桩引擎/JIT/信号夹具单列 SKIP（不计 PASS，替代
  证据见 3.3/6）；工具链 local-exec TLS 3 个 SKIP；clean CMake 构建无 legacy
  `libbox64.so` 导致 `legacy.exit_red` SKIP（不重建 box64）；`ERROR_LEN=512` 仍可能
  截断极长诊断；隐藏内部测试 hook 依赖未 strip `.symtab`。
- **真实库限制**：30s soak 使用临时空 HOME，未覆盖自动登录业务长时路径；`netdisk_service`
  x86 helper 现在通过同目录 `weft-exec` 启动并由测试清理子进程。

## 10. 清理与交接

- 最终验收后检查无遗留 `be-server`、`Xvfb`、`baidunetdisk`、`runner_browser_engine`、
  `bench_*`、`run_all.sh`、`stress_*` 等测试进程；无遗留 `weft-real.*`/
  `weft-compat.*`/`weft-run-all.*` 运行临时目录或 socket。
- 保留的证据目录：`/tmp/opencode/weft-build-final-clean`（干净构建与打包/性能输出）及
  `/tmp/opencode/g8*.log` 验收日志；`run_all --all` 的 legacy extra 在 clean build 中
  按设计 SKIP，未重建/覆盖旧基线。
- 本任务（7.3 文档更新）仅更新 `docs/testing.md` 与 `docs/acceptance.md`，未修改生产
  源码、测试、构建/打包脚本或其它 ownership 文档，未执行 git commit；验收期间的两处
  测试侧旧契约修正由第 2 组完成（见第 1 节验收过程说明）。主控后续按流程归档
  `weft-runtime-simplification` 并提交仓库/子模块改动。
