# Tasks

## 并行执行约定

- 每一组交给一个 subagent；组内任务按编号顺序执行，不再细分并行。
- 不同组在“依赖”满足后可并行；任务行末列出直接依赖。
- 文件所有权按组划分；同一共享文件只有一个组可修改。关键共享文件归属：
  - `third_party/box64/libweft/weft_engine.c` → 第 5 组
  - `src/api/loader_api.c`、`src/runtime/context.c`、`src/api/runtime_api.c` → 第 3 组
  - `src/api/signature_api.*`、`src/stub/ffi_stub.c`、`src/registry/*`、`src/api/callback_api.c` → 第 2 组
  - `src/loader/dl_api.*`、`src/runtime/error.c`、`src/runtime/fork.*` → 第 4 组
  - `third_party/box64/src/wrapped/wrappedlibc.c`、`signals.c`、`box64context.c` → 第 6 组（`library.c`/`tests/initial/suites/fork/**` 的 atfork 子任务在依赖完成后按 6.4 约定串行修改）
  - `docs/api.md`、`docs/architecture.md`、`docs/exit.md`、`docs/testing.md`、`docs/review-findings.md`、`docs/acceptance.md` → 第 7 组
  - `docs/packaging.md`、`packaging/verify_package.sh` → 第 1 组
- 需要修改组外文件时，先完成并提交该文件的归属组任务，再在依赖中登记，不直接并行改同一文件。

## 1. 私有协议、引擎加载与打包（第 1 组）

- [x] 1.1 建立共享私有协议头/版本化内部接口，更新 `engine_bridge` 使用类型化接口，删除重复结构体与无用魔数请求。（验收：单测/编译通过，源码中无重复私有结构体与无用 `WEFT_ENGINE_DI_*`）
  - 文件：`include/weft_engine.h`、新增私有协议头、`src/api/engine_bridge.c`、`src/api/engine_bridge.h`
  - 依赖：无
- [x] 1.2 引擎加载改为确定性的 `$ORIGIN`/RUNPATH 路径，删除 weak 符号回退和通用 `dlopen` 搜索；补宿主环境变量污染测试。（验收：root smoke 通过，宿主 `LD_LIBRARY_PATH` 不能劫持引擎）
  - 文件：`src/api/engine_bridge.c`、`cmake/WeftEngine.cmake`、`tests/spikes/run_root_build_smoke.sh`、新增/调整相关测试
  - 依赖：1.1
- [x] 1.3 调整内部引擎导出策略与打包验收：公开 `libweft.so` 保持 16 导出，内部引擎使用显式允许列表；同步 `weft.map`、打包脚本、selftest、root smoke 与 `docs/packaging.md`。（验收：packaging 验证与 selftest 通过）
  - 文件：`weft.map`、`packaging/verify_package.sh`、`tests/packaging/**`、`docs/packaging.md`
  - 依赖：1.1、5.2（内部引擎实现后的最终导出列表）

## 2. 调用桩与注册表/回调生命周期（第 2 组）

- [x] 2.1 重写调用桩实现：删除永久 trampoline 池、RWX 内存、LoongArch 手写入口、`#error` 和共享 closure 永久上限；改用普通 libffi closure 与可回收的签名/CIF 缓存。（验收：目标平台构建及相关 unit/abi 测试通过，源码中无永久槽池、架构专用汇编或阻断其它架构的 `#error`）
  - 文件：`src/api/signature_api.c`、`src/api/signature_api.h`、`src/stub/ffi_stub.c`、`src/stub/weft_stub.h`
  - 依赖：无
- [x] 2.2 更新调用桩测试：删除永久槽位/closure 上限与卸载后安全返回断言，覆盖普通 closure 创建/释放、bridge 透明性和跨路径 ABI 结果。（验收：相关 ctest 通过，不再测试旧 UB 行为）
  - 文件：`tests/unit/api/test_method_stub.c`、`tests/unit/stub/test_ffi_stub.c`、`tests/unit/bridge/test_callback_abi_consistency_43.c`
  - 依赖：2.1
- [x] 2.3 简化 `weft_unregister_hostfunc`、registry 与 callback 生命周期：注销立即移除解析可见性并回收记录，不保留永久 tombstone、在途分发 drain 或注销后安全失败契约；保留合法并发锁与锁外回调。（验收：registry、bridge、callbacks 相关测试通过，文档列表待第 7 组统一更新）
  - 文件：`src/registry/registry.c`、`src/registry/weft_registry.h`、`src/api/callback_api.c`、`src/api/callback_api.h`、`src/bridge/hostfunc.c`、`src/bridge/callback.c`
  - 依赖：5.1（box64 callback bridge 语义同步移除永久 tombstone 保证）
- [x] 2.4 更新 registry/callback/注册表测试并增加 bridge 透明性 E2E：验证注销后新解析失败、不同条目合法并发、bridge 调用与直接宿主调用一致；删除旧注销后仍安全调用/零返回断言。（验收：相关 unit、`callbacks` 与 `registry` 套件通过）
  - 文件：`tests/unit/registry/test_registry.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/bridge/test_callback_lifecycle.c`、`tests/unit/bridge/test_vaargs_policy.c`、`tests/initial/suites/callbacks/**`、`tests/initial/suites/registry/**`、`tests/stress/callback/**`、`tests/stress/bridge/**`
  - 依赖：2.3、5.1

## 3. 上下文/运行时/信号与 Loader 生命周期（第 3 组）

- [x] 3.1 简化上下文与运行时卸载：删除 active pin、活动计数、closing/BUSY 等待、preflight 与 worker/quiesce 依赖；保留单例引用计数、配置冲突/重载和简单失效检查，按调用方静默语义执行清理。（验收：context/runtime 相关单元测试按合法顺序通过）
  - 文件：`src/runtime/context.c`、`src/runtime/weft_runtime.h`、`src/api/runtime_api.c`
  - 依赖：无
- [x] 3.2 更新上下文与线程测试：删除 `WEFT_ERR_BUSY`/等待在途调用/旧指针安全失败断言及对 `WEFT_TEST_*` 环境变量钩子的依赖，保留/新增合法静默卸载、重载、线程池 generation 场景。（验收：`test_context.c`、`test_thread.c` 通过）
  - 文件：`tests/unit/runtime/test_context.c`、`tests/unit/runtime/test_thread.c`
  - 依赖：3.1、5.2（测试注入接口对齐）
- [x] 3.3 简化 loader `dlopen`/`dlclose` 生命周期：删除 preflight/cancel/rollback/range 快照等状态机，改为单一 loader 锁与引用计数；IFUNC 失败走普通清理；修复关闭失败提前失效调用桩的 bug；增加调用桩归属记录以在最终卸载成功时清理对应桩、失败保留 handle/解析可见性与既有桩。（验收：loader 单元与 mock/fault 夹具关闭失败用例通过，非最终/无关库/共享依赖桩保持有效）
  - 文件：`src/api/loader_api.c`、`src/api/loader_api.h`、`src/api/loader_api` 相关内部头（不含 `dl_api.*`）
  - 依赖：1.1、2.1
- [x] 3.4 更新 loader 测试与故障夹具：删除旧 CANCEL/ROLLBACK/BUSY/旧 stub 安全失败断言、旧 snapshot OOM/window `WEFT_TEST_*` 环境变量用例，新增关闭失败保留调用桩、共享依赖/无关库不误清理、合法重载资源释放用例。（验收：`tests/initial/suites/loader/**` 与 loader 单元测试通过）
  - 文件：`tests/initial/suites/loader/**`、`tests/unit/loader/**`（排除 `test_dl_api.c`、`test_policy.c`）、`tests/fixtures/mock_engine/**`
  - 依赖：3.3、5.2（移除生产 `WEFT_TEST_*` 钩子后对齐测试注入）
- [x] 3.5 移除信号转发路径 active pin 与跨线程卸载等待，保留有效上下文期间无锁/无分配转发与缓存；锁序检查改调试启用或补齐覆盖。（验收：`unit_signal_forward` 通过，锁序检查行为符合配置）
  - 文件：`src/signal/forward.c`、`src/signal/forward.h`、`src/api/runtime_api.c`（锁序部分）、`tests/unit/signal/test_forward.c`
  - 依赖：3.1
- [x] 3.6 更新线程/exit 套件与压力用例以匹配合法生命周期：保留 TLS 清理、线程退出、legacy exit 红证与多线程 exit 语义，删除跨线程卸载等待/旧桩安全失败断言及 `WEFT_TEST_*` 环境变量注入用例。（验收：相关 `threads`、`exit` 套件与 stress 用例通过）
  - 文件：`tests/initial/suites/threads/**`、`tests/initial/suites/exit/**`、`tests/stress/loader/**`、`tests/stress/runtime/**`、`tests/stress/signal/**`
  - 依赖：3.1、3.3、5.2（移除生产 `WEFT_TEST_*` 钩子后对齐测试注入）

## 4. 单例 dl_api、错误存储与 Fork（第 4 组）

- [x] 4.1 单例化 `dl_api` 路由并精简错误存储：使用静态默认/单例节点和少量线程局部错误槽，删除 32×512 字节按指针 LRU 与动态节点分配；保留线程局部有界与信号错误路径无锁/无分配。（验收：`test_dl_api.c` 与相关 signal 压力通过）
  - 文件：`src/loader/dl_api.c`、`src/loader/dl_api.h`、`src/runtime/error.c`、`tests/unit/loader/test_dl_api.c`
  - 依赖：无
- [x] 4.2 简化 fork/atfork：proxy 与用户回调快照均使用预分配/不可变存储，prepare/child 不再 `malloc/free`；删除与卸载等待耦合的逻辑，保留单次注册、child 锁复位、回调顺序和 torn child 安全处理。（验收：fork 单元/压力测试通过，新增不依赖堆分配的回归）
  - 文件：`src/runtime/fork.c`、`src/runtime/fork.h`
  - 依赖：3.1（上下文 fork 状态接口协调）
- [x] 4.3 更新 fork/dl_api 相关测试：覆盖预分配 atfork、合法 fork 生命周期、错误存储有界与小槽位行为。（验收：`test_fork.c`、`tests/initial/suites/fork/**` 与相关 stress 通过）
  - 文件：`tests/unit/runtime/test_fork.c`、`tests/initial/suites/fork/**`、`tests/stress/exit/**`
  - 依赖：4.2

## 5. Box64 引擎与卸载生命周期核心（第 5 组）

- [x] 5.1 移除 box64 callback bridge 的永久 tombstone/重激活安全语义，按透明语义释放或断开记录，只保留最小内部判空；`addAlternate` 映射残留记录为限制。（验收：box64 构建成功，callbacks/bridge 相关集成测试在依赖组更新后通过）
  - 文件：`third_party/box64/libweft/weft_engine.c`
  - 依赖：无
- [x] 5.2 删除 box64 卸载状态机与测试注入：unload/dlclose reservation、commit/rollback/cancel、retiring/quiesce、卸载快照/owner/token/range、CALL_FIXUP 追踪、`WEFT_TEST_*` 环境变量开关；按第 1 组协议替换内部魔数；保留引用计数、NODELETE、fini/TLS、cleanup 顺序、线程 TLS/generation。（验收：box64 构建成功，`grep` 无生产 `WEFT_TEST_*` getenv，box64 相关源码无遗留魔数请求）
  - 文件：`third_party/box64/libweft/weft_engine.c`、`src/wrapped/wrappedlibdl.c`、`src/librarian/library.c`、`src/librarian/librarian.c`、`src/libtools/threads.c`、`src/tools/cleanup.c` 及必要内部头文件
  - 依赖：1.1、5.1
- [x] 5.3 验证 box64 核心改造与 root 生命周期/回调/loader 集成：构建 box64、运行 loader/threads/exit/registry 套件与 root smoke，确认合法生命周期与旧指针 UB 契约一致。（验收：上述构建/接口/套件在依赖组更新后通过）
  - 文件：无新增源码文件（仅验证；如需修 bug 回归本组所有权文件）
  - 依赖：5.2、2.4、3.4、3.6

## 6. Box64 信号、内存与策略表（第 6 组）

- [x] 6.1 修复 4 KiB 宿主页 `madvise` 弱校验：改为与 16 KiB 路径等价的逐 guest 页两阶段校验，无法支持时显式 fail-closed；通过受控页大小/单元或故障夹具覆盖 4 KiB 分支。（验收：memory 套件与相关单元测试通过，4 KiB 分支不再直接绕过检查）
  - 文件：`third_party/box64/src/wrapped/wrappedlibc.c`（madvise/guest memory 相关部分）、`tests/unit/runtime/test_memory.c`、`tests/initial/suites/memory/**`
  - 依赖：无
- [x] 6.2 合并默认 wrapped 表与默认搜索路径重复来源：生成共享表或由核心注入同一策略快照，移除 `policy.c`/`box64context.c` 双份手工同步；同步策略单测移除过时公开 `forced_wrapped`/`forced_emulated` 断言（公开文档/规格由第 7 组与本 change specs 同步）。（验收：loader 策略测试与真实库 smoke 通过）
  - 文件：`src/loader/policy.c`、`third_party/box64/src/box64context.c`（策略表部分）、`tests/unit/loader/test_policy.c`
  - 依赖：无
- [x] 6.3 保留并核对信号宿主 handler 保存/条件恢复/链式转发/ucontext 行为，移除与 active pin/跨线程卸载等待耦合及不必要的测试注入；保留 x87 80-bit/long double 必要修复与 LA64 回退解释器，不增加未覆盖 x87 语义目标；继续记录 box64 内部信号分发/异步安全已知边界，不扩大为完全无锁承诺；同步 signals 测试。（验收：signals/memory/abi 相关套件与单元测试通过）
  - 文件：`third_party/box64/src/libtools/signals.c`、`third_party/box64/src/include/signals.h`、`third_party/box64/src/os/emit_signals_linux.c`、`third_party/box64/src/box64context.c`（信号部分）、`tests/initial/suites/signals/**`
  - 依赖：6.2（同组共享 `box64context.c` 串行）
- [x] 6.4 保护 box64 guest atfork 表的并发访问：为 `pthread_atfork`/`__register_atfork` 注册、库卸载移除和 fork 遍历增加锁/快照，不在持内部锁时调用 guest 回调，子进程复位锁；新增/调整并发 fork 与注册/卸载回归。（验收：fork 套件与压力用例通过，无越界/UAF/死锁）
  - 文件：`third_party/box64/src/wrapped/wrappedlibc.c`（atfork 部分）、`third_party/box64/src/wrapped/wrappedlibpthread.c`、`third_party/box64/src/emu/x64int3.c`、`third_party/box64/src/librarian/library.c`（仅 atfork 注销部分，待 5.2 完成后）、`tests/initial/suites/fork/**`（待 4.3 完成后）
  - 依赖：5.2、6.3、4.3

## 7. 文档整合（第 7 组）

- [x] 7.1 更新公开契约文档 `docs/api.md`、`docs/exit.md`：bridge 透明、Linux 生命周期、卸载/注销 UB、调用方顺序责任、无永久安全失败与无 BUSY/active pin；移除过时强制策略承诺，公开/内部细节分层。（验收：文档与 specs/测试一致，`git diff --check` 通过）
  - 文件：`docs/api.md`、`docs/exit.md`
  - 依赖：3.4、4.3、5.3、6.2、6.3、6.4
- [x] 7.2 更新 `docs/architecture.md` 与 `docs/review-findings.md`：记录删除机制、保留适配、box64 补丁边界、上游化候选、`addAlternate` 残留、x87 已知限制与信号内部异步安全边界；复核发现项状态与新契约一致。（验收：文档检查通过，无过时永久 safe-fail 结论）
  - 文件：`docs/architecture.md`、`docs/review-findings.md`
  - 依赖：1.3、5.3、6.2、6.3、6.4、7.1
- [x] 7.3 在集成验收后更新 `docs/testing.md`、`docs/acceptance.md`：新测试矩阵、合法生命周期/透明性覆盖、消毒器 SKIP 替代与 x87 回退解释器性能说明、验收证据。（验收：文档与最终日志/摘要一致）
  - 文件：`docs/testing.md`、`docs/acceptance.md`
  - 依赖：8.1、8.2

## 8. 集成验收与收尾（第 8 组）

- [x] 8.1 执行干净构建与全量验收：标准 CMake 构建、`ctest`、`tests/initial/run_all.sh --all`、真实 `libbrowserengine` `--smoke`/`--soak --duration 30` dynarec=0/1、packaging 验证。（验收：全部通过，SKIP 单列且无遗留进程/临时目录）
  - 文件：无（仅验收产物/日志）
  - 依赖：1.3、2.4、3.4、3.6、4.3、5.3、6.2、6.3、6.4
- [x] 8.2 更新并运行 ASan+UBSan/TSan/plain 压力矩阵：用 mock engine 或纯 Weft 用例覆盖引擎依赖 TSan 路径，记录合法并发/透明性/关闭失败回归与 x87 回退解释器性能影响。（验收：无 sanitizer FAIL/意外报告，摘要与文档一致）
  - 文件：`tests/sanitizer/**`、必要时经依赖完成后调整的 stress 测试
  - 依赖：1.3、2.4、3.4、3.6、4.3、5.3、6.2、6.3、6.4
- [x] 8.3 最终状态闭环：确认 `openspec validate --all --strict`、`git diff --check`、根/box64 工作树无临时或调试遗留，review-findings 与验收文档状态一致。（验收：校验命令全部通过）
  - 文件：无（最终检查）
  - 依赖：7.2、7.3、8.1、8.2

## Workflow follow-up

- 审查并勾选任务后，按项目流程归档 `weft-runtime-simplification` 并同步主 specs。
- 保留 `a34d35c` 历史与 box64 子模块提交链，归档前核对验收日志。
