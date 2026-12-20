# Guest 退出语义

本文档说明 Weft 内嵌 box64 引擎的 guest 退出策略、符号映射、清理顺序与边界。公开契约
与内部实现要点分层：第 1–2 节、第 4–5 节面向使用/验收，第 3 节与第 6 节记录设计不变量
与已知限制。上下文生命周期总原则见 `docs/api.md`，内部架构细节见
`docs/architecture.md` 7.2/7.7。

## 1. 目标与策略

默认情况下，guest 调用 `exit(code)` 遵循 Linux 进程退出语义：在调用线程执行 guest 的
`atexit`/`__cxa_atexit` 清理，然后由宿主 libc 终止进程。它**不能**调用 box64 的
`endBox64()` 做全局卸载、等待翻译 worker 或释放全局 context；否则其它仍在执行 guest
代码的宿主线程会访问已释放/已取消映射的内存，出现 SIGSEGV/SIGBUS/SIGABRT。

`weft_engine_config.exit_policy`（由公开 `weft_config.exit_policy` 传递）支持三种策略：

| 值 | 名称 | 行为 |
| --- | --- | --- |
| `0` | `WEFT_EXIT_LINUX`（默认） | `exit(code)` 在当前线程执行 guest per-ELF + context-wide cleanup 后调用宿主 `exit(code)`；不调用 `endBox64()`、不等待 worker、不释放全局 context。`_exit(code)`/`_Exit(code)` 直接终止进程，不执行 guest atexit/fini/TLS cleanup。 |
| `1` | `WEFT_EXIT_PARK` | 仅显式配置时启用。guest `exit(code)` 挂起调用线程（循环 `usleep`），不清理、不终止进程；便于调试/附着检查。 |
| `2` | `WEFT_EXIT_RETURN_ERROR` | 仅显式配置时启用。guest `exit(code)` 记录可读诊断后返回到调用者，guest 继续执行；不清理、不终止进程。 |

未通过 `weft_engine_init` 配置策略时（`policy == -1`），保留原始 box64 / `libbox64`
行为：`my_exit` 调用 `endBox64()` 后 `exit`，`my__exit` 保留 GdbJIT/SerializeAllMapping
路径；直接使用 `libbox64` 的既有行为不被改变。

## 2. 符号映射核对

`third_party/box64/src/wrapped/wrappedlibc_private.h` 中与退出相关的映射：

```c
GOM(_exit, vFEi)   /* -> my__exit(emu, code) */
GOM(exit,  vFEi)   /* -> my_exit(emu, code)  */
GOW(_Exit, vFi)    /* -> 宿主 libc 的 _Exit(code)，不经过 my_exit */
```

- `exit` 走 `my_exit`，根据当前策略分派。
- `_exit` 走 `my__exit`；在引擎策略生效（`policy >= 0`）时直接调用宿主 `_exit(code)`，
  跳过 GdbJIT 清理、SerializeAllMapping、`CallAllCleanup` 与 `endBox64`。
- `_Exit` 映射为宿主 `_Exit`（`GOW` native 符号），完全不经过 `my_exit`，因此天然跳过
  guest `atexit`/`__cxa_atexit`/fini 和 box64 全局 teardown；`exit._Exit` 以退出码 44
  结束且不写 atexit 标记。

## 3. 内部实现与清理不变量

本节记录退出策略与卸载相关的内部实现约束，面向应用的行为契约见第 1–2 节与
`docs/api.md`；历史问题记录见 `docs/review-findings.md`。

### 3.1 策略传递与隔离

- box64 `wrappedlibc.c` 提供内部访问器 `weft_box64_get_exit_policy()` /
  `weft_box64_set_exit_policy(int)`，初值 `-1`（legacy），使用原子读写。
- `libweft/weft_engine.c` 在 `weft_engine_init` 保存旧策略并写入配置值；初始化失败或
  `weft_engine_cleanup` 恢复旧策略，保持引擎配置隔离。引擎为单实例，策略是进程级状态，
  对应当前活动引擎。

### 3.2 `WEFT_EXIT_LINUX`

`my_exit(emu, code)` 在策略 `>= 0` 时：

1. 若 `emu->flags.quitonexit` 已设置，沿用 box64 的 `quitonexit` 返回路径（设置
   `emu->quit = 1`、`R_EAX = code`、`quitonexit = 2`）。
2. `WEFT_EXIT_LINUX` 下设置线程局部保护 `weft_exit_cleanup_in_progress`，记录
   `emu->quit = 1` 与 `box64_exit_code = code`。
3. 调用 `CallAllCleanup(emu)` 执行当前上下文注册的 guest `atexit`/`__cxa_atexit` 回调。
4. 调用宿主 `exit(code)`，由宿主 libc 刷新 stdio、执行宿主 atexit 并以 `exit_group`
   结束整个进程。

整条路径不调用 `endBox64()`/`startTimedExit()`，也不释放 `my_context`、ELF 映射或
dynarec 状态，因此其它正在运行 guest 代码的宿主线程不会与全局销毁竞争。

### 3.3 atexit 重入、并发与清理顺序

- **重入**：若 guest atexit 回调再次调用 `exit(inner_code)`，
  `weft_exit_cleanup_in_progress` 已为 1，`my_exit` 不再递归执行 `CallAllCleanup`，直接
  调用宿主 `exit(inner_code)`，符合 libc 在退出处理中再次 `exit` 的语义；不会崩溃或死
  循环。`exit.reentrant` 验证标记 `H` 只写一次，最终退出码为内层 `7`。
- **清理表同步与全局 gate**：
  - per-ELF `elfheader_t->cleanups`、context-wide `my_context->cleanups`、quick cleanup
    与每线程 cleanup 表统一由 `cleanup_mutex` 保护；每次只在锁内弹出/增删单个表项，
    锁外执行 guest 回调，避免回调内重入注册或 `lockMmapMutex`/`mutex_prot` 路径产生锁序
    反转；列表清空后在锁内释放。
  - `CallAllCleanup` 使用进程级 single-owner gate：首个线程独占执行 per-ELF（按 ELF
    逆序）与 context-wide 清理，回调全部结束后才释放 gate；并发进入的其它线程等待在途
    cleanup 完整结束后返回，不会提前调用宿主 `exit()` 截断慢回调
    （`exit.multithread_cleanup_race` 要求完整标记 `SE`）。同一线程在 cleanup 回调内重入
    `CallAllCleanup`/`__cxa_finalize(NULL)` 通过线程局部 owner 标记直接返回，不自等死锁
    也不重复弹出。
  - 普通 cleanup 回调经 `weft_run_guest_cleanup_cb`、quick cleanup 回调经
    `weft_run_guest_quick_cleanup_cb`，在调用前释放、调用后恢复本线程递归 lib-loader 锁；
    `cleanup_mutex` 始终在回调外。`CallQuickCleanup` 按两参数 quick-exit 回调签名
    （`arg=2`、`status`）经 `RunFunctionWithEmu` 调用。
  - `__cxa_finalize(NULL)` 并发/与注册竞争保证每个已登记回调恰好执行一次（未赶上的晚
    注册项由后续 `finalize`/cleanup 补齐）。
  - 线程 cleanup 列表的 pending/discard/budget 查询通过受 `cleanup_mutex` 保护的 helper
    （`CallThreadCleanupHasPending`/`CallThreadCleanupHasPendingForElf`/
    `CallThreadCleanupDiscard`/`CallThreadCleanupDiscardForElf`/
    `CallThreadCleanupForElfBudget`）；列表变化后通知线程注册表 condvar；移除最后一项时
    释放空表并清零 `clean_cap`。
  - fork child atfork handler 复位 `cleanup_mutex`、gate mutex/cond/busy 与当前线程 owner
    标记，避免子进程继承已占用 gate/锁导致 `__cxa_finalize` 挂起。
- **cleanup 回调与重入 loader API**：cleanup/fini/TLS 回调执行前不持有 engine `op_lock`
  或递归 lib-loader 锁；回调内合法的 `weft_dlerror`、`weft_load`（清理线程内被拒绝并
  写错误）或其它 handle 的 loader 操作不会因自锁死锁。
- **宿主并发调用**：`exit.host_concurrent` 中宿主线程持续经 engine 调用 guest 代码，
  同时另一线程触发 guest `exit(42)`；进程以 42 正常退出，无 SIGSEGV/SIGABRT/超时。

### 3.4 `_exit` / `_Exit`

策略生效时（`WEFT_EXIT_LINUX`/`WEFT_EXIT_PARK`/`WEFT_EXIT_RETURN_ERROR` 均如此），
`my__exit` 直接调用宿主 `_exit(code)`，不执行 guest cleanup，不调用 `endBox64()`。
`_Exit` 由宿主 native 映射直接终止进程。`_exit`/`_Exit` **不受 PARK/RETURN_ERROR 影响**：
即使配置为挂起或返回错误，调用它们仍立即终止整个进程并跳过 guest
atexit/`__cxa_atexit`/fini/TLS cleanup。两者在 `exit._exit`（43）与 `exit._Exit`（44）
及 `exit._exit_park`/`exit._Exit_park`/`exit._exit_return_error`/
`exit._Exit_return_error` 用例中验证：不产生 atexit 标记，退出码正确。

### 3.5 `WEFT_EXIT_PARK`

`my_exit` 检测到 `WEFT_EXIT_PARK` 后进入无限 `usleep(1000000)` 循环，挂起调用线程；
不执行 `CallAllCleanup`，不调用 `exit`/`_exit`，不改变全局 context。测试父进程确认 child
在 2 秒内进入 PARK、300ms 后仍存活，再以 SIGKILL 回收。

### 3.6 `WEFT_EXIT_RETURN_ERROR`

`my_exit` 通过弱符号 `weft_internal_note_exit_error(code)` 通知引擎后直接 `return` 到
guest 调用点。引擎实现位于 `libweft/weft_engine.c`：

- 通过 `weft_set_error("guest exit(%d) suppressed by WEFT_EXIT_RETURN_ERROR", code)`
  设置 TLS 错误信息；
- 通过 `printf_log(LOG_NONE, ...)` 写入引擎日志（含 `exit_policy` 配置的 `log_path` 时
  写入该文件）。

该策略不设置 `emu->quit`，不清理、不终止；guest 从 `exit` 返回后可继续执行后续代码。
`exit.return_error` 用例通过 volatile 函数指针调用 `exit(42)`，断言 guest 继续写标记
`R`、退出码 0，且日志包含诊断。

### 3.7 最终卸载、TLS 析构与 DSO 生命周期

`weft_unload` 与最终 `weft_dlclose` 在调用方保证静默的前提下按 Linux 生命周期模型执行；
**不存在 active pin、在途调用等待或 `WEFT_ERR_BUSY` 卸载协商**；与调用/回调/信号重叠
属于调用方 UB。内部清理顺序与不变量：

1. **最终卸载目标判定**：`wrappedlibdl.c::weft_dlclose_final_targets` 使用动态数组按
   box64 引用计数递归模拟 `DT_NEEDED` 依赖，返回本次真正最终卸载的 ELF 集与 wrapped
   library 集（0 成功/-1 invalid handle/-2 ENOMEM，无固定 64/128 上限）；失败 fail-closed，
   不调用 `my_dlclose`，保留 handle/DSO 状态并映射明确错误。非最终关闭、
   `RTLD_NODELETE`、`STB_GNU_UNIQUE`（GNU_UNIQUE DSO 视为非最终卸载，最终 engine cleanup
   才恰好执行一次析构）以及仍被其它 handle/依赖引用的库不提前执行清理/移除。
2. **当前线程目标 ELF TLS 析构**：`weft_engine_dlclose` 在 `my_dlclose` 前对最终卸载 ELF
   集执行当前线程 `CallThreadCleanupForElf`，保证 guest DSO 内由
   `__cxa_thread_atexit_impl` 注册的 TLS 析构在 DSO 解除映射前执行；其它存活线程的 TLS
   析构仍只在各自 owner 线程退出/清理时执行，不代跑。
3. **unloading 隔离与 DSO fini**：最终卸载批在释放 lib-loader 锁执行 fini/TLS 回调前标记
   `unloading`，期间同路径 `dlopen`/`AddNeededLib` fail-closed、符号查找跳过 unloading
   ELF，无关 handle/路径仍可用；`weft_engine_call` 与符号解析拒绝进入正在卸载的目标
   ELF/wrapped bridge；失败清理标记后可重新加载。wrapped libc 正常执行
   `freeMy()+WrappedLib_FinishFini` 释放 wrapper/bridge 资源；wrapped libdl 不再在普通
   依赖卸载时关闭其它存活 handle，仅 engine/context teardown 的 `closeAllDLOpened` 关闭
   全部 handles。
4. **延迟 TLS 清理与 unmap**：`library.c` 将 deferred ELF 批处理拆分为链内
   `weft_run_deferred_elf_cleanup(emu, 0)`（仅执行 pending TLS 析构、不 unmap，保持当前/
   依赖/wrapped bridge 映射存活）与顶层 `weft_flush_deferred_elfs`（全部 fini 后以单次
   4096 项/最多 64 轮资源保护预算执行剩余析构，再统一 `FreeElfHeader` unmap；超限诊断并
   丢弃残余目标项，不遗留指向已 unmap 的 cleanup）。fini/destructor 中注册的新 TLS
   析构在 DSO 仍 mapped 时执行且恰好一次；无 emu 时尝试 `thread_get_emu_no_create`/
   `thread_get_emu`，仍无则输出错误级诊断而非静默跳过。
5. **回调/atfork 清理**：`weft_atfork_detach_elf` 在同一表锁下从 context ELF 列表与 guest
   atfork 表移除目标 ELF；`Free1Library` 在回调前保存稳定 `lib`+`dlopen_idx` 并清空调用
   方槽位，`RemoveDlopen` 按稳定 idx 清理，避免 fini 回调重入 `dlopen` 触发 `dllibs`
   realloc 后解引用旧槽位。
6. **公开卸载整体顺序**：`weft_unload` 状态标记 `UNLOADING`（新公开入口拒绝）→
   `weft_loader_ctx_destroy` 关闭仍有引用的 handles/执行 fini/TLS（期间 callback resolver/
   dispatcher 仍有效）→ callback 状态/桥记录释放（旧桥指针失效 UB）→ signature 桩/
   closure/签名记录释放（旧桩失效 UB）→ fork 状态与 dl_api/error 状态清理 →
   `weft_engine_cleanup` 当前线程 `CallThreadCleanup` → `CallAllCleanup` → 再次 drain
   当前线程 TLS → `closeAllDLOpened` → `weft_thread_context_end` → `thread_set_emu(NULL)`
   → 释放引擎/日志/配置字符串。最后清理 `g_core`/句柄状态并允许新 `weft_load`。
   - **事务边界与失败保留**：单个库最终关闭正式开始前仅限制目标的新解析/加载入口
     （closing），既有调用桩保持有效；只有 engine `dlclose` 返回成功后才释放该 handle
     的调用桩并迁移/保留/清理全局桩跟踪记录，失败则恢复可见性并保留有效桩、handle 与
     解析能力（修复“关闭失败提前失效调用桩”缺陷）。不同 handle 的关闭由 loader 锁与引用
     计数串行，合法并发下不误伤其它库。
   - **调用方顺序责任**：最终 `dlclose`/`weft_unload` 与另一线程的 guest 调用/回调/信号
     处理重叠属于调用方 UB；内部仅保留简单 liveness/`UNLOADING` 拒绝新公开入口与 legal
     concurrency 所需锁，不提供等待、回滚上层的卸载协商或兜底安全返回。

## 4. 测试与命令

测试目录：`tests/initial/suites/exit/`

- `guest_exit.c`：x86_64 guest 夹具（`spin_work`、`call_exit`、atexit/`__cxa_atexit`/
  `_exit`/`_Exit`/reentrant/`exit_then_mark`，以及 DSO 内 TLS 析构、fini/destructor 中
  注册 TLS 析构、双线程退出竞争、并发混合注册与 `__cxa_finalize(NULL)` 竞争 fixture）。
- `runner_exit.c`：宿主 runner，逐 case `fork()` 隔离并由父进程 `waitpid` + 超时检查
  退出码、信号、标记文件与日志。
- `run.sh`：编译 guest/宿主，链接
  `-L$WEFT_BUILD_DIR -Wl,-rpath,$WEFT_BUILD_DIR -Wl,--no-as-needed -lweft -lweft-engine`，
  支持 `--compile`、`--no-fork`、`WEFT_BUILD_DIR`、`WEFT_COMPILE_ONLY`。

覆盖用例：

| 用例 | 断言 |
| --- | --- |
| `exit.default_linux` | guest `exit(42)` → 进程退出码 42 |
| `exit.multithread` | 4 个宿主 worker 并发调用 guest `spin_work`，另一线程 guest `exit(42)` → 退出码 42，无信号/超时/崩溃日志 |
| `exit.atexit` | guest `atexit` 回调执行一次（标记 `X`），退出码 42 |
| `exit.cxa_atexit` | guest `__cxa_atexit` 回调执行一次（标记 `C`），退出码 42 |
| `exit._exit` | `_exit(43)` → 退出码 43，无 atexit 标记 |
| `exit._Exit` | `_Exit(44)` → 退出码 44，无 atexit 标记，映射不经过 `my_exit` |
| `exit.reentrant` | atexit 回调内再次 `exit(7)` → 标记 `H` 一次，退出码 7 |
| `exit.host_concurrent` | 宿主线程并发调用 guest 代码 + guest `exit(42)` → 退出码 42，无崩溃 |
| `exit.park` | `WEFT_EXIT_PARK` 下 `exit(42)` 挂起而非退出，父进程 SIGKILL 回收 |
| `exit.return_error` | `WEFT_EXIT_RETURN_ERROR` 下 `exit(42)` 返回，guest 继续写标记 `R`，日志含诊断，退出码 0 |
| `exit.tls_dtor_before_dso_close` | guest DSO 内 `__cxa_thread_atexit_impl` 注册的 TLS 析构在 `weft_unload` 关闭/解除映射该 DSO 前执行并写标记 `T` |
| `exit.tls_dtor_registered_in_fini` | DSO 的 fini/destructor 中通过 `__cxa_thread_atexit_impl` 新注册 TLS 析构；延迟 unmap 批处理在 fini 完成后、`FreeElfHeader` 前执行且恰好一次 |
| `exit.multithread_cleanup_race` | 慢 atexit 回调执行期间另一线程 `exit(42)` 必须等待清理完成；标记完整 `SE`，退出码 42 |
| `exit.multithread_atexit_register` | 8 线程并发混合注册 128 项 per-ELF/全局 cleanup，`exit(42)` 后每项恰好执行一次 |
| `exit.cxa_finalize_multithread` | 32 项 per-ELF/全局 cleanup 被 8 线程并发 `__cxa_finalize(NULL)`，每项恰好执行一次 |
| `exit.cxa_finalize_while_register` | 128 项并发注册与 `__cxa_finalize(NULL)` 竞争，join 后再次 finalize，每项恰好一次 |
| `exit._exit_park` / `exit._Exit_park` | PARK 下 `_exit(43)`/`_Exit(44)` 仍立即终止且不写 atexit 标记 |
| `exit._exit_return_error` / `exit._Exit_return_error` | RETURN_ERROR 下 `_exit(45)`/`_Exit(46)` 仍立即终止且不写 atexit 标记 |
| `exit.return_error_no_cleanup` | RETURN_ERROR 下 `exit` 返回并写 `R`，已注册 atexit 回调不执行 |

相关补充测试：

- `tests/stress/exit/stress_cleanup.c`、`tests/stress/exit/stress_fork_atexit_core.c`
  覆盖清理并发、fork/atexit 核心路径；
- `tests/unit/runtime/test_fork.c`、`tests/initial/suites/fork/` 覆盖 atfork 快照、
  单次注册、并发注册/卸载/fork 与子进程锁复位；
- `tests/initial/suites/loader/` 的 `loader.atfork_release`/`loader.atfork_nodelete`/
  `loader.atfork_refs`/`loader.wrapped_resource_cycle`/`loader.realloc_fini_reentry` 覆盖
  DSO 卸载/重载、TLS、wrapped 资源与 fini 重入。

标准验证命令（在仓库根目录执行）：

```bash
# 只编译夹具
tests/initial/suites/exit/run.sh --compile

# 完整运行（exit 0 且全部 [PASS]）
tests/initial/suites/exit/run.sh

# 确认任务 2.5 红证仍保留
test -f docs/spikes/exit-legacy-repro.md
```

预期输出末尾为 `exit summary: 0 failure(s)` 且退出码 0（最终全量验收见
`docs/testing.md` 与 `docs/acceptance.md`）。

## 5. 与 legacy 基线红证的关系

任务 2.5 的红证记录保留在 `docs/spikes/exit-legacy-repro.md`，对应未修改 `my_exit` 的
`build/box64/libbox64.so` 与 `tests/initial/suites/exit_legacy/repro.sh`。旧实现中
`my_exit` 在终止前调用 `endBox64()` 做全局清理/释放，多线程 worker 会在已释放或已取消
映射的 guest/dynarec 状态上触发 SIGSEGV/SIGBUS（有时被 box64 信号处理器静默转换为退出码
42 并打印 `Sigfault/Segbus while quitting, exiting silently`）。

任务 2.6 只重建了 `weft-engine` 目标，没有覆盖用于红证的 legacy `libbox64.so`；新 exit
suite 使用修复后的 `libweft-engine.so` 验证绿态。legacy `libbox64.so` 在未设置引擎策略时
仍走 `policy == -1` 的原始 `my_exit`/`my__exit` 分支。

## 6. 已知限制与边界

- **进程级终止与隔离**：`exit`/`_exit`/`_Exit` 终止整个宿主进程（包含所有宿主线程），
  不会只结束单个 guest 调用；宿主需要隔离 guest 生命周期时应在子进程（fork/zygote 或
  外部进程/容器）中运行，而不是依赖单进程内退出策略。共享地址空间本身不是安全沙箱
  （见 `docs/architecture.md` 7.6 与 `docs/api.md` 6）。
- **清理线程**：guest `atexit`/`__cxa_atexit` 回调在调用 `exit` 的线程上执行，不保证是
  进程主线程；`my_exit` 对同一线程回调内再次 `exit` 直接终止，不重跑清理。
- **`__cxa_atexit`/`atexit` 归属与清理顺序**：`my___cxa_atexit` 使用第三个参数
  `dso_handle` 经 `FindElfAddress` 定位所属 ELF 后传给 `AddCleanup1Arg`；`my_atexit`
  使用回调地址经 `FindElfAddress` 定位 ELF，找到则归入该 ELF 的 `h->cleanups`，找不到
  走 context-wide 列表；`AddCleanup1Arg` 仅在 `h == NULL` 时取
  `my_context->elfs ? my_context->elfs[0] : NULL`（Weft `no_main_elf` 下 `elfs[0]` 为
  NULL，落入 context-wide）。`CallAllCleanup` 先按 ELF 逆序执行 per-ELF 列表，再 drain
  context-wide 列表；`dlclose` 的 `RunElfFini` 通过 `CallCleanup` 执行该 ELF 的 atexit 项。
  per-ELF、context-wide、quick 与每线程列表统一由 `cleanup_mutex` 保护，逐项锁内弹出、
  回调锁外执行。
- **TLS 析构、owner 线程与卸载顺序责任**：guest TLS 析构只在其 owner 线程执行；线程
  退出时 `emuthread_destroy` 在自己的 emu 上 `CallThreadCleanup` 后释放栈/emu 并摘除
  节点。最终 `dlclose`/`weft_unload` 只执行当前线程目标 ELF 的 TLS 析构，其它线程 TLS
  析构由各自 owner 线程处理；这些操作必须在调用方保证无并发 guest 调用、回调或信号处理
  时执行，重叠属于 UB。历史上用于跨线程等待的 active pin/BUSY 协调已按简化契约移除，
  不保留 `WEFT_ERR_BUSY` 卸载协议或永久安全失败承诺。
- **最终卸载与关闭失败保留**：最终卸载目标集合（ELF + wrapped library）计算失败时
  fail-closed，不调用 `my_dlclose`；真正的关闭失败保留 handle/DSO/解析可见性与既有效
  调用桩，只有关闭成功后才释放对应桩与 bridge 状态。旧桩关闭成功后失效，再次使用属于
  调用方 UB（可能崩溃），测试不将该误用作为安全返回或零值契约。
- **TLS 析构 DSO 边界**：析构函数指针位于 guest DSO 时不得在 DSO 卸载后跳转；延迟
  unmap 批处理保护 fini/TLS 回调期间映射存活，并在异常/恶意自注册达到资源保护上限时
  诊断并丢弃残余目标项，而非无限循环。deferred flush 无 emu 时输出诊断而非静默跳过。
- **GNU_UNIQUE**：加载时识别 `STB_GNU_UNIQUE`（`h->gnuunique=1`），GNU_UNIQUE DSO 视为
  非最终卸载，公共 `dlclose` 不提前执行/移除 TLS 析构，最终 engine cleanup 才恰好执行
  一次。
- **fork/atfork 与子进程**：root Weft fork proxy 使用不可变引用计数快照，atfork 阶段不
  依赖新堆分配；guest `atfork` 表受表锁保护、快照遍历/卸载移除不持内部锁调用 guest
  回调，子进程复位锁并安装独立可变副本（继承的旧表指针可能撕裂/悬空，直接丢弃不检查
  不释放，属于 child 生命周期残留边界）。非静默点 fork 仍无法取得全部外部库/原生代码
  一致快照，调用方应在 Weft API/guest 调用静默点 fork。详见 `docs/architecture.md` 7.5。
- **直接系统调用/自定义 libc**：绕过 libc 符号 `exit`/`_exit`/`_Exit`（例如 guest 直接
  执行 `exit_group` 系统调用）不会经过策略分派或 RETURN_ERROR 诊断。
- **PARK 占用**：`WEFT_EXIT_PARK` 会永久挂起调用线程（循环 `usleep`），调用者需自行
  终止进程或线程；它不执行任何 guest 清理。
- **RETURN_ERROR 是调试策略**：`exit` 返回后 guest 继续在假设“进程已终止”的路径上执行，
  可能引发后续未定义行为；仅用于诊断/测试，不应用于生产。
- **legacy 行为**：未通过 Weft 引擎配置策略时（`policy == -1`）`my_exit` 仍调用
  `endBox64()`，`libbox64` 既有多线程退出竞争行为保持原样；本修复不会自动改变直接使用
  `libbox64` 的程序。
- **非 glibc 语义与卡死线程**：非 glibc 的 pthread key 删除/线程局部值语义或极端并发
  卡死 guest 线程不能强行中断，详见 `docs/architecture.md` 7.3。
- **异步信号安全边界**：退出/卸载/cleanup 相关 API 不是异步信号安全的；信号路径约束
  见 `docs/api.md` 3.6 与 `docs/architecture.md` 7.4。
