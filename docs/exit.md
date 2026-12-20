# Guest 退出语义（设计 D5）

本文档说明 Weft 内嵌 box64 引擎的 guest 退出策略、符号映射、实现细节、
回归测试与已知限制。对应 `openspec/changes/weft-generic-nbl/design.md` 的 D5
与任务 2.6。

## 1. 目标与策略

默认情况下，guest 调用 `exit(code)` 必须遵循 Linux 进程退出语义：在调用线程
执行 guest 的 `atexit`/`__cxa_atexit` 回调，然后由宿主 libc 终止进程。它
**不能**调用 box64 的 `endBox64()` 做全局卸载、等待翻译 worker 或释放全局
context；否则其它仍在执行 guest 代码的宿主线程会访问已释放/已取消映射的内存，
出现 SIGSEGV/SIGBUS/SIGABRT（见第 5 节基线红证）。

`weft_engine_config.exit_policy` 支持三种策略：

| 值 | 名称 | 行为 |
| --- | --- | --- |
| `0` | `WEFT_EXIT_LINUX`（默认） | `exit(code)` 在当前线程执行 `CallAllCleanup(emu)` 后调用宿主 `exit(code)`；不调用 `endBox64()`、不等待 worker、不释放全局 context。`_exit(code)`/`_Exit(code)` 直接终止进程，不执行 guest atexit/fini。 |
| `1` | `WEFT_EXIT_PARK` | 仅显式配置时启用。guest `exit(code)` 挂起调用线程（循环 `usleep`），不清理、不终止进程；便于调试/附着检查。 |
| `2` | `WEFT_EXIT_RETURN_ERROR` | 仅显式配置时启用。guest `exit(code)` 记录可读诊断后返回到调用者，guest 继续执行；不清理、不终止进程。 |

当还没有通过 `weft_engine_init` 配置引擎时，box64 的策略哨兵值为 `-1`，
保留原始 box64 / `libbox64` 行为（`my_exit` 调用 `endBox64()` 后 `exit`，
`my__exit` 保留 GdbJIT/SerializeAllMapping 路径）。因此直接使用 `libbox64`
的既有行为不被改变。

## 2. 符号映射核对

`third_party/box64/src/wrapped/wrappedlibc_private.h` 中与退出相关的映射：

```c
GOM(_exit, vFEi)   /* -> my__exit(emu, code) */
GOM(exit,  vFEi)   /* -> my_exit(emu, code)  */
GOW(_Exit, vFi)    /* -> 宿主 libc 的 _Exit(code)，不经过 my_exit */
```

- `exit` 走 `my_exit`，根据当前策略分派。
- `_exit` 走 `my__exit`；在引擎策略生效（`policy >= 0`）时直接调用宿主
  `_exit(code)`，跳过 `GdbJITCleanupFiles`、`SerializeAllMapping`、
  `CallAllCleanup` 与 `endBox64`。
- `_Exit` 映射为宿主 `_Exit`（`GOW` native 符号），完全不经过 `my_exit`，
  因此天然跳过 guest `atexit`/`__cxa_atexit`/fini 和 box64 全局 teardown；
  实测 `exit._Exit` 用例以退出码 44 结束且不写 atexit 标记。

## 3. 实现细节

### 3.1 策略传递与隔离

- `third_party/box64/src/wrapped/wrappedlibc.c` 提供内部访问器
  `weft_box64_get_exit_policy()` / `weft_box64_set_exit_policy(int)`，初值为
  `-1`（legacy），使用原子读写。
- `third_party/box64/libweft/weft_engine.c` 在 `weft_engine_init` 中保存旧策略，
  并把 `weft_engine_config.exit_policy` 写入 box64；在初始化失败路径与
  `weft_engine_cleanup` 中恢复旧策略，保持引擎配置隔离。
- 引擎为单实例（`g_engine_mutex`/`g_active_engine`），策略是进程级状态，
  与当前活动引擎对应。

### 3.2 `WEFT_EXIT_LINUX`

`my_exit(emu, code)` 在策略 `>= 0` 时：

1. 若 `emu->flags.quitonexit` 已设置，沿用 box64 的 `quitonexit` 返回路径
   （设置 `emu->quit = 1`、`R_EAX = code`、`quitonexit = 2`）。
2. `WEFT_EXIT_LINUX` 下设置线程局部保护
   `weft_exit_cleanup_in_progress`，记录 `emu->quit = 1` 与
   `box64_exit_code = code`。
3. 调用 `CallAllCleanup(emu)` 执行当前上下文注册的 guest
   `atexit`/`__cxa_atexit` 回调。
4. 调用宿主 `exit(code)`，由宿主 libc 刷新 stdio、执行宿主 atexit 并以
   `exit_group` 结束整个进程。

整个路径不调用 `endBox64()`/`startTimedExit()`，也不释放 `my_context`、
ELF 映射或 dynarec 状态，因此其它正在运行 guest 代码的宿主线程不会与全局
销毁竞争。

### 3.3 atexit 重入与并发安全

- **重入**：若 guest atexit 回调再次调用 `exit(inner_code)`，
  `weft_exit_cleanup_in_progress` 已为 1，`my_exit` 不再递归执行
  `CallAllCleanup`，直接调用宿主 `exit(inner_code)`，符合 libc 在退出处理中
  再次 `exit` 的语义；不会崩溃或死循环。`exit.reentrant` 验证回调标记 `H`
  只写一次，最终退出码为内层 `7`。
- **清理表并发与全局 gate（6.9）**：
  - per-ELF `elfheader_t->cleanups`、context-wide `my_context->cleanups`、
    quick cleanup 与每线程 cleanup 表统一由 `cleanup_mutex` 保护；每次只在
    锁内弹出/增删单个表项，释放锁后执行 guest 回调，避免回调内重入注册或
    `lockMmapMutex`/`mutex_prot` 相关路径产生锁序反转；列表清空后在锁内释放。
  - `CallAllCleanup` 使用进程级单 owner gate：首个线程独占执行 per-ELF（按
    ELF 逆序）与 context-wide 清理，回调全部结束后才释放 gate；并发进入的
    其它线程在条件变量上**等待在途 cleanup 完整结束**后返回，不再提前返回
    导致 `my_exit` 立刻调用宿主 `exit()` 截断慢回调（`exit.multithread_cleanup_race`
    因此得到完整标记 `SE`）。同一线程在 cleanup 回调内重入
    `CallAllCleanup`/`__cxa_finalize(NULL)` 通过线程局部 owner 标记直接返回，
    不会自等死锁或重复弹出已处理表项。
  - 所有 cleanup 列表字段（`cleanups`/`clean_sz`/`clean_cap`）访问均在
    `cleanup_mutex` 内；`CallAllCleanup` 读取 `h->clean_sz` 与弹出表项均在
    锁内，`CallCleanup` 在列表清空时释放其存储；回调统一经
    `weft_run_guest_cleanup_cb`（quick cleanup 回调经
    `weft_run_guest_quick_cleanup_cb`）在调用前释放、调用后恢复本线程递归
    lib-loader 锁（`weft_libloader_release_for_callback`/
    `reacquire_after_callback`），`cleanup_mutex` 始终在回调外；线程 cleanup
    列表的 pending/discard 查询通过受 `cleanup_mutex` 保护的 helper
    （`CallThreadCleanupHasPending`/`CallThreadCleanupHasPendingForElf`/
    `CallThreadCleanupDiscard`/`CallThreadCleanupDiscardForElf`/
    `CallThreadCleanupForElfBudget`）；线程 cleanup 列表每次增删/清空在释放
    `cleanup_mutex` 后通知线程注册表 condvar
    （`weft_thread_notify_cleanup_change`），使等待者及时醒来；
    `CallThreadCleanupForElf` 移除最后一项时释放空表并清零 `clean_cap`。
    `__cxa_finalize(NULL)` 并发/与注册竞争仍保证每个已登记回调恰好执行一次
    （未赶上的晚注册项由后续 `finalize`/cleanup 补齐）。`CallQuickCleanup`
    修复为按 quick-exit 两参数回调签名经 `RunFunctionWithEmu(emu, 0, f, 2,
    NULL, status)` 调用，正确传入 `status`，回调前同样释放 lib-loader 锁。
  - fork child atfork handler 复位 `cleanup_mutex`、gate mutex/cond、busy 与
    当前线程 owner 标记，避免子进程继承已占用的 gate/锁造成 `__cxa_finalize`
    挂起。
- **宿主并发调用**：`exit.host_concurrent` 中宿主创建的线程持续经 engine
  调用 guest 代码，同时另一线程触发 guest `exit(42)`；进程以 42 正常退出，
  无 SIGSEGV/SIGABRT/超时。

### 3.4 `_exit` / `_Exit`

策略生效时（`WEFT_EXIT_LINUX`/`WEFT_EXIT_PARK`/`WEFT_EXIT_RETURN_ERROR`
均如此），`my__exit` 直接调用宿主 `_exit(code)`，不执行 guest cleanup，
不调用 `endBox64()`。`_Exit` 由宿主 native 映射直接终止进程。`_exit`/`_Exit`
**不受 PARK/RETURN_ERROR 影响**：即使配置为挂起或返回错误，调用它们仍立即
终止整个进程且跳过 guest atexit/`__cxa_atexit`/fini/TLS cleanup。两者在
`exit._exit`（43）与 `exit._Exit`（44）及 `exit._exit_park`/
`exit._Exit_park`/`exit._exit_return_error`/`exit._Exit_return_error`
用例中验证：不产生 atexit 标记，退出码正确。

### 3.5 `WEFT_EXIT_PARK`

`my_exit` 检测到策略为 `WEFT_EXIT_PARK` 后进入无限 `usleep(1000000)` 循环，
挂起调用线程；不执行 `CallAllCleanup`，不调用 `exit`/`_exit`，不改变全局
context。测试父进程确认 child 在 2 秒内进入 PARK、300ms 后仍存活，再以
SIGKILL 回收。

### 3.6 `WEFT_EXIT_RETURN_ERROR`

`my_exit` 通过弱符号 `weft_internal_note_exit_error(code)` 通知引擎后直接
`return` 到 guest 调用点。引擎实现位于 `libweft/weft_engine.c`：

- 通过 `weft_set_error("guest exit(%d) suppressed by WEFT_EXIT_RETURN_ERROR", code)`
  设置 TLS 错误信息；
- 通过 `printf_log(LOG_NONE, "weft-engine: guest exit(%d) suppressed by "
  "WEFT_EXIT_RETURN_ERROR\n", code)` 写入引擎日志（含 `exit_policy` 配置的
  `log_path` 时写入该文件）。

该策略不设置 `emu->quit`，不清理、不终止；guest 从 `exit` 返回后可继续执行
后续代码。`exit.return_error` 用例通过 volatile 函数指针调用 `exit(42)`（防止
编译器按 `noreturn` 删除后续代码），断言 guest 继续写出标记 `R`，宿主正常
退出码 0，且引擎日志包含 `WEFT_EXIT_RETURN_ERROR` 与 `42`。

## 4. 测试与命令

测试目录：`tests/initial/suites/exit/`

- `guest_exit.c`：x86_64 guest 夹具（`spin_work`、`call_exit`、atexit /
  `__cxa_atexit` / `_exit` / `_Exit` / reentrant / `exit_then_mark`，以及
  DSO 内 TLS 析构、fini/destructor 中注册 TLS 析构、双线程退出竞争、并发
  混合注册与 `__cxa_finalize(NULL)` 竞争 fixture）。
- `runner_exit.c`：宿主 runner，逐 case `fork()` 隔离并由父进程 `waitpid` +
  超时检查退出码、信号、标记文件与日志。
- `run.sh`：编译 guest/宿主、链接
  `-L$WEFT_BUILD_DIR -Wl,-rpath,$WEFT_BUILD_DIR -Wl,--no-as-needed -lweft -lweft-engine`，
  支持 `--compile`、`--no-fork`、`WEFT_BUILD_DIR`、`WEFT_COMPILE_ONLY`。

覆盖用例：

| 用例 | 断言 |
| --- | --- |
| `exit.default_linux` | guest `exit(42)` → 进程退出码 42 |
| `exit.multithread` | 4 个宿主 worker 同时调用 guest `spin_work`，另一线程 guest `exit(42)` → 退出码 42，无信号/超时/崩溃日志 |
| `exit.atexit` | guest `atexit` 回调执行一次（标记 `X`），退出码 42 |
| `exit.cxa_atexit` | guest `__cxa_atexit` 回调执行一次（标记 `C`），退出码 42 |
| `exit._exit` | `_exit(43)` → 退出码 43，无 atexit 标记 |
| `exit._Exit` | `_Exit(44)` → 退出码 44，无 atexit 标记，映射不经过 `my_exit` |
| `exit.reentrant` | atexit 回调内再次 `exit(7)` → 标记 `H` 一次，退出码 7 |
| `exit.host_concurrent` | 宿主线程并发调用 guest 代码 + guest `exit(42)` → 退出码 42，无崩溃 |
| `exit.park` | `WEFT_EXIT_PARK` 下 `exit(42)` 挂起而非退出，父进程 SIGKILL 回收 |
| `exit.return_error` | `WEFT_EXIT_RETURN_ERROR` 下 `exit(42)` 返回，guest 继续写标记 `R`，日志含诊断，退出码 0 |
| `exit.tls_dtor_before_dso_close` | guest DSO 内 `__cxa_thread_atexit_impl` 注册的 TLS 析构在 `weft_unload` 关闭/解除映射该 DSO 前执行并写标记 `T` |
| `exit.tls_dtor_registered_in_fini` | DSO 的 fini/destructor 中通过 `__cxa_thread_atexit_impl` 新注册 TLS 析构；延迟 unmap 批处理在 fini 完成后、`FreeElfHeader` 前执行且恰好一次（包括 `weft_unload` 路径） |
| `exit.multithread_cleanup_race` | 慢 atexit 回调执行期间另一线程 `exit(42)` 必须等待清理完成；标记完整 `SE`，退出码 42 |
| `exit.multithread_atexit_register` | 8 线程并发混合注册 128 项 per-ELF/全局 cleanup，`exit(42)` 后每项恰好执行一次 |
| `exit.cxa_finalize_multithread` | 32 项 per-ELF/全局 cleanup 被 8 线程并发 `__cxa_finalize(NULL)`，每项恰好执行一次 |
| `exit.cxa_finalize_while_register` | 128 项并发注册与 `__cxa_finalize(NULL)` 竞争，join 后再次 finalize，每项恰好一次 |
| `exit._exit_park` / `exit._Exit_park` | PARK 下 `_exit(43)`/`_Exit(44)` 仍立即终止且不写 atexit 标记 |
| `exit._exit_return_error` / `exit._Exit_return_error` | RETURN_ERROR 下 `_exit(45)`/`_Exit(46)` 仍立即终止且不写 atexit 标记 |
| `exit.return_error_no_cleanup` | RETURN_ERROR 下 `exit` 返回并写 `R`，已注册 atexit 回调不执行 |

标准验证命令（在仓库根目录执行）：

```bash
# 只编译夹具
tests/initial/suites/exit/run.sh --compile

# 完整运行（exit 0 且全部 [PASS]）
tests/initial/suites/exit/run.sh

# 确认任务 2.5 红证仍保留
test -f docs/spikes/exit-legacy-repro.md
```

预期输出末尾为 `exit summary: 0 failure(s)` 且退出码 0。

## 5. 与 legacy 基线红证的关系

任务 2.5 的红证记录保留在 `docs/spikes/exit-legacy-repro.md`，对应未修改
`my_exit` 的 `build/box64/libbox64.so` 与
`tests/initial/suites/exit_legacy/repro.sh`。旧实现中 `my_exit` 在终止前调用
`endBox64()` 做全局清理/释放，多线程 worker 会在已释放或已取消映射的 guest/
dynarec 状态上触发 SIGSEGV/SIGBUS（有时被 box64 信号处理器静默转换为退出码
42 并打印 `Sigfault/Segbus while quitting, exiting silently`）。

任务 2.6 只重建了 `weft-engine` 目标（`cmake --build build/box64 --target
weft-engine -j`），没有覆盖用于红证的 legacy `libbox64.so`；新 exit suite 使用
修复后的 `libweft-engine.so` 验证绿态。legacy `libbox64.so` 在未设置引擎策略
时仍走 `policy == -1` 的原始 `my_exit`/`my__exit` 分支。

## 6. 已知限制与边界

- **进程级终止与隔离**：`exit`/`_exit`/`_Exit` 终止整个宿主进程（包含所有
  宿主线程），不会只结束单个 guest 调用；宿主需要隔离 guest 生命周期时应在
  子进程（fork/zygote 或外部进程/容器）中运行，而不是依赖单进程内退出策略。
  共享地址空间本身不是安全沙箱（见 `docs/architecture.md` 7.6 与
  `docs/api.md` 6）。
- **清理线程**：guest `atexit`/`__cxa_atexit` 回调在调用 `exit` 的线程上
  执行，不保证是进程主线程；`my_exit` 对同一线程回调内再次 `exit` 直接终止，
  不重跑清理（`exit.reentrant`）。
- **`__cxa_atexit`/`atexit` 归属与清理顺序**：`my___cxa_atexit` 使用第三个
  参数 `dso_handle` 经 `FindElfAddress` 定位所属 ELF，再传给
  `AddCleanup1Arg`；`my_atexit` 使用回调地址 `p` 经 `FindElfAddress` 定位
  ELF，找到则调用 `AddCleanup1Arg(emu, p, NULL, h)` 记录到该 ELF 的
  `h->cleanups`，找不到则走 `AddCleanup` 追加到 context-wide
  `my_context->cleanups`。`AddCleanup1Arg` 本身不调用 `FindElfAddress`：
  它仅在 `h == NULL` 时取 `my_context->elfs ? my_context->elfs[0] : NULL`；
  在 Weft `no_main_elf` 模式下 `elfs[0]` 为 NULL，才落入 context-wide 列表。
  `my___cxa_finalize(p!=NULL)` 同样用 `p` 经 `FindElfAddress` 调用
  `CallCleanup`。`CallAllCleanup` 先按 ELF 逆序执行 per-ELF 列表，再 drain
  context-wide 列表；`dlclose` 的 `RunElfFini` 通过 `CallCleanup` 执行该
  ELF 的 atexit 项。per-ELF、context-wide、quick 与每线程列表统一由
  `cleanup_mutex` 保护，逐项锁内弹出、回调锁外执行（6.9）。
- **TLS 析构、active call 与线程清理边界（6.7/6.9 最终交集）**：guest TLS
  析构只在其 owner 线程执行，engine 不代跑其它存活线程的析构（其它线程 pending
  仍等待/BUSY）；`weft_engine_call`/bridge callback 用线程局部计数区分其它
  线程在途与当前线程自身；final `dlclose`/`PREFLIGHT_DLCLOSE`/`dlinfo` 与
  rollback **保守等待其它线程全部非豁免 active guest call / nested frame /
  active callback**：仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及其同步
  direct callback（且不在嵌套 callback 中）豁免（内部 `WEFT_ENGINE_DI_CALL_FIXUP`
  `0x57454609`，不新增公开导出/保持 16/13；不传播线程局部标志，嵌套
  `weft_engine_call`/嵌套 callback/嵌套 guest call 内 callback 非豁免）；
  固定容量 128 项 OOM-free tracked entry 只记录 owning tid/exempt 标志，跟踪
  溢出 `untracked_calls>0` 或未知 active call 保守回退全量等待；**不按 entry
  地址只等待目标库**（跨 ELF 间接调用无新 engine_call 边界，entry-only 不能
  证明无关，`loader.active_indirect` 验证 A 调 B 时关闭 B BUSY 至调用完成）；
  无关 pending-open resolver close（dup alias）仍快速返回 OK 不阻塞；
  `weft_engine_wait_active_calls` 在 engine cleanup 等全局等待路径等待其它线程
  退出；从处于 root active guest/callback 帧的线程自身发起最终
  dlclose/cleanup 直接返回 BUSY（不自等死锁、不 unmap 正在执行 DSO）。reservation/cleanup
  **只阻断新的 root 调用/其它线程新调用**（以及 preflight/wait 阶段非
  active-frame 无关 root `weft_engine_dlopen`/`weft_engine_dlsym`；仅
  reservation owner 线程可同 reservation handle 路径 dlopen 触发引用变化
  重算，非 owner 同路径/root dlopen fail-closed 返回 NULL 且不修改 dllib
  count/refcount；在途 active call/
  fini/TLS frame 内 loader API 放行；commit 阶段不再等待无关活动并允许其它
  存活 handle `dlsym`/`dlopen`，`threads.dlclose_unrelated_dlopen_gated` 验证
  阻塞构造函数的无关 DSO 被立即拒绝不挂死、完成后可正常加载调用）；已进入的
  active call/callback、fini/TLS cleanup 回调及其同线程嵌套
  `weft_engine_call`/host callback 必须
  允许完成（`weft_call_depth`/线程局部 active 计数/`weft_teardown_depth`
  的 `weft_in_active_frame` 概念），等待在途帧归零后提交。回调/fini/TLS 执行前
  不持有 engine `op_lock` 与递归 box64 lib-loader 锁：`weft_engine_dlclose`
  的 `op_lock` 仅保护 preflight/等待/提交状态更新；执行当前线程
  `CallThreadCleanupForElf`/guest fini/TLS cleanup 前临时释放 `op_lock` 与
  递归 lib-loader 锁（`librarian.c` 深度跟踪 release/reacquire；`cleanup.c`/
  `RunElfFini` wrapper；`cleanup_mutex` 始终锁外），其它线程可对其它 handle
  正常 `weft_dlsym`/`dlopen` 不因回调同步而死锁；目标 handle 由 reservation/
  closing/committing 保护不被并发卸载/新 root 调用被阻。loader teardown/fini
  回调期间 context 为 LIVE|CLOSING 但 callback state 尚未销毁，
  `weft_runtime_ctx_pin_callback`/`weft_runtime_call_enter_callback` 允许合法
  回调 pin，完全 unloaded/reloaded 拒绝。`wrappedlibdl.c::weft_dlclose_final_targets`
  （兼容入口 `weft_dlclose_final_elfs`）使用动态数组（无固定 64/128 上限）按
  box64 引用计数递归模拟依赖，返回 ELF 与 wrapped library 最终目标，返回
  0 成功/-1 invalid handle/-2 ENOMEM；任何负返回 fail-closed 绝不调用
  `my_dlclose`，保留 handle/DSO/cleanup 并映射 `WEFT_ERR_INVALID`/
  `WEFT_ERR_NOMEM`；测试专用 `WEFT_TEST_FORCE_OOM_DLCLOSE_FINAL_ELFS=1` 仅用于
  NOMEM fail-closed 回归，不改变生产行为。`elfloader.c` 加载时识别
  `STB_GNU_UNIQUE` 设置 `h->gnuunique=1`；GNU_UNIQUE DSO 视为非最终卸载，
  公共 dlclose 不提前执行/不移除 TLS 析构且 DSO 保持映射，最终 engine
  cleanup 才执行恰好一次。最终卸载批（本库+同批递归依赖/deferred ELF/wrapped）
  在释放 lib-loader 锁执行 fini/TLS 回调前先标记 `unloading`：期间同路径
  `my_dlopen`/public `weft_dlopen`/`AddNeededLib` fail-closed 返回 `NULL`，不修改
  dllib count/refcount、不返回将卸载 handle、不加载第二份映射；`my_dlsym`
  （局部/全局/递归）与 `GetAnySymbolStartEnd`/`GetSymTabStartEnd` 跳过 unloading
  ELF；无关 handle/路径的 `dlsym`/`dlopen` 仍可完成；失败回滚清理 unloading
  标记，卸载完成后同路径可重新 `dlopen` 新映射。`weft_engine_call` 基于
  `dlclose_commit_epoch` 与每次 entry 所属 ELF 或 wrapped bridge 的 unloading
  状态独立门禁（不依赖 reservation 是否仍存在），拒绝进入目标卸载 ELF/wrapped
  bridge、允许其它存活 handle 的 stub 调用；`weft_address_in_unloading_elf`/
  `weft_any_unloading_elf` 同时识别 unloading ELF 与 wrapped bridge。三类 lookup（显式 handle / `RTLD_DEFAULT`/`NULL` 全局 /
  全局伪句柄）使用隔离缓存键：显式 handle stub 与伪句柄 stub 随对应 handle
  最后引用关闭精确 tombstone（旧伪句柄 guest/host stub 关闭后安全返回 0）；
  `RTLD_DEFAULT` 全局 stub 不随首个 root handle 或伪句柄关闭失效，仅由最终
  卸载范围/全局失效/上下文卸载清理。`weft_dlsym_with_signature(w, NULL/
  RTLD_DEFAULT, ...)` 解析到的 entry 经内部 `WEFT_ENGINE_DI_FIND_OWNER`
  （`0x57454605`，不新增公开导出）与 `weft_find_owner_handle_for_addr_ex`
  区分 unloading（`-2`/busy 错误）、未映射/不可读地址（`-3` not found，不当
  main/host）、guest ELF 或 wrapped bridge 无存活 owner（`-4` not found）、
  合法 ownerless `NULL`（box64 system/callback/hostfunc bridge；host 符号先
  `dladdr`，其余 hostdata 以 `/proc/self/maps` 检查真实映射及 `r` 可读权限，
  支持 `weft_load` 后新增 mmap/大块 malloc，未映射或 `PROT_NONE` 返回 `-3`
  NOT_FOUND；边界是真实映射/可读性检查而非任意解引用/生命周期保证，
  `loader.hostdata_runtime`）与实际 owner handle（guest ELF/wrapped
  bridge，`BridgeContainsAddress` 匹配）；`weft_loader_resolve_entry_owner`
  传递明确错误。hostfunc ownerless 的 `RTLD_DEFAULT`/伪句柄 stub 均可创建/
  调用（`threads.hostfunc_global_and_pseudo_stub`/`loader.global_hostfunc_pseudo`）。
  创建全局/伪句柄 stub 时对实际 owner 执行 `weft_loader_handle_claim_resolved`
  并在 claim 下重新校验 entry 归属/未卸载后原子发布再释放 claim（并发 final
  dlclose 先 closing 则 claim 失败，claim 先则 dlclose 返回 BUSY 不 tombstone/
  unmap；已卸载/unloading/未映射不可读 entry 不创建 stub；`threads.global_owner_race`
  120 轮压力回归）。已发布全局/伪句柄 stub 按本次 final dlclose 实际卸载范围
  精确失效：内部 `WEFT_ENGINE_DI_DLCLOSE_RANGES`（`0x57454606`，不新增公开导出，
  保持 16/13）经 `weft_dlclose_final_ranges` 返回最终卸载 ELF 的 `(base,size)`
  与 wrapped library bridge 的 brick 区间（`BridgeCollectRanges`），公共
  `weft_dlclose` 在 preflight 成功后、engine commit 前查询并由 `signature_api`
  按地址区间 tombstone 对应 global/pseudo stub；任何首次/后续 range 查询非 OK
  （含 NOMEM/INVALID/NOT_READY）、`count<0`、第二次 `count>capacity` 或分配
  失败都保守 tombstone 全部 global/pseudo stub（不截断部分失效），
  `WEFT_TEST_FORCE_OOM_DLCLOSE_RANGES=1`/`WEFT_TEST_FORCE_DLCLOSE_RANGES_MISMATCH=1`
  仅测试注入（`loader.dlclose_ranges_oom`）；查询→提交集合增长 TOCTOU 由
  `other_reservation`/`was_committing` 互斥、`PREFLIGHT_DLCLOSE` 对非最终关闭
  也设置短期 reservation、engine commit 重算目标集合并由保守全失效覆盖。共享依赖多
  owner 下关闭 B 不失效 D 的全局 stub（旧 stub 仍返回 41），关闭 A 最终卸载 D
  后才失效且旧 stub 安全失败无 SIGSEGV（`loader.global_stub_shared_dependency`）；
  hostfunc 等 ownerless 全局 stub 不在任何 ELF/wrapped bridge range 内，伪句柄/
  普通 handle 关闭后仍可调用；显式 handle stub 与伪句柄 stub 仍按对应 handle
  last_ref 失效；`weft_method_stub` 无 owning handle 仍为 `owner_handle=NULL`。
  仅对最终
  卸载 ELF 等待目标 pending cleanup，并保守等待其它线程全部非豁免 active guest
  call / nested frame / active callback（仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver
  调用帧及其同步 direct callback（且不在嵌套 callback 中）豁免，内部
  `CALL_FIXUP 0x57454609`，不增公开导出/保持 16/13；不传播线程局部标志，
  嵌套 weft_engine_call/callback/guest call 内 callback 非豁免；128 项 tracked
  entry 仅记 tid/exempt，溢出/未知回退全量等待；不按 entry 地址筛目标库，
  `loader.active_indirect`、`loader.fixup_escape`；rollback 仅等待其它线程并扣除
  当前线程自身 non-exempt active callback 与自身 overflow/untracked call frame，
  `loader.rollback_callback`；无关 pending-open resolver close 仍快速 OK），
  并由引擎 `dlclose` 的 `CallThreadCleanupForElf` 执行当前线程中属于这些 ELF
  的析构，最终关闭恰好一次；公共 `weft_dlclose` 的 `PREFLIGHT_DLCLOSE`（`0x57454602`）仅短暂持
  `e->op_lock` 设置 reservation（记录所属线程），保守等待其它线程全部非豁免
  active call/callback/quiescent（仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及同步 direct callback（且不在嵌套 callback 中）豁免（不传播线程局部标志，嵌套 call/callback 非豁免），溢出/未知
  回退全量等待；不按 entry 地址筛目标）完全在 `op_lock` 外（active call 500ms 后的 host callback 可正常
  public `weft_dlopen`/`weft_dlsym`），等待后重新持锁校验 handle/重算最终目标
  （ELF+wrapped library）集合；preflight/early return 仅在非 committing 且 owner 时清理 reservation，
  进入 committing 后 `release_dlclose_reservation` 拒绝清理、early return/
  重入不触碰外层 reservation，提交完成是唯一原子清理点；`dlclose_committing_handle`
  提交期间同句柄重入 dlclose 返回 `WEFT_ERR_BUSY` 不触碰外层状态；
  `other_reservation`/`was_committing` 检查先于非最终分支（`nlibs==0 &&
  nelfs==0`）及释放自身
  reservation/解锁/`my_dlclose`，外部 reservation/commit 期间（包括递归 fini
  内关闭外层目标 handle、非最终依赖或 wrapped-only handle）返回 BUSY、不调用 `my_dlclose`、
  不消耗引用、不触碰外层状态，外层提交完成后可重试（扩展
  `threads.committing_nonfinal_busy_retry` 验证 B 引用不消耗且仍可调用）；
  `PREFLIGHT_DLCLOSE` 对非最终关闭也设置短期 reservation（自身 preflight 后
  并发 owner dlopen 使目标集变 0 的合法路径释放自身 reservation 并完成）；
  public `weft_dlopen` 保存/合并 handle 与 pending open 的别名集合：强身份
  `P:`(canonical realpath)/`W:`(wrapped library name) 与弱别名 `S:`(ELF
  DT_SONAME 或 bare soname/basename；`weft_loader_elf_soname`)/`R:`(fallback
  展开 request key)，覆盖 library_paths/默认搜索/$ORIGIN/symlink/相对路径/../soname。
  双方均有强身份时只比较强身份，弱 `S:`/`R:` 不单独导致跨库冲突——不同目录同
  basename/同 SONAME 独立库可并存且无关 close 返回 OK（`loader.path_alias_independent`
  覆盖同 base 同 soname、异 base 同 soname、同 base 异 soname）；仅一方有强身份
  时允许 `S:` 匹配已加载库记录的 SONAME/basename（未解析 bare soname 无 canonical
  仍保持 full path+DT_SONAME 同库排斥）；双方均无强身份时只比较 `R:`（未解析
  绝对路径不跨目录按 basename 误配）。closing handle 匹配别名 open 返回 NULL，
  pending alias open 期间 `weft_dlclose` 返回 `WEFT_ERR_BUSY` 不提前 last_ref
  注销/tombstone stub（`loader.path_alias_close_busy` 覆盖 full+soname/libpaths/
  symlink/相对/..）；engine active/fini/TLS frame 对 reserved/committing handle
  同库别名 dlopen 也 fail-closed；弱别名保守匹配不是反向 inode 证明但不跨库冲突；IFUNC/注册失败经内部
  `WEFT_ENGINE_DI_ROLLBACK_PREPARE`（`0x57454608`，不新增公开导出）建立独立
  rollback reservation，再查询 `DLCLOSE_RANGES` 失效 global/pseudo stub，最后
  提交 `WEFT_ENGINE_DI_ROLLBACK_DLOPEN`（`0x57454607`）；实际 final 卸载前
  仅等待其它线程非豁免 active call/callback/untracked frame（扣除当前线程自身 non-exempt active callback 与自身 overflow/untracked call frame 并跳过自身 tracked frame；仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及同步 direct callback 豁免，不传播线程局部标志，嵌套 call/callback 非豁免；其它线程溢出/未知回退全量等待，2000ms 超时 BUSY；`loader.rollback_callback`）、标记 unloading ELF/wrapped lib、走 commit
  epoch/unloading 清理且不修改外层 reservation/commit 状态，与外部 close
  reservation/commit/unload 串行等待/协调；same-handle 外部 close reservation
  仅非 final rollback 不触碰外层状态；mock engine 兼容原回滚；rollback 失败
  显式写入错误返回不静默忽略/泄漏（修复旧并发 probe 泄漏/destructor 时机；
  `loader.rollback_shared_dependency`）；非最终关闭与
  冲突 BUSY 在 stub 失效前判定，stub tombstone 与 engine commit 原子、无二次
  BUSY；非最终关闭 ACL 为 `nlibs==0 && nelfs==0`，`my_dlclose` 在 `op_lock` 外
  `weft_teardown_depth` frame 内执行，防并发引用变化意外 final unload 回调
  同线程重入 loader API 死锁，意外 final 仍由 unloading 标记/root gate 阻止
  进入目标 ELF/wrapped bridge；wrapped-only 最终关闭纳入同一 quiesce/commit/
  unloading/root gate/range（不再因无 ELF 走 `nelfs==0` 旁路），wrapped 初始
  `refcnt=0` 使最后 close 真正释放 wrapper/bridge、普通非最终 close 正常；
  wrapped libc 不再永久驻留/跳过 `WrappedLib_FinishFini`（`CUSTOM_FINI` 仅
  `freeMy()`，`_fini` 继续释放 host dlopen handle/alt/needed/bridge；host libc
  系统库由宿主保留与 wrapper 资源释放区分；`loader.wrapped_resource_cycle` 50
  轮 open/close rwxp 不增长，dynarec=0 差值 0，r8 差值区分 dynarec 代码缓存与
  bridge 泄漏）；wrapped libdl（64/32 位）移除 `CUSTOM_FINI closeAllDLOpened()`，普通依赖卸载 wrapped libdl 不关闭其它存活 handle，仅 engine/context teardown 的 `weft_engine_cleanup` 显式 `closeAllDLOpened` 提交点关闭全部 handles；释放 bridge 前保守等待其它线程全部非豁免 active call/callback 与 quiescent（仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及同步 direct callback（且不在嵌套 callback 中）豁免（不传播线程局部标志，嵌套 call/callback 非豁免），溢出/未知回退全量等待），超时
  `WEFT_ERR_BUSY` 保留可重试；preflight final close 在 stub 失效前以 `weft_unloading_track_libs(engine,&token)` 安装唯一单调 token/owner 绑定的独立 commit 生命周期 bridge ranges 快照（`clear_owned`/`owned_by` 仅匹配/清自己 snapshot，旧无条件 clear 移除；安装与 reservation handle 归属校验在 `lifecycle_lock` 原子完成）（不依赖 maplib/local_maplib 或 per-library 标记），分配失败返回失败/NOMEM 并清空部分快照、不静默降级：preflight OOM 清理 reservation、返回 NOMEM、不提前 tombstone handle/stub、不卸载、恢复后重试成功；rollback snapshot OOM 清理 rollback reservation/状态并返回 NOMEM、不提交/不触碰外层（`WEFT_TEST_FORCE_OOM_UNLOADING_TRACK=1` 仅测试注入，`loader.unloading_snapshot_oom`）；commit/rollback 在同一 `lifecycle_lock` 内先清 `dlclose_committing`/reservation/rollback 状态，再释放所属 snapshot，最后 broadcast（`dlclose_commit_epoch` 在进入 commit/rollback commit 时单调递增，不在清理时清零）（所有 early-return/failure 仅 owner 原子清理匹配 token/handle 的 snapshot，不锁外全局 clear），`CANCEL_DLCLOSE` 仅 owner 实际清除本线程 `dlclose_reserved` preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL 完全不触碰 snapshot；`CANCEL_UNLOAD` 不触碰 commit snapshot；rollback 独立 `rollback_reserved`/committing 期间幂等 CANCEL 不清 post-FreeBridge/post-map-remove 保护快照；`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入放大清理后交错窗口；unit cancel snapshot window/cancel_owner_race 与扩展 wrapped window/`loader.snapshot_owner_isolation` 回归）；
  `Free1Library` 在 fini/FinishFini 后才移出 maps，map 移除/FreeBridge 后至
  commit 清理前 `weft_address_in_unloading_elf`/`weft_any_unloading_elf`/FIND_OWNER
  仍按该 commit snapshot 拒绝旧 bridge 地址（root call `WEFT_ERR_NOT_INIT`、
  FIND_OWNER `WEFT_ERR_BUSY`；`WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS` 仅测试注入
  post-FreeBridge/post-map-remove 延迟窗口），失败/完成清理后同路径 reload 得到新
  bridge 正常（unit wrapped unloading window 含 reload 回归）；system/callback/hostfunc
  bridge 保持 ownerless
  不当 wrapped 目标；wrapped 最终关闭使显式/全局 stub 安全失效
  （`loader.wrapped_quiesce`）。重复 `dlopen`
  非最终关闭、
  `RTLD_NODELETE`、gnu-unique、仍被其它 handle/依赖引用时不等待 active call、
  不提前执行/不移除 cleanup 项；非最终关闭不执行析构。`library.c` 将线程局部
  deferred ELF 批处理拆分清理与 unmap：递归卸载链内
  `weft_run_deferred_elf_cleanup(emu,0)` 仅执行 pending TLS 析构而不 unmap
  （递归 FiniLibrary/RunElfFini/`.fini_array`/`.fini` 期间保持所有目标 ELF
  映射；`RunElfFini` wrapper 回调前释放/回调后恢复 lib-loader 锁；wrapped fini
  前同样只做 TLS 清理），顶层 `weft_flush_deferred_elfs`（`final_unmap=1`）在
  全部 fini 后以单次 4096 项/最多 64 轮资源保护预算执行剩余 TLS 析构并统一
  `FreeElfHeader` unmap；该上限是异常/恶意自注册的保护而非常态语义，超限打印
  明确诊断并安全丢弃残余目标项（不遗留指向已 unmap 的 cleanup）；dep→main
  反向注册回归（B fini 注册位于 A 的 TLS 析构，A 执行析构时仍 mapped、恰好
  一次）。`Free1Library` 在 fini/TLS 回调前保存稳定 `lib`+`dlopen_idx` 并清空
  调用方 `*the_lib` 槽位，`RemoveDlopen` 按稳定 idx 清 `dllibs[idx]`；A（NEEDED
  libc.so.6）fini 内重入 `dlopen` B（无 libc）触发 `dllibs` realloc 且预开
  无关 C 后 A/B/C handle/dllib/B stub/close/reopen 正常，A 关闭及其 libc/libdl
  依赖 teardown 不关闭其它存活 handle，B/C 存活且 stub 可调用（64/32 位
  wrappedlibdl `CUSTOM_FINI closeAllDLOpened()` 已移除，仅 engine cleanup 显式
  提交点关闭全部 handles；`loader.realloc_fini_reentry`）。deferred flush 若 `emu==NULL` 先尝试
  `thread_get_emu_no_create`/`thread_get_emu`，仍无 emu 时输出错误级诊断
  （`LOG_NONE`/`Error:`）而非静默跳过；覆盖公共 `weft_dlclose`、
  `weft_unload`/`closeAllDLOpened` 与依赖递归。
  清理 helper `CallThreadCleanupForElfBudget`/`CallThreadCleanupDiscardForElf`
  均在 `cleanup_mutex` 内操作，空表释放与 condvar 通知保持。随后
  `weft_engine_cleanup` 先阻断新 root 调用但保持 initialized 让已进入帧完成
  嵌套调用，等待其它线程 active guest calls/callbacks、guest-created worker/
  在途 `emuthread_destroy`/其它线程 pending TLS cleanup（有界 2 秒，
  `WEFT_THREAD_*`）。**直接 engine cleanup（无 unload reservation）**保留
  bounded BUSY 回滚：**等待超时不继续卸载、不释放/摘除 emu/et/cleanup/node、
  不关闭 DSO、不释放 context、不丢弃 pending cleanup**，内部回滚
  `initialized`/`callback_shutting_down`/`unload_reserved`、取消 retiring、
  保留 context/DSO/emu/cleanup 并允许重试；`weft_engine_dlclose` 非最终或
  等待超时返回 `WEFT_ERR_BUSY` 且不调用 `my_dlclose`。**公共 `weft_unload`**
  则通过 preflight reservation 门禁 active frames/guest workers，
  `weft_thread_detach_nodes` 固定 32 项栈上批量循环替代 `box_malloc` 消除
  提交 OOM 点；cleanup 不可逆阶段对已门禁对象无界等待、无 OOM/不可失败提交、
  不再 late BUSY/半失败（`threads.unload_commit_many_threads` 40 线程 >32 批
  验证 unload/reload 无泄漏）。cleanup 成功路径置 `weft_teardown_depth++` 允许
  当前线程 fini/TLS/host 回调与同线程嵌套调用，再次确认 active frames 归零后
  才 `closeAllDLOpened`。
  公共 `weft_dlclose` 的 `PREFLIGHT_DLCLOSE`（`0x57454602`）仅短暂持
  `e->op_lock` 设置 reservation（记录所属线程），保守等待其它线程全部非豁免
  active call/callback/quiescent（仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧
  及其同步 direct callback（且不在嵌套 callback 中）豁免，内部
  `CALL_FIXUP 0x57454609`，不增公开导出；不传播线程局部标志，嵌套 call/callback
  非豁免；128 项 tracked entry 仅记 tid/exempt，溢出/未知回退全量等待；不按
  entry 地址筛目标，`loader.active_indirect`、`loader.fixup_escape`）完全在 `op_lock` 外，等待后重新持锁校验 handle/重算最终目标
  （ELF+wrapped library）集合；仅非 committing 且 owner 提前返回可清理，进入 committing 后
  `release_dlclose_reservation` 拒绝清理、early return/重入不触碰外层状态，
  提交完成是唯一原子清理点；`dlclose_committing_handle` 提交期间同句柄重入
  dlclose 返回 `WEFT_ERR_BUSY` 不触碰外层状态；`other_reservation`/
  `was_committing` 检查先于非最终分支（`nlibs==0 && nelfs==0`）及释放自身
  reservation/解锁/`my_dlclose`，外部 reservation/commit 期间（包括递归 fini
  内关闭外层目标、非最终依赖或 wrapped-only handle）返回 BUSY、不调用
  `my_dlclose`/不消耗引用/不触碰外层状态，外层完成后可重试；
  `PREFLIGHT_DLCLOSE` 对非最终关闭也设置短期 reservation（自身 preflight 后
  并发 owner dlopen 使目标集变 0 仍释放自身 reservation 合法完成）；对 preflight 任意非
  `WEFT_OK`（BUSY/INVALID/ENOMEM）恢复 `rec->closing=0`、不 tombstone stub、
  不破坏 handle（handle/DSO 仍可用可重试）；非最终关闭与冲突 BUSY 在 stub
  失效前判定，另一 handle 非最终 close 在 committing 时返回 BUSY 且 stub
  可用/可重试；preflight/wait
  阶段只阻断新 root/其它线程新调用及非 active-frame 无关 root engine
  `dlopen`/`dlsym`（仅 reservation owner 线程可同 reservation handle 路径
  dlopen 触发引用变化重算，非 owner 同路径/root dlopen fail-closed 不改
  dllib count/refcount；active/fini/TLS frame 放行，commit 阶段允许其它存活
  handle 操作），stub tombstone/
  `DLCLOSE_RANGES`（含 wrapped bridge brick 区间；任何查询失败/第二次
  count>capacity/分配失败保守全失效 global/pseudo stub，远早于 commit）
  →`my_dlclose` 同一提交窗口内 engine dlclose
  复用 reservation 不再二次 BUSY；`weft_engine_call` 基于
  `dlclose_commit_epoch` 与每次 entry 所属 ELF 或 wrapped bridge unloading 状态
  独立门禁（不依赖 reservation 存在），拒绝进入卸载目标 ELF/wrapped bridge、
  允许其它存活 handle stub；`weft_address_in_unloading_elf`/
  `weft_any_unloading_elf` 同时识别 unloading ELF 与 wrapped bridge。
  `WEFT_ENGINE_DI_CANCEL_DLCLOSE` (`0x57454603`) 仅 owner、非 committing、
  匹配 handle 可取消，无 reservation 幂等 OK，非 owner 返回 BUSY 保留 owner
  reservation；仅 owner 实际清除本线程 `dlclose_reserved` preflight reservation
  时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token 匹配原子
  清除其 commit snapshot，无 reservation 幂等 CANCEL 完全不触碰任何 snapshot
  （`CANCEL_UNLOAD` 不触碰 commit snapshot；rollback 独立 rollback_reserved/
  committing 期间不清 post-FreeBridge 保护快照；`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS`
  仅测试注入；unit cancel snapshot window/cancel_owner_race 回归：rollback delay
  窗口 CANCEL OK 后 FIND_OWNER 仍 BUSY、root call `WEFT_ERR_NOT_INIT`；invalid
  direct dlclose 不影响新 snapshot/扩展 wrapped window invalid/NULL 不清 snapshot）。公共 `weft_unload` 破坏性修改
  前经内部 `WEFT_ENGINE_DI_PREFLIGHT_UNLOAD`（`0x57454601`）记录 owner 线程并
  设置 `unload_reserved=1`/retiring 并等待 active frames/workers/pending TLS
  cleanup；等待失败回滚 reservation/retiring 返回 BUSY，`context.c` 完整回滚
  LIVE/closing/in-progress；成功后 reservation 保持到 engine cleanup 提交：
  `unload_reserved`/`callback_shutting_down` 窗口拒绝非 active-frame 的新
  root direct engine `dlopen`/`dlsym`，允许 active call/fini/TLS frame/嵌套
  调用与 teardown 自身 engine dlclose 的 guest fini；cleanup 不可逆阶段无界
  等待已门禁对象、公共 unload 无 OOM/不可失败提交、不再 late BUSY/半失败；
  cleanup 清理 `unload_reserved`/retiring/lifecycle；
  `WEFT_ENGINE_DI_CANCEL_UNLOAD`（`0x57454604`）仅 owner 且非
  `callback_shutting_down` cleanup commit 相位可取消（无 reservation 幂等 OK），
  非 owner 返回 BUSY 保留 unload reservation/retiring；`context.c`/
  `core_release_storage` 已移除 cleanup 后对已释放 engine 调用 `dlerror(e)`
  的字符串检测与 late BUSY 半重置分支，不忽略最终 cleanup 失败、不泄漏 core
  log/paths、不留 live engine+dead ctx。
  非 glibc 的 key 语义与卡死 guest 线程不能强行中断，详见
  `docs/architecture.md` 7.3。
- **公开卸载顺序**：`src/runtime/context.c::weft_unload`（状态转移/closing）
  → `src/api/runtime_api.c::weft_runtime_ctx_teardown`（preflight request
  `0x57454601` 设置 unload reservation/retiring，失败回滚/取消
  `0x57454604`；任意非 OK 完整回滚 LIVE；通过后才失效旧 stub/摘除 loader
  state）→ `src/api/loader_api.c::weft_loader_ctx_destroy`（动态最终卸载目标
  （ELF+wrapped library）集合与 frame-aware reservation/提交窗口；回调前释放 op_lock 与递归
  lib-loader 锁；提交前标记目标卸载批 `unloading` 隔离同路径 dlopen/符号
  查找；engine `dlclose` 在 `my_dlclose` 前执行当前线程该 ELF TLS 析构，
  library.c 延迟 unmap drain fini 期间新注册 TLS 析构及错误级无 emu 诊断）→
  callback/signature/fork/dl_api teardown → `weft_engine_cleanup`（阻断新
  root/direct engine `dlopen`/`dlsym` 但允许在途帧/同线程嵌套调用与 teardown
  自身 dlclose 的 guest fini，reserved unload 不可逆阶段无界等待已门禁
  active calls/其它线程/worker/pending cleanup 形成不可失败提交；直接 cleanup
  超时 BUSY 回滚不继续；成功后置 teardown frame 执行当前线程
  `CallThreadCleanup` → `CallAllCleanup` → 再次 drain 当前线程 → 确认 active
  帧归零 → `closeAllDLOpened`；并清理 unload_reserved/retiring/lifecycle）；
  未新增公开导出，保持 `libweft.so` 16 / `libweft-engine.so` 13。
- **直接系统调用/自定义 libc**：绕过 libc 符号 `exit`/`_exit`/`_Exit`
  （例如 guest 直接执行 `exit_group` 系统调用）不会经过策略分派或
  RETURN_ERROR 诊断。
- **PARK 占用**：`WEFT_EXIT_PARK` 会永久挂起调用线程（循环 `usleep`），
  调用者需自行终止进程或线程；它不执行任何 guest 清理。
- **RETURN_ERROR 是调试策略**：`exit` 返回后 guest 继续在假设“进程已终止”的
  路径上执行，可能引发后续未定义行为；仅用于诊断/测试，不应用于生产。
- **legacy 行为**：未通过 Weft 引擎配置策略时（`policy == -1`）`my_exit` 仍
  调用 `endBox64()`，`libbox64` 既有多线程退出竞争行为保持原样；本修复不会
  自动改变直接使用 `libbox64` 的程序。

## 7. 任务 6.8/6.9：并发清理、TLS DSO 生命周期与退出策略契约（已实现）

本节记录任务 6.8 新增测试契约与任务 6.9 的实现结果。6.8 阶段保存的两项红证
为：`exit.tls_dtor_before_dso_close` 析构跳转到已卸载 DSO 的 `tls_dtor_cb`
（`guest_pc=0x7fff00002390`，SIGSEGV 11，marker 缺失）；`exit.multithread_cleanup_race`
中二次 `exit` 提前终止进程导致 marker 仅有 `S`。6.9 已修复，当前
`tests/initial/suites/exit/run.sh` 全部 21/21 个用例通过、`stress_exit_cleanup`
返回 0。

### 7.1 契约

1. **多线程 `exit`/`atexit`**：
   - per-ELF cleanup 列表（`elfheader_t->cleanups`）与 context-wide
     `my_context->cleanups` 的注册/弹出/释放使用统一同步（`cleanup_mutex`），
     回调在锁外执行；多线程注册不越界、不 UAF、不丢失既定清理项。
   - 多个线程同时调用 guest `exit(code)` 时，同一时刻至多一个线程执行进程级
     cleanup；其它线程等待在途清理完整结束，不得通过宿主 `exit()` 提前终止
     进程；已登记 atexit/`__cxa_atexit` 回调各执行恰好一次。
2. **`CallAllCleanup` 重入**：同一进程内并发或回调重入触发
   `CallAllCleanup`/`__cxa_finalize(NULL)` 时，不重复执行已弹出项；回调内再次
   `exit` 遵循 libc“直接终止、不重跑清理”语义（`exit.reentrant` 回归保持）。
3. **退出策略语义**：
   - `exit`：`WEFT_EXIT_LINUX` 执行 cleanup 后宿主 `exit`；`WEFT_EXIT_PARK`
     挂起调用线程且不清理；`WEFT_EXIT_RETURN_ERROR` 记录诊断并返回调用者且
     不清理。
   - `_exit`/`_Exit`：三种策略下均立即终止进程，不执行 guest
     atexit/`__cxa_atexit`/fini/TLS cleanup，不受 PARK/RETURN_ERROR 影响。
4. **TLS 析构 DSO 生命周期与最终卸载范围（含 fini/GNU_UNIQUE/frame-aware）**：
   `weft_engine_dlclose` 对动态容量 `weft_dlclose_final_targets` 判定的最终
   卸载目标（ELF 集合 + wrapped library 集合；含依赖间接卸载；负返回 fail-closed
   不调用 `my_dlclose`；`WEFT_TEST_FORCE_OOM_DLCLOSE_FINAL_ELFS=1` 仅测试注入）
   在 `my_dlclose` 前对 ELF 集执行当前线程 `CallThreadCleanupForElf`；wrapped-only
   最终关闭同一流程，wrapped 初始 `refcnt=0` 最后 close 真正释放 wrapper/bridge，
   wrapped libc 正常执行 `freeMy()+WrappedLib_FinishFini` 释放 host dlopen/
   alt/needed/bridge（host libc 系统库映射由宿主保留；`loader.wrapped_resource_cycle`），
   `Free1Library` 在释放依赖/wrapped bridge 前以 `weft_run_deferred_elf_cleanup(emu,0)`
   仅执行 fini/TLS 析构不 unmap，并保持 wrapped 在 maps 至 fini/FinishFini 后，
   释放清理由顶层 `weft_flush_deferred_elfs` 统一 unmap；preflight final close
   在 stub 失效前以 `weft_unloading_track_libs(engine,&token)` 安装唯一单调
   token/owner 绑定的独立 commit 生命周期 bridge ranges 快照（`clear_owned`/
   `owned_by` 仅匹配/清自己 snapshot，旧无条件 clear 移除；安装与 reservation
   handle 归属校验在 `lifecycle_lock` 原子完成），分配失败返回 NOMEM/清理 preflight reservation/不提前 tombstone
   handle/stub/不卸载且重试成功（`WEFT_TEST_FORCE_OOM_UNLOADING_TRACK=1` 仅测试
   注入，`loader.unloading_snapshot_oom`）；commit/rollback 在同一 `lifecycle_lock` 内先清
   `dlclose_committing`/reservation/rollback 状态，再释放所属 snapshot，最后 broadcast（`dlclose_commit_epoch` 在进入 commit/rollback commit 时单调递增，不在清理时清零）（所有 early-return/failure 仅 owner 原子清理匹配 token/handle 的 snapshot，不锁外全局 clear），
   `CANCEL_DLCLOSE` 仅 owner 实际清除本线程 `dlclose_reserved` preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL 完全不触碰 snapshot；`CANCEL_UNLOAD` 不触碰 commit snapshot；rollback 独立 `rollback_reserved`/committing 期间幂等 CANCEL 不清 post-FreeBridge/post-map-remove 保护快照；`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入放大清理后交错窗口；unit cancel snapshot window/cancel_owner_race 与扩展 wrapped window/`loader.snapshot_owner_isolation` 回归）；map
   移除/FreeBridge 后至 commit 清理前 FIND_OWNER/root call 仍按该 commit snapshot
   fail-closed（`WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS` 仅测试注入；unit wrapped
   unloading window 覆盖 post-FreeBridge/post-map-remove + reload）；
   bridge unloading 拒绝新 root 调用；非最终关闭/`RTLD_NODELETE`/
   gnu-unique/仍被其它 handle 或依赖引用不提前执行/不移除 cleanup 项，最终
   关闭恰好一次。GNU_UNIQUE DSO 视为非最终卸载，最终 engine cleanup 才执行
   析构。`library.c` 延迟 unmap 批处理在全部 fini 后以单次 4096 项/最多 64 轮
   资源保护预算（异常/恶意自注册上限而非常态语义）drain fini/atexit 新注册
   及同批/依赖互相注册的当前线程 TLS 析构，超限诊断后丢弃残余目标项再
   `FreeElfHeader`；`emu==NULL` 时先尝试 `thread_get_emu_no_create`/
   `thread_get_emu`，仍无则输出错误级诊断（`LOG_NONE`/`Error:`）而非静默
   跳过。最终卸载批提交前标记 `unloading`：同路径 `my_dlopen`/public
   `weft_dlopen`/`AddNeededLib` fail-closed 返回 `NULL`（不改 dllib count/
   refcount、不返回将卸载 handle/不加载第二份映射），`my_dlsym`（局部/全局/
   递归）与 `GetAnySymbolStartEnd`/`GetSymTabStartEnd` 跳过 unloading ELF，
   无关 handle/路径仍可用；失败回滚清理 unloading 标记，卸载完成后同路径可
   重新 `dlopen`。`weft_engine_call` 基于 `dlclose_commit_epoch` 与每次 entry
   所属 ELF 或 wrapped bridge unloading 状态独立门禁（不依赖 reservation
   存在），拒绝进入目标卸载 ELF/wrapped bridge、允许其它存活 handle stub；
   `weft_address_in_unloading_elf`/`weft_any_unloading_elf` 同时识别 unloading
   ELF 与 wrapped bridge；三类 stub lookup（显式 handle /
   RTLD_DEFAULT 全局 / 伪句柄）缓存键隔离，显式 handle stub 与伪句柄 stub 随
   对应 handle 最后引用关闭 tombstone（旧伪句柄 guest/host stub 安全返回 0），
   `RTLD_DEFAULT` 全局 stub 不随首个 handle/伪句柄关闭失效；
   `weft_dlsym_with_signature(NULL/RTLD_DEFAULT)` 经 `FIND_OWNER`/
   `weft_loader_resolve_entry_owner` 区分 unloading/未映射不可读/无存活
   owner/合法 ownerless host symbol（box64 system/callback/hostfunc bridge、
   host 符号先 `dladdr`，其余 hostdata 以 `/proc/self/maps` 检查真实映射及
   `r` 可读权限，支持 `weft_load` 后新增 mmap/malloc，PROT_NONE/unmapped 拒绝
   `-3` NOT_FOUND；边界为真实映射/可读性检查非任意解引用，`loader.hostdata_runtime`）/
   实际 owner（guest ELF/wrapped bridge 经
   `BridgeContainsAddress` 匹配），对实际 owner claim 并在 claim 下重验证后
   原子发布（`threads.global_owner_race` 120 轮）；hostfunc ownerless 的
   `RTLD_DEFAULT`/伪句柄 stub 均可创建/调用
   （`threads.hostfunc_global_and_pseudo_stub`/`loader.global_hostfunc_pseudo`）。
   已发布 global/pseudo stub 按本次最终卸载 ELF 与 wrapped bridge brick 区间
   （内部 `DLCLOSE_RANGES`，`0x57454606`，非公开导出，`BridgeCollectRanges`）
   精确失效；任何首次/后续查询非 OK（含 NOMEM/INVALID/NOT_READY）、第二次
   `count>capacity` 或分配失败保守 tombstone 全部 global/pseudo stub（测试注入
   `WEFT_TEST_FORCE_OOM_DLCLOSE_RANGES`/`WEFT_TEST_FORCE_DLCLOSE_RANGES_MISMATCH`
   仅回归，`loader.dlclose_ranges_oom`）；查询→提交集合增长 TOCTOU 由
   `other_reservation`/`was_committing` 互斥、`PREFLIGHT_DLCLOSE` 对非最终关闭
   也设短期 reservation、engine commit 重算目标集合并由保守全失效覆盖；
   共享依赖多 owner 关闭 B 不失效 D stub（仍返回 41）、关闭 A 最终卸载 D 后
   才安全失效无 SIGSEGV（`loader.global_stub_shared_dependency`），hostfunc
   ownerless 全局 stub 不在区间内、伪句柄/普通 handle 关闭后仍有效
   （`loader.global_hostfunc_pseudo`）；显式
   handle stub 与伪句柄 stub 仍按 handle last_ref 失效。其它存活线程 TLS
   析构在 owner 线程执行；
   `weft_engine_cleanup` 先阻断新 root 调用但允许在途帧/同线程嵌套调用完成，
   等待其它线程 active guest calls/callbacks（从 root active 帧自身发起清理
   直接 BUSY）、guest worker/在途 destroy/pending TLS cleanup；直接 engine
   cleanup 超时以 BUSY 中止并回滚状态、不关闭 DSO/不释放 context/不移除
   cleanup/node，公共 `weft_unload` 的 reservation 成功后在不可逆阶段对已门禁
   对象无界等待、无 OOM/不可失败提交（`weft_thread_detach_nodes` 固定 32 项栈
   批量替代 `box_malloc`；`threads.unload_commit_many_threads` 40 线程 >32 批；
   `unload_reserved`/`callback_shutting_down`
   窗口拒绝非 active-frame 新 root direct engine `dlopen`/`dlsym`，teardown
   自身 engine dlclose 的 guest fini 允许）；成功后在 `weft_teardown_depth` 下
   执行当前线程 `CallThreadCleanup` → `CallAllCleanup` → 再次 drain 当前
   线程 → 再次确认 active 帧归零 → `closeAllDLOpened`。回调/fini/TLS 执行前
   释放 engine `op_lock` 与递归 lib-loader 锁，`cleanup_mutex` 始终锁外；
   `PREFLIGHT_DLCLOSE` 仅短暂持 `op_lock` 设置 reservation（记录所属线程），
   等待 active/quiescent 在锁外，等待后重算最终目标（ELF+wrapped library）
   集合；仅非 committing 且
   owner 提前返回可清理，进入 committing 后 `release_dlclose_reservation`
   拒绝清理、early return/重入不触碰外层状态，提交完成唯一原子清理；
   `dlclose_committing_handle` 提交期间同句柄重入 dlclose 返回 BUSY 不触碰
   外层状态；`other_reservation`/`was_committing` 检查先于非最终分支
   （`nlibs==0 && nelfs==0`）及释放自身 reservation/解锁/`my_dlclose`
   （外部 reservation/commit 期间含递归 fini 关闭外层目标、非最终依赖或
   wrapped-only handle 返回 BUSY、不调用 `my_dlclose`/不消耗引用/不触碰外层
   状态；`PREFLIGHT_DLCLOSE` 对非最终关闭也设短期 reservation）；`0x57454603`
   仅 owner 且非 committing/匹配 handle 可取消（无 reservation 幂等 OK，非
   owner 返回 BUSY 保留 owner reservation；仅 owner 实际清除本线程 `dlclose_reserved`
   preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle
   与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL/
   `CANCEL_UNLOAD` 不触碰 commit snapshot，rollback 独立 committing 期间不清
   post-FreeBridge 保护快照，`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入，
   unit cancel_owner_race/扩展 wrapped window/`loader.snapshot_owner_isolation`
   回归）；preflight/wait 阶段拒绝非
   active-frame 无关 root engine `dlopen`/`dlsym`（仅 reservation owner 线程可
   同 reservation handle 路径 dlopen 触发引用变化重算，非 owner 同路径/root
   dlopen fail-closed 不改 dllib count/refcount/active/fini/TLS frame 放行；
   `threads.dlclose_unrelated_dlopen_gated`），commit 阶段允许其它存活 handle
   操作；public `weft_dlopen` 以强身份 `P:`/`W:` 与弱别名 `S:`/`R:` 规则互斥同库 open/close（双方均有强身份只比较强身份，不同目录同 basename/SONAME 独立库不冲突，`loader.path_alias_independent`；仅一方有强身份可按 `S:` 匹配未解析 bare soname；双方无强身份只按 `R:`；同库 full+soname 仍 BUSY，`loader.path_alias_close_busy`）
   （pending alias open 时 close BUSY 不提前 last_ref/tombstone；active/fini/
   TLS frame 同库别名 reserved/committing open fail-closed），IFUNC/注册失败经
   `ROLLBACK_PREPARE`（`0x57454608`，非公开导出）→ `DLCLOSE_RANGES` 失效
   global/pseudo stub → `ROLLBACK_DLOPEN`（`0x57454607`）提交，不触碰外层状态
   （`loader.rollback_shared_dependency`），失败显式上报；wrapped-only 最终关闭
   纳入 quiesce/commit/unloading/root gate/range，wrapped 初始 `refcnt=0`
   最后 close 真正释放 wrapper/bridge（wrapped libc 正常 FinishFini 不永久驻留，
   `loader.wrapped_resource_cycle`；preflight 在 stub 失效前以
   `weft_unloading_track_libs(engine,&token)` 安装唯一单调 token/owner 绑定的独立 commit 生命周期 bridge ranges 快照（`clear_owned`/`owned_by` 仅匹配/清自己 snapshot，旧无条件 clear 移除；安装与 reservation handle 归属校验在 `lifecycle_lock` 原子完成），
   分配失败返回 NOMEM/清理 reservation/不提前 tombstone/不卸载且重试成功
   （`WEFT_TEST_FORCE_OOM_UNLOADING_TRACK=1` 仅测试注入，
   `loader.unloading_snapshot_oom`）；commit/rollback 在同一 `lifecycle_lock` 内先清
   `dlclose_committing`/reservation/rollback 状态，再释放所属 snapshot，最后 broadcast（`dlclose_commit_epoch` 在进入 commit/rollback commit 时单调递增，不在清理时清零）（所有 early-return/failure 仅 owner 原子清理匹配 token/handle 的 snapshot，不锁外全局 clear），`CANCEL_DLCLOSE` 仅 owner 实际清除本线程 `dlclose_reserved` preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL 完全不触碰 snapshot；`CANCEL_UNLOAD` 不触碰 commit snapshot；rollback 独立 `rollback_reserved`/committing 期间幂等 CANCEL 不清 post-FreeBridge/post-map-remove 保护快照；`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入放大清理后交错窗口；unit cancel snapshot window/cancel_owner_race 与扩展 wrapped window/`loader.snapshot_owner_isolation` 回归）；
   map 移除/FreeBridge 后至 commit 清理前仍拒绝旧地址，失败/完成清理后同路径
   reload 得新 bridge 正常，`WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS` 仅测试注入），
   bridge unloading 拒绝新 root 调用，system/callback/hostfunc
   bridge 保持 ownerless；`weft_engine_call` 基于
   `dlclose_commit_epoch` 与每次 entry 所属 ELF/wrapped bridge unloading 状态
   独立门禁，不依赖 reservation 存在；非最终
   `my_dlclose` 在 `op_lock` 外 teardown frame 内执行防同线程回调重入死锁。
   公开 `weft_unload` 通过 `0x57454601` 记录 owner 并设置 unload reservation/
   retiring 保持到 cleanup 提交（避免 late BUSY/半失败）；等待失败回滚并用
   `0x57454604` 仅 owner 且非 cleanup commit 相位取消未提交 reservation
   （无 reservation 幂等 OK，非 owner 返回 BUSY 保留状态），`context.c`/
   `core_release_storage` 已移除 cleanup 后 dlerror 字符串检测与 late BUSY
   半重置分支，不忽略最终 cleanup 失败、不泄漏 core log/paths、不留 live
   engine+dead ctx。析构函数指针位于 guest DSO 时不得在 DSO 卸载后跳转。

### 7.2 测试状态

| 用例 | 覆盖点 | 状态 |
| --- | --- | --- |
| `exit.tls_dtor_before_dso_close` | guest 通过 `__cxa_thread_atexit_impl` 注册 DSO 内 TLS 析构；`weft_unload` 先执行析构再卸载 DSO，标记 `T` | **PASS**（6.9 修复前为 SIGSEGV 11 红证） |
| `exit.tls_dtor_registered_in_fini` | DSO fini/destructor 中新注册 TLS 析构；延迟 unmap 批处理在 fini 后、unmap 前执行且恰好一次 | **PASS**（`weft_unload` 路径，6.9 final 交集新增） |
| `exit.multithread_cleanup_race` | 线程 A 慢 atexit 回调写 `S`/`E`（ack 确定同步），线程 B 在清理开始后调用 `exit(42)`；要求标记完整 `SE`、退出码 42 | **PASS**（6.9 修复前 marker 仅 `S` 红证） |
| `exit.multithread_atexit_register` | 8 线程各注册 16 次，混合 per-ELF `atexit` 与 NULL-owner `__cxa_atexit`，随后 `exit(42)`；128 个回调各执行一次 | **PASS**（并发注册 exact-once 护栏） |
| `exit.cxa_finalize_multithread` | 注册 per-ELF+context-wide 共 32 项后，8 线程 barrier 并发调用 `__cxa_finalize(NULL)`；32 个回调恰好一次 | **PASS**（gate 防重复护栏） |
| `exit.cxa_finalize_while_register` | 8 线程并发向 per-ELF/全局列表注册共 128 项，同时主线程执行 `__cxa_finalize(NULL)`，join 后再次 finalize；128 项恰好一次、无列表损坏 | **PASS**（列表同步/晚注册 drain 护栏） |
| `exit._exit_park` / `exit._Exit_park` | PARK 策略下 `_exit(43)`/`_Exit(44)` 仍立即终止、不写 atexit 标记 | **PASS** |
| `exit._exit_return_error` / `exit._Exit_return_error` | RETURN_ERROR 策略下 `_exit(45)`/`_Exit(46)` 仍立即终止、不写 atexit 标记 | **PASS** |
| `exit.return_error_no_cleanup` | RETURN_ERROR 下 `exit` 返回调用者并写 `R`，已注册 `atexit` 回调不执行（不得出现 `X`） | **PASS** |

### 7.3 6.9 实现记录与交接

- **`third_party/box64/src/tools/cleanup.c`**：
  - per-ELF `h->cleanups`、全局 `my_context->cleanups`、quick cleanup 与每线程
    cleanup 表统一由 `cleanup_mutex` 保护；逐项在锁内弹出，回调在锁外执行；
    列表清空时释放存储并清零 `clean_cap`；`CallAllCleanup` 不再无锁读取
    `h->clean_sz`。
  - `CallAllCleanup` 使用进程级 gate mutex/cond：仅一个线程执行清理并释放
    gate 后广播；其它并发线程等待在途清理完成后返回，不再提前触发宿主
    `exit()` 截断；同线程在回调内重入 `CallAllCleanup`/`__cxa_finalize(NULL)`
    通过 `_Thread_local cleanup_gate_owned` 直接返回，避免自等死锁与重复弹出。
    atfork child 复位 cleanup 锁、gate mutex/cond/busy 与 owner 标记。
  - cleanup 相关 helper：`CallThreadCleanupForElfBudget` 在锁内按 LIFO 逐项
    弹出并最多执行 `max_exec` 条，锁外执行回调；`CallThreadCleanupForElf`
    使用 4096 条预算，仍有 pending 时打印诊断并 `CallThreadCleanupDiscardForElf`
    丢弃残余目标项；空表释放并清零 `clean_cap`。回调统一经
    `weft_run_guest_cleanup_cb`（quick cleanup 经 `weft_run_guest_quick_cleanup_cb`）
    在调用前释放、调用后恢复本线程递归 lib-loader 锁，`cleanup_mutex` 始终
    锁外；`CallQuickCleanup` 修复为按 quick-exit 两参数回调签名
    （`arg=2`、`status`）经 `RunFunctionWithEmu` 调用，不再丢传 status。线程
    cleanup 列表的 pending/discard 查询
    通过受 `cleanup_mutex` 保护的 helper
    （`CallThreadCleanupHasPending`/`CallThreadCleanupHasPendingForElf`/
    `CallThreadCleanupDiscard`/`CallThreadCleanupDiscardForElf`）；线程 cleanup
    列表每次变化在释放 `cleanup_mutex` 后调用
    `weft_thread_notify_cleanup_change` 通知线程注册表 condvar。所有
    `cleanups`/`clean_sz`/`clean_cap` 访问均在 `cleanup_mutex` 内。
- **`third_party/box64/src/librarian/library.c`、`librarian.c` 与 `RunElfFini`**：
  - 线程局部 deferred ELF 批处理拆分清理与 unmap：递归链内
    `weft_run_deferred_elf_cleanup(emu,0)` 先执行 pending TLS 析构但不 unmap
    （全部 FiniLibrary/RunElfFini/`.fini_array`/`.fini` 期间保持所有目标 ELF
    映射；`RunElfFini` wrapper 回调前释放/回调后恢复 lib-loader 递归锁；wrapped
    fini 前同样仅 TLS 清理），顶层 `weft_flush_deferred_elfs`（`final_unmap=1`）
    在全部 fini 完成后以单次 4096 项/最多 64 轮预算执行剩余
    `CallThreadCleanupForElfBudget` 处理本 ELF/同批/依赖链互相补注册的当前线程
    TLS 析构并统一 `FreeElfHeader` unmap；次数上限是异常/恶意自注册保护而非常态
    语义，超限打印明确诊断并安全丢弃残余目标项（不遗留指向已 unmap 的 cleanup）。
    dep→main 反向注册回归（B fini 注册位于 A 的 TLS 析构，A 执行时仍 mapped、
    恰好一次）。`Free1Library` 在任何 fini/TLS 回调前保存稳定 `lib` + `dlopen_idx`
    并清空调用方 `*the_lib` 槽位，`RemoveDlopen` 按稳定 idx 清 `dllibs[idx]`；
    A（NEEDED libc.so.6）fini 内重入 `dlopen` B（无 libc）触发 `dllibs` realloc
    且预开无关 C 后 A/B/C handle/dllib/B stub/close/reopen 正常，A 关闭及其
    libc/libdl 依赖 teardown 不关闭其它存活 handle，B/C 存活且 stub 可调用
    （`loader.realloc_fini_reentry`）。deferred flush 若
    `emu==NULL` 先尝试 `thread_get_emu_no_create`/`thread_get_emu`，仍无 emu
    输出错误级诊断（`LOG_NONE`/`Error:`）而非静默跳过。覆盖公共 `weft_dlclose`、
    `weft_unload`/`closeAllDLOpened` 与依赖递归；非最终关闭/NODELETE/gnu-unique
    不提前析构。
  - `library.c`/`librarian.c` 在最终卸载批释放 lib-loader 锁执行 fini/TLS
    回调前标记 `unloading`：同路径 `my_dlopen`/public `weft_dlopen`/
    `AddNeededLib` fail-closed 返回 `NULL`，不修改 dllib count/refcount、不
    返回将卸载 handle、不加载第二份映射；`my_dlsym`（局部/全局/递归）与
    `GetAnySymbolStartEnd`/`GetSymTabStartEnd` 跳过 unloading ELF；无关
    handle/路径仍可用；失败回滚清理 unloading 标记，卸载完成后同路径可重新
    `dlopen` 新映射。
- **`third_party/box64/src/wrapped/wrappedlibdl.c` 与 `src/elfs/elfloader.c`**：
  - `weft_dlclose_final_targets`（兼容入口 `weft_dlclose_final_elfs`）改为动态数组
    （libs/refs/done/output 无固定 64/128 上限），按 box64 引用计数递归模拟
    `DT_NEEDED` 依赖，返回最终卸载目标（ELF 集合与 wrapped library 集合）；返回 0 成功/
    -1 invalid handle/-2 ENOMEM；65 层依赖链真实回归覆盖旧上限；测试专用
    `WEFT_TEST_FORCE_OOM_DLCLOSE_FINAL_ELFS=1` 仅用于 NOMEM fail-closed 回归，
    不改变生产行为。wrapped-only 最终关闭不再因无 ELF 走 `nelfs==0` 旁路，
    而是进入 quiesce/commit/unloading/root gate/range；`library.c` wrapped
    `w.refcnt` 初始值修为 0（与 AddNeededLib 所属引用计数对齐），最后 close
    真正释放 wrapper/bridge，普通非最终 close 正常减引用；wrapped libc 不再
    永久驻留/跳过 `WrappedLib_FinishFini`：`CUSTOM_FINI` 仅 `freeMy()`，
    `_fini` 继续释放 host dlopen handle/alt/needed/bridge（host libc 系统库
    映射由宿主保留与 wrapper 资源释放区分；`loader.wrapped_resource_cycle` 50
    轮 `libguest_wrapped_libc.so` open/close rwxp lines/bytes 不增长，dynarec=0
    差值 0，r8 差值区分 dynarec 代码缓存与 bridge 泄漏）；wrapped libdl（64/32
    位）移除 `CUSTOM_FINI closeAllDLOpened()`，普通依赖卸载 wrapped libdl 不关闭
    其它存活 handle，仅 engine/context teardown 的 `weft_engine_cleanup` 显式
    `closeAllDLOpened` 提交点关闭全部 handles；`Free1Library` 在
    释放依赖/wrapped bridge 前以 `weft_run_deferred_elf_cleanup(emu,0)` 仅执行
    fini 注册 TLS 析构（不 unmap，顶层统一 `FreeElfHeader`），wrapped fini 回调
    释放 lib-loader 锁执行且保持 wrapped 在 maps 至 `FreeBridge` 完成；
    `weft_address_in_unloading_elf`/`weft_any_unloading_elf` 同时识别 unloading
    wrapped bridge，preflight final close 在 stub 失效前以
    `weft_unloading_track_libs(engine,&token)` 安装唯一单调 token/owner 绑定的独立 commit 生命周期 bridge ranges 快照（`clear_owned`/`owned_by` 仅匹配/清自己 snapshot，旧无条件 clear 移除；安装与 reservation handle 归属校验在 `lifecycle_lock` 原子完成）
    （不依赖 maplib/local_maplib 或 per-library 标记），分配失败返回 NOMEM/清理
    preflight reservation/不提前 tombstone handle/stub/不卸载且重试成功
    （`WEFT_TEST_FORCE_OOM_UNLOADING_TRACK=1` 仅测试注入，
    `loader.unloading_snapshot_oom`）；commit/rollback 在同一 `lifecycle_lock` 内先清
    `dlclose_committing`/reservation/rollback 状态，再释放所属 snapshot，最后 broadcast（`dlclose_commit_epoch` 在进入 commit/rollback commit 时单调递增，不在清理时清零）（所有 early-return/failure 仅 owner 原子清理匹配 token/handle 的 snapshot，不锁外全局 clear），
    `CANCEL_DLCLOSE` 仅 owner 实际清除本线程 `dlclose_reserved` preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL 完全不触碰 snapshot；`CANCEL_UNLOAD` 不触碰 commit snapshot；rollback 独立 `rollback_reserved`/committing 期间幂等 CANCEL 不清 post-FreeBridge/post-map-remove 保护快照；`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入放大清理后交错窗口；unit cancel snapshot window/cancel_owner_race 与扩展 wrapped window/`loader.snapshot_owner_isolation` 回归）；map 移除/FreeBridge 后至 commit 清理前
    `weft_address_in_unloading_elf`/FIND_OWNER 仍按该 commit snapshot 拒绝旧
    bridge 地址，失败/完成清理后同路径 reload 得到新 bridge 正常（`WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS` 仅测试注入
    post-FreeBridge/post-map-remove 窗口；unit wrapped unloading window 含 reload
    回归）；system/callback/hostfunc bridge 保持 ownerless 不当 wrapped 目标；
    释放 bridge 前保守等待其它线程全部非豁免 active call/callback 与 quiescent（仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及同步 direct callback（且不在嵌套 callback 中）豁免（不传播线程局部标志，嵌套 call/callback 非豁免），溢出/未知回退全量等待；不按 entry 地址筛目标），超时 `WEFT_ERR_BUSY` 保留可重试
    （`loader.wrapped_quiesce` 及旧 probe 回归）。
  - path alias 身份规则：强身份 `P:`(canonical realpath)/`W:`(wrapped library
    name)，弱别名 `S:`(ELF DT_SONAME 或无 slash bare soname/basename；
    `dl_elf.c::weft_loader_elf_soname`)/`R:`(fallback 展开 request key)，handle/
    pending 保存合并，覆盖显式 `library_paths`/默认搜索/$ORIGIN/${ORIGIN}/symlink/
    相对路径/../soname；双方均有强身份只比较强身份，弱别名不单独导致跨库冲突
    （不同目录同 basename/SONAME 独立库可并存且无关 close 返回 OK，
    `loader.path_alias_independent` 覆盖同 base 同 soname、异 base 同 soname、同
    base 异 soname）；仅一方有强身份时允许 `S:` 匹配已加载库（未解析 bare soname
    无 canonical 仍保持 full path+DT_SONAME 同库排斥）；双方均无强身份时只比较
    `R:`（未解析绝对路径不跨目录按 basename 误配）；closing handle 匹配别名
    open 返回 NULL，pending alias open 期间 close 返回 BUSY 不提前 last_ref
    注销/tombstone stub（`loader.path_alias_close_busy` 覆盖 full+soname/libpaths/
    symlink/相对/..）；engine active/fini/TLS frame 对 reserved/committing handle
    同库别名 dlopen fail-closed。
  - rollback 新增内部 `WEFT_ENGINE_DI_ROLLBACK_PREPARE`（`0x57454608`，不增
    公开导出），public rollback 先 prepare 建立独立 rollback reservation，再
    查询 `DLCLOSE_RANGES` 使 global/pseudo stub 失效，最后提交
    `ROLLBACK_DLOPEN`；实际 final 卸载前仅等待其它线程非豁免 active call/callback/untracked frame（扣除当前线程自身 non-exempt active callback 与自身 overflow/untracked call frame 并跳过自身 tracked frame；仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及同步 direct callback 豁免，不传播线程局部标志，嵌套 call/callback 非豁免；其它线程溢出/未知回退全量等待，2000ms 超时 BUSY；`loader.rollback_callback`）、
    标记 unloading ELF/wrapped lib、走 commit epoch/unloading 清理，不修改外层
    reservation/commit 状态；与外部 close reservation/commit/unload 串行等待/
    协调；same-handle 外部 close reservation 仅非 final rollback、不触碰外层
    状态；mock engine 兼容原回滚（`loader.rollback_shared_dependency` 验证
    IFUNC fixup 失败递归卸载共享依赖并失效旧 global stub）。
  - `elfloader.c` 加载时扫描动态符号表识别 `STB_GNU_UNIQUE` 设置
    `h->gnuunique=1`；GNU_UNIQUE DSO 视为非最终卸载，公共 dlclose 不提前
    执行/不移除 TLS 析构且 DSO 保持映射，最终 engine cleanup 才执行恰好一次，
    真实 `@gnu_unique_object` fixture 覆盖。
  - `weft_find_owner_handle_for_addr_ex`/`WEFT_ENGINE_DI_FIND_OWNER`（`0x57454605`，
    不新增公开导出）区分 unloading（`-2`/BUSY 错误）、未映射/不可读地址
    （`-3` NOT_FOUND，不当 host/main）、guest ELF 或 wrapped library bridge 无
    存活 owner（`-4` NOT_FOUND）、合法 ownerless `NULL`（box64 system/callback/
    hostfunc bridge；host 符号先 `dladdr`，其余 hostdata 以 `/proc/self/maps`
    检查真实映射及 `r` 可读权限，支持 `weft_load` 后新增 mmap/大块 malloc，
    未映射/PROT_NONE 返回 `-3` NOT_FOUND；边界为真实映射/可读性检查而非任意
    解引用/生命周期保证，`loader.hostdata_runtime`）、
    实际 owner handle（guest ELF/wrapped bridge）；`weft_loader_resolve_entry_owner`
    传递明确错误。wrapped library bridge 经 `BridgeContainsAddress` 匹配归属其
    owner handle（含依赖）；`isBridgeAddress` 的 system/callback/hostfunc
    bridge 返回 ownerless；hostfunc bridge 的 `RTLD_DEFAULT`/伪句柄 stub 均可
    创建/调用（`threads.hostfunc_global_and_pseudo_stub`/`loader.global_hostfunc_pseudo`）。
    全局/伪句柄 stub 创建经 owner claim（`weft_loader_handle_claim_resolved`）→
    claim 下重验证 entry 归属/未卸载→原子发布→释放 claim；并发 final dlclose
    先 closing 则 claim 失败不发布，claim 先则 dlclose BUSY 不 tombstone/unmap；
    已卸载/unloading/未映射不可读 entry 不创建 stub（`threads.global_owner_race`
    120 轮）。三类 lookup 缓存键隔离：显式 handle stub 与伪句柄 stub 随对应
    handle 最后引用关闭 tombstone（旧伪句柄 guest/host stub 安全返回 0），
    `RTLD_DEFAULT` 全局 stub 不随首个 handle/伪句柄关闭失效。
  - 内部 `WEFT_ENGINE_DI_DLCLOSE_RANGES`（`0x57454606`，不增加公开导出，保持
    16/13）经 `weft_dlclose_final_ranges` 返回本次 final dlclose 实际卸载 ELF 的
    `(base,size)` 与 wrapped library bridge brick 区间（`BridgeCollectRanges`）；
    `signature_api` 按区间 tombstone 对应 global/pseudo stub；公共
    `weft_dlclose` 在 preflight 成功后、engine commit 前查询并失效对应
    global/pseudo stub；任何首次/后续查询非 OK（含 NOMEM/INVALID/NOT_READY）、
    第二次 `count>capacity` 或分配失败均保守 tombstone 全部 global/pseudo stub
    （不截断部分失效），`WEFT_TEST_FORCE_OOM_DLCLOSE_RANGES=1`/
    `WEFT_TEST_FORCE_DLCLOSE_RANGES_MISMATCH=1` 仅测试注入。共享依赖多 owner
    回归 `loader.global_stub_shared_dependency`（关闭 B 后旧全局 stub 仍返回 41，
    关闭 A 最终卸载 D 后旧 stub 安全失效无 SIGSEGV）；ownerless hostfunc 全局
    stub 不在任何 range 内、伪句柄/普通 handle 关闭后仍有效
    （`loader.global_hostfunc_pseudo`）；range fail-closed 回归
    `loader.dlclose_ranges_oom` 覆盖 NOMEM 与 capacity 增长全失效（close 成功、
    global+显式 A 失效、无关 B 显式 stub 仍返回 41）。
- **`third_party/box64/libweft/weft_engine.c`**：
  - `weft_engine_dlclose` 对最终目标集合（ELF+wrapped library，`weft_dlclose_
    final_targets`）计算任何负返回 fail-closed
    （不调用 `my_dlclose`，映射 `WEFT_ERR_INVALID`/`WEFT_ERR_NOMEM`）；wrapped-
    only 最终关闭同走 quiesce/commit/unloading/root gate/range，wrapped 初始
    `refcnt=0` 使最后 close 真正释放 wrapper/bridge，bridge unloading 拒绝新
    root 调用；最终
    卸载目标非空时用 frame/owner-aware reservation 与**保守全量 active-call
    等待**：等待其它线程全部非豁免 active guest call / nested frame / active
    callback；仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及其同步
    direct callback（且不在嵌套 callback 中）豁免（内部 `CALL_FIXUP 0x57454609`，
    不增公开导出/保持 16/13；不传播线程局部标志，嵌套 weft_engine_call/callback/
    guest call 内 callback 非豁免）；固定 128 项 OOM-free tracked entry 仅记录 tid/exempt，
    溢出 `untracked_calls>0` 或未知 active call 保守回退全量等待；不按 entry
    地址筛选目标库（跨 ELF 间接调用无法由 entry 证明无关，`loader.active_indirect`）；
    无关 pending-open resolver close 仍快速 OK。只阻断新 root/其它线程新调用，
    已进入 active call/callback、fini/TLS cleanup 回调及同线程嵌套
    `weft_engine_call`/host callback 允许完成，等待在途帧归零后提交；从 root
    active 帧自身发起清理直接 BUSY。`PREFLIGHT_DLCLOSE`（`0x57454602`）仅
    短暂持 `e->op_lock` 设置 reservation（记录所属线程防误用/误取消），保守
    等待其它线程非豁免 call/callback/quiescent（仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 帧及同步 direct callback 豁免（不传播线程局部标志，嵌套 call/callback 非豁免），溢出/未知
    回退全量等待）完全在 `op_lock` 外执行，等待后重新持锁
    校验 handle/重算最终目标（ELF+wrapped library）集合；仅非 committing 且 owner 提前返回可清理，
    进入 committing 后 `release_dlclose_reservation` 拒绝清理、所有 early
    return/重入不触碰外层 reservation；`dlclose_committing_handle` 提交期间
    同句柄重入 `weft_engine_dlclose` 立即返回 BUSY 不触碰外层 reservation/
    committing 状态；提交完成是唯一原子清理点。`other_reservation`/
    `was_committing` 检查先于非最终分支（`nlibs==0 && nelfs==0`）及释放自身
    reservation/解锁/`my_dlclose`：外部 reservation/commit 期间（包括递归 fini
    内关闭外层目标、非最终依赖或 wrapped-only handle）返回 BUSY、不调用
    `my_dlclose`/不消耗引用/不触碰外层状态，外层完成后可重试（扩展
    `threads.committing_nonfinal_busy_retry` 验证 B 引用不消耗且仍可调用）；
    `PREFLIGHT_DLCLOSE` 对非最终关闭也设置短期 reservation，自身 preflight 后
    并发 owner dlopen 使目标集变 0 的合法路径释放自身 reservation 并完成；
    public `weft_dlopen` 以强身份 `P:`/`W:` 与弱别名 `S:`/`R:` 规则互斥同库 open/close（双方均有强身份只比较强身份，不同目录同 basename/SONAME 独立库不冲突，`loader.path_alias_independent`；仅一方有强身份可按 `S:` 匹配未解析 bare soname；双方无强身份只按 `R:`；同库 full+soname 仍 BUSY，`loader.path_alias_close_busy`），active/
    fini/TLS frame 对 reserved/committing handle 同库别名 dlopen 也 fail-closed；
    IFUNC/注册失败时 public rollback 先 `ROLLBACK_PREPARE`（`0x57454608`，非公开
    导出）建立独立 rollback reservation，再查询 `DLCLOSE_RANGES` 失效 global/
    pseudo stub，最后提交 `ROLLBACK_DLOPEN`（`0x57454607`）；实际 final 回滚
    仅等待其它线程非豁免 active call/callback/untracked frame（扣除当前线程自身 non-exempt active callback 与自身 overflow/untracked call frame 并跳过自身 tracked frame；仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及同步 direct callback 豁免，不传播线程局部标志，嵌套 call/callback 非豁免；其它线程溢出/未知回退全量等待，2000ms 超时 BUSY；`loader.rollback_callback`）、标记 unloading ELF/wrapped lib、走
    commit epoch/unloading 清理且不改外层 reservation/commit，与外部 close/
    commit/unload 串行协调，same-handle 外部 close reservation 仅非 final；
    mock engine 兼容原回滚，rollback 失败显式上报不静默泄漏，修复旧并发 probe
    泄漏/destructor 时机。非最终关闭与冲突 BUSY 在 stub
    失效前判定，另一 handle
    非最终 close 在 committing 返回 BUSY 且 stub 可用/可重试；stub tombstone
    与 engine commit 原子、无二次 BUSY；`weft_engine_call` 基于
    `dlclose_commit_epoch` 与每次 entry 所属 ELF 或 wrapped bridge unloading
    状态独立门禁（不依赖 reservation 存在），拒绝进入目标卸载 ELF/wrapped
    bridge、允许其它存活 handle stub；`weft_address_in_unloading_elf`/
    `weft_any_unloading_elf` 同时识别 unloading ELF 与 wrapped bridge；
    final dlclose preflight/wait 阶段拒绝非 active-frame 无关 root
    `weft_engine_dlopen`/`dlsym`（仅 reservation owner 线程可同 reservation
    handle 路径 dlopen 触发引用变化重算，非 owner 同路径/root dlopen fail-closed
    不改 dllib count/refcount；active/fini/TLS frame 放行；`threads.dlclose_unrelated_dlopen_gated`），
    commit 阶段不再等待无关活动并允许其它存活 handle dlsym/dlopen；非最终
    `my_dlclose` 在 `op_lock` 外 `weft_teardown_depth` frame 内执行防同线程
    回调重入死锁，意外 final 仍受 unloading 标记/root gate 保护。执行当前线程
    `CallThreadCleanupForElf`/fini/TLS 回调前临时释放 `op_lock` 与递归
    lib-loader 锁（`librarian.c` depth release/reacquire；`cleanup.c`/
    `RunElfFini` wrapper；`cleanup_mutex` 始终锁外），其它线程可对其它
    handle 正常 `dlsym`/`dlopen`，目标 handle 由 reservation/closing/
    committing 保护。`WEFT_ENGINE_DI_CANCEL_DLCLOSE`（`0x57454603`）仅 owner
    线程、非 committing、匹配 handle 可取消，无 reservation 幂等 OK，非 owner
    返回 BUSY 且保留 owner reservation；仅 owner 实际清除本线程 `dlclose_reserved`
    preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle
    与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL/
    `CANCEL_UNLOAD` 不触碰 commit snapshot，rollback 独立 committing 期间不清
    post-FreeBridge 保护快照，`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入，
    unit cancel_owner_race/扩展 wrapped window/`loader.snapshot_owner_isolation`
    回归）；非最终关闭不等待 active call、不执行
    析构。提交时标记目标卸载批 `unloading` 并隔离同路径 dlopen/符号查找、失败
    回滚清理标记，见上文 library/librarian 与 wrappedlibdl 记录；`emu==NULL`
    的 deferred flush 诊断改为 `LOG_NONE` 错误级。
  - `weft_engine_cleanup` 成功路径：阻断新 root 调用但暂保留 initialized 让
    在途帧完成嵌套调用 → 等待其它线程 active guest calls/callbacks（root
    active 帧自身清理直接 BUSY）→ 其它线程/guest worker/在途
    `emuthread_destroy`/其它线程 pending TLS cleanup → `weft_teardown_depth++`
    下当前线程 `CallThreadCleanup` → `CallAllCleanup` → 再次 drain 当前线程
    （fini/TLS/host callback 与同线程嵌套调用合法）→ 再次确认 active frames
    归零 → `closeAllDLOpened`（其递归 fini 链内仅执行 deferred TLS drain 不
    unmap，顶层统一 `FreeElfHeader` unmap）→ `weft_thread_context_end` → `thread_set_emu(NULL)` →
    `weft_teardown_depth--`；已移除的 TLS 项不会重复执行。
  - 超时/BUSY 安全中止：`weft_thread_wait_quiescent`/`detach_nodes`/
    `weft_engine_wait_active_calls` 在直接 cleanup 等待超时不释放/摘除
    emu/et/cleanup/node、不关闭 DSO/不释放 context；`weft_thread_detach_nodes`
    移除 `box_malloc` 改为固定 32 项栈上批量+循环，无分配失败点，reserved
    unload 提交阶段无 OOM/不可失败（`threads.unload_commit_many_threads` 40
    线程 >32 批验证 unload 成功/reload 成功无泄漏）；**直接 engine cleanup**
    （无 unload reservation）公开 `void` ABI 不变（导出仍 13/16），内部超时
    回滚 `initialized`/`callback_shutting_down`/`unload_reserved`、取消
    retiring、保留 context/DSO/emu/cleanup 并允许重试（不再由公共 unload 通过
    dlerror 字符串检测）；**公共 `weft_unload`** 通过 `0x57454601` 记录 owner
    线程，reservation 保持到 cleanup 提交，`unload_reserved`/
    `callback_shutting_down` 窗口拒绝非 active-frame 新 root direct engine
    `dlopen`/`dlsym`，允许 active call/fini/TLS frame/嵌套调用与 teardown 自身
    engine dlclose 的 guest fini；cleanup 不可逆阶段对已门禁 active frames/
    guest workers 无界等待、无 OOM/不可失败提交、不再 late BUSY/半失败；
    `WEFT_ENGINE_DI_CANCEL_UNLOAD`（`0x57454604`）仅 owner 且非
    `callback_shutting_down` cleanup commit 相位可取消（无 reservation 幂等
    OK），非 owner 返回 BUSY 且保留 unload reservation/retiring；
    `context.c`/`core_release_storage` 不再 cleanup 后读已释放 engine
    dlerror、不忽略最终 cleanup 失败、不泄漏 core log/paths、不留 live
    engine+dead ctx；`weft_engine_dlclose` preflight/等待失败返回
    `WEFT_ERR_BUSY` 不调用 `my_dlclose`；内部 preflight
    `weft_engine_dlinfo` request `0x57454601`（unload preflight，记录 owner）/
    `0x57454602`（dlclose preflight）/`0x57454603`（cancel dlclose，仅 owner
    非 committing/匹配 handle）/`0x57454604`（cancel unload，仅 owner 非
    cleanup commit）/`0x57454605`（FIND_OWNER，明确 unloading/unmapped-不可读/
    no owner/ownerless host-bridge-hostdata-main-host/实际 owner）/
    `0x57454606`（DLCLOSE_RANGES，返回本次最终卸载 ELF 地址区间与 wrapped
    bridge brick 区间用于 global/pseudo stub 失效；查询失败/容量增长/分配失败
    保守全失效）/`0x57454607`（ROLLBACK_DLOPEN，提交 public dlopen 失败回滚）
    /`0x57454608`（ROLLBACK_PREPARE，建立独立 rollback reservation 并与外部
    close/unload 串行协调）不改公开导出（保持 16/13）。rollback 实际 final
    卸载仅等待其它线程非豁免 active call/callback/untracked frame（扣除当前线程自身 non-exempt active callback 与自身 overflow/untracked call frame 并跳过自身 tracked frame；仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及同步 direct callback 豁免，不传播线程局部标志，嵌套 call/callback 非豁免；其它线程溢出/未知回退全量等待，2000ms 超时 BUSY；`loader.rollback_callback`）、标记 unloading ELF/wrapped lib、
    走 commit epoch/unloading 清理且不修改外层 reservation/commit 状态；wrapped
    libc 正常 `WrappedLib_FinishFini` 释放 host dlopen/alt/needed/bridge，不再
    永久驻留（host libc 系统库映射由宿主保留，`loader.wrapped_resource_cycle`）；
    wrapped-only 最终关闭经 `final_targets` 纳入 quiesce/commit/unloading/root
    gate/range，wrapped 初始 `refcnt=0` 使最后 close 真正释放 wrapper/bridge，
    普通非最终 close 正常；preflight 在 stub 失效前以 `weft_unloading_track_libs(engine,&token)`
    安装唯一单调 token/owner 绑定的独立 commit 生命周期 bridge ranges 快照
    （`clear_owned`/`owned_by` 仅匹配/清自己 snapshot，旧无条件 clear 移除；安装与
    reservation handle 归属校验在 `lifecycle_lock` 原子完成；不依赖
    maplib/local_maplib 或 per-library 标记），分配失败返回 NOMEM/清理 reservation/不提前 tombstone
    handle/stub/不卸载且重试成功（`WEFT_TEST_FORCE_OOM_UNLOADING_TRACK=1` 仅测试
    注入，`loader.unloading_snapshot_oom`）；commit/rollback 在同一 `lifecycle_lock` 内先清
    `dlclose_committing`/reservation/rollback 状态，再释放所属 snapshot，最后 broadcast（`dlclose_commit_epoch` 在进入 commit/rollback commit 时单调递增，不在清理时清零）（所有 early-return/failure 仅 owner 原子清理匹配 token/handle 的 snapshot，不锁外全局 clear），
    `CANCEL_DLCLOSE` 仅 owner 实际清除本线程 `dlclose_reserved` preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL 完全不触碰 snapshot；`CANCEL_UNLOAD` 不触碰 commit snapshot；rollback 独立 `rollback_reserved`/committing 期间幂等 CANCEL 不清 post-FreeBridge/post-map-remove 保护快照；`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入放大清理后交错窗口；unit cancel snapshot window/cancel_owner_race 与扩展 wrapped window/`loader.snapshot_owner_isolation` 回归）；map 移除/FreeBridge 后至 commit 清理前
    FIND_OWNER/root call 仍按该 commit snapshot 拒绝旧地址，失败/完成清理后
    reload 得新 bridge 正常（`WEFT_TEST_WRAPPED_POST_FREE_DELAY_MS` 仅测试注入
    post-FreeBridge/post-map-remove 窗口；unit wrapped unloading window 含 reload
    回归）；
    system/callback/hostfunc bridge ownerless 不变。
- **`third_party/box64/src/wrapped/wrappedlibc.c`**：`my_exit` 保持
  `WEFT_EXIT_LINUX` 调用 `CallAllCleanup` 后宿主 `exit`；多线程 `exit` 由上述
  gate 等待保证不截断。`CUSTOM_FINI` 移除提前 `return`，仅保留 `freeMy()`
  并由 `wrappedlib_init` `_fini` 继续 `WrappedLib_FinishFini` 释放 host dlopen
  handle/altprefix/altmy/needed/bridge；host libc 系统库映射由宿主进程保留但
  wrapper 自有资源随最后 close 正常释放（`loader.wrapped_resource_cycle`）。`my__exit` 与 native `_Exit` 在三种策略下保持直接终止
  且不清理；PARK/RETURN_ERROR 语义与第 3.4/3.5/3.6 节一致。
- **公共层恢复语义**：`weft_dlclose` preflight 任意非 `WEFT_OK`
  （BUSY/INVALID/ENOMEM）均恢复 `rec->closing=0`、不 tombstone stub、不破坏
  handle，handle/DSO 仍可用可重试；preflight 成功→按 `DLCLOSE_RANGES` 失效
  global/pseudo stub（含 wrapped bridge brick 区间；任何查询失败/第二次
  count>capacity/分配失败保守全部 global/pseudo 失效，测试注入仅回归）与
  显式/伪句柄 handle tombstone（对应 handle last_ref）→my_dlclose 为同一
  提交窗口。三类 lookup（显式 handle / RTLD_DEFAULT 全局 / 伪句柄）缓存键
  隔离；hostfunc ownerless 的 RTLD_DEFAULT 全局 stub 不随伪句柄/普通 handle
  关闭失效，旧伪句柄 guest/host stub 关闭后安全返回 0。
  `weft_dlclose` 的 `PREFLIGHT_DLCLOSE` 仅短暂持 `op_lock` 设置 reservation
  （记录所属线程），保守等待其它线程全部非豁免 active call/callback/quiescent
  （仅 ROLLBACK/OPEN `CALL_FIXUP` 直接 resolver 调用帧及同步 direct callback
  （且不在嵌套 callback 中）豁免，内部 `CALL_FIXUP 0x57454609`，不增公开导出；
  不传播线程局部标志，嵌套 call/callback 非豁免；128 项 tracked entry 仅记
  tid/exempt，溢出/未知回退全量等待；不按 entry 地址筛目标）在 `op_lock` 外，等待
  后重算最终目标（ELF+wrapped library）集合；仅非 committing 且 owner 提前
  返回可清理，进入
  committing 后 `release_dlclose_reservation` 拒绝清理、early return/重入不
  触碰外层状态，提交完成唯一原子清理；`dlclose_committing_handle` 提交期间
  同句柄重入 dlclose 返回 BUSY 不触碰外层状态；`other_reservation`/
  `was_committing` 检查先于非最终分支（`nlibs==0 && nelfs==0`）及释放自身
  reservation/解锁/`my_dlclose`，外部 reservation/commit 期间（包括递归 fini
  内关闭外层目标、非最终依赖或 wrapped-only handle）返回 BUSY、不调用
  `my_dlclose`/不消耗引用/不触碰外层状态，外层完成后可重试；
  `PREFLIGHT_DLCLOSE` 对非最终关闭也设置短期 reservation（自身 preflight 后
  并发 owner dlopen 使目标集变 0 合法释放自身 reservation 并完成）；public
  `weft_dlopen` 以强身份 `P:`/`W:` 与弱别名 `S:`/`R:` 规则互斥同库 open/close（双方均有强身份只比较强身份，不同目录同 basename/SONAME 独立库不冲突，`loader.path_alias_independent`；仅一方有强身份可按 `S:` 匹配未解析 bare soname；双方无强身份只按 `R:`；同库 full+soname 仍 BUSY，`loader.path_alias_close_busy`）（pending alias open
  时 close BUSY 不提前 last_ref/tombstone；active/fini/TLS frame 同库别名
  reserved/committing open fail-closed），IFUNC/注册失败经 `ROLLBACK_PREPARE`
  （`0x57454608`，非公开导出）→ `DLCLOSE_RANGES` 失效 global/pseudo stub →
  `ROLLBACK_DLOPEN`（`0x57454607`）提交，实际 final 回滚仅等待其它线程非豁免 active call/callback/untracked frame（扣除自身 non-exempt callback 与 overflow/untracked call frame；`loader.rollback_callback`）/标记 unloading/
  走 commit epoch 且不触碰外层状态，失败显式上报（修旧并发 probe 泄漏/
  destructor 时机；`loader.path_alias_close_busy`/`loader.path_alias_independent`/
  `loader.realloc_fini_reentry`/`loader.rollback_shared_dependency`）；非最终关闭
  与冲突 BUSY 在 stub 失效前判定，另一 handle 非最终 close 在
  committing 返回 BUSY 且 stub 可重试；`CANCEL_DLCLOSE` 仅 owner/非
  committing/匹配 handle 可取消，无 reservation 幂等 OK，非 owner 返回 BUSY
  保留 owner reservation；仅 owner 实际清除本线程 `dlclose_reserved` preflight
  reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token
  匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL/`CANCEL_UNLOAD`
  不触碰 commit snapshot；rollback 独立 committing 期间不清 post-FreeBridge
  保护快照，`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入，unit cancel_owner_race/
  扩展 wrapped window/`loader.snapshot_owner_isolation` 回归）；preflight/wait 阶段拒绝非 active-frame 无关 root
  engine `dlopen`/`dlsym`（仅 reservation owner 线程可同 reservation handle
  路径 dlopen 触发引用变化重算，非 owner 同路径/root dlopen fail-closed 不改
  dllib count/refcount/active/fini/TLS frame 放行；`threads.dlclose_unrelated_dlopen_gated`），
  commit 阶段允许其它存活 handle 操作；`weft_engine_call` 基于
  `dlclose_commit_epoch` 与每次 entry 所属 ELF/wrapped bridge unloading 状态
  独立门禁（不依赖 reservation 存在）；非最终
  `my_dlclose` 在 `op_lock` 外 teardown frame 内执行防同线程回调重入死锁；
  wrapped-only 最终关闭走同一 quiesce/commit/unloading/root gate/range，
  wrapped 初始 `refcnt=0` 最后 close 真正释放 wrapper/bridge（wrapped libc 正常
  `WrappedLib_FinishFini` 释放 host dlopen/alt/needed/bridge，不永久驻留，
  `loader.wrapped_resource_cycle`），preflight 在 stub 失效前以
  `weft_unloading_track_libs(engine,&token)` 安装唯一单调 token/owner 绑定的独立 commit 生命周期 bridge ranges 快照（`clear_owned`/`owned_by` 仅匹配/清自己 snapshot，旧无条件 clear 移除；安装与 reservation handle 归属校验在 `lifecycle_lock` 原子完成）（不依赖
  maplib/local_maplib 或 per-library 标记），分配失败返回 NOMEM/清理 reservation/
  不提前 tombstone handle/stub/不卸载且重试成功（`WEFT_TEST_FORCE_OOM_UNLOADING_TRACK=1`
  仅测试注入，`loader.unloading_snapshot_oom`）；commit/rollback 在同一 `lifecycle_lock` 内先清
  `dlclose_committing`/reservation/rollback 状态，再释放所属 snapshot，最后 broadcast（`dlclose_commit_epoch` 在进入 commit/rollback commit 时单调递增，不在清理时清零）（所有 early-return/failure 仅 owner 原子清理匹配 token/handle 的 snapshot，不锁外全局 clear），
  `CANCEL_DLCLOSE` 仅 owner 实际清除本线程 `dlclose_reserved` preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL 完全不触碰 snapshot；`CANCEL_UNLOAD` 不触碰 commit snapshot；rollback 独立 `rollback_reserved`/committing 期间幂等 CANCEL 不清 post-FreeBridge/post-map-remove 保护快照；`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入放大清理后交错窗口；unit cancel snapshot window/cancel_owner_race 与扩展 wrapped window/`loader.snapshot_owner_isolation` 回归）；map 移除/FreeBridge 后 FIND_OWNER/root call
  仍按该 commit snapshot fail-closed（unit wrapped unloading window），bridge
  unloading 拒绝新 root 调用，system/callback/hostfunc bridge ownerless 不变；
  wrapped libdl（64/32 位）移除 `CUSTOM_FINI closeAllDLOpened()`，普通依赖卸载
  不关闭其它存活 handles，仅 engine cleanup 显式提交点关闭全部 handles。
  `weft_unload` 在 `weft_runtime_ctx_teardown` 破坏性修改前执行
  `WEFT_ENGINE_DI_PREFLIGHT_UNLOAD`（`0x57454601`）记录 owner 线程并设置
  `unload_reserved=1`/retiring 并等待 active frames/workers/pending TLS
  cleanup；等待失败回滚 reservation/retiring 返回 BUSY，`context.c` 完整恢复
  LIVE/closing/in-progress，可重试；成功后 reservation 保持到 engine cleanup
  提交、`unload_reserved`/`callback_shutting_down` 拒绝非 active-frame 新 root
  direct engine `dlopen`/`dlsym`（允许在途帧/嵌套调用与 teardown 自身 dlclose
  的 guest fini），`weft_thread_detach_nodes` 固定 32 项栈批处理消除提交 OOM
  点，cleanup 不可逆阶段对已门禁对象无界等待、无 OOM/不可失败提交，不再
  late BUSY/半失败（`threads.unload_commit_many_threads`）；直接 engine
  cleanup 仍保留 bounded BUSY 回滚；cleanup 清理 `unload_reserved`/retiring/
  lifecycle；`WEFT_ENGINE_DI_CANCEL_UNLOAD`（`0x57454604`）仅 owner 且非
  `callback_shutting_down` cleanup commit 相位可取消（无 reservation 幂等 OK），
  非 owner 返回 BUSY 保留 reservation/retiring；`context.c`/
  `core_release_storage` 已移除 cleanup 后对已释放 engine 调用 `dlerror(e)` 的
  字符串检测与 late BUSY 半重置分支，不忽略最终 cleanup 失败、不泄漏 core
  log/paths、不留 live engine+dead ctx；preflight 任意非 `WEFT_OK` 完整回滚。
  `weft_dlsym_with_signature(w, NULL/RTLD_DEFAULT, ...)` 通过
  `WEFT_ENGINE_DI_FIND_OWNER`（`0x57454605`）与 `weft_find_owner_handle_for_addr_ex`
  明确区分 unloading/未映射不可读/无存活 owner/合法 ownerless host symbol
  （box64 system/callback/hostfunc bridge；host 符号先 `dladdr`，其余 hostdata
  以 `/proc/self/maps` 检查真实映射及 `r` 可读权限，支持 `weft_load` 后新增
  mmap/malloc，PROT_NONE/unmapped 返回 `-3` NOT_FOUND，边界为真实映射/可读性
  检查而非任意解引用/生命周期保证，`loader.hostdata_runtime`）/
  实际 owner（guest ELF/wrapped bridge），并在实际 owner claim 下重验证后原子
  发布（`threads.global_owner_race` 120 轮）；hostfunc ownerless 全局/伪句柄
  stub 行为由 `threads.hostfunc_global_and_pseudo_stub`/`loader.global_hostfunc_pseudo`
  覆盖。已发布 global/pseudo stub 按最终卸载 ELF 与 wrapped bridge brick 地址
  区间（`WEFT_ENGINE_DI_DLCLOSE_RANGES`，`0x57454606`，非公开导出）精确
  tombstone；任意查询失败（含 NOMEM/INVALID/NOT_READY）、第二次
  `count>capacity` 或分配失败保守全部 global/pseudo 失效
  （`loader.dlclose_ranges_oom`）；共享依赖多 owner 关闭非最终者不失效 D stub
  （`loader.global_stub_shared_dependency`），hostfunc 全局 stub 不在 range 内
  长期有效；显式 handle stub 与伪句柄 stub 仍按对应 handle last_ref 失效。
  loader teardown/fini 回调期间
  CLOSING 但 callback state 尚未销毁时，`weft_runtime_ctx_pin_callback`/
  `weft_runtime_call_enter_callback` 允许合法回调 pin，完全 unloaded/reloaded
  拒绝。`my___cxa_atexit`/`my_atexit` 归属规则保持不变（见第 6 节）。
- **`tests/stress/exit/stress_cleanup.c`**：2 个场景均已转绿：
  - `exit.stress.cleanup_race`：并发 `exit` 不截断慢 atexit cleanup（marker `SE`）；
  - `exit.stress.finalize_threads`：40 轮（`WEFT_STRESS_ITERS` 可调）混合
    per-ELF/全局并发注册与 `__cxa_finalize(NULL)` exact-once PASS。
  仅提供 `libweft.so` 无 `libweft-engine.so` 时通过 `probe_engine_available()`
  输出 `[SKIP] ... libweft-engine.so not available` 并返回 77（可审计 SKIP）。
- **验证记录（6.7/6.9 最终交集 / 6.10 同步 / 7.1–7.3 收尾，box64 HEAD `f30ab73a36acf200900a676b50aa9ab640cf48ef`）**：
  `tests/initial/suites/exit/run.sh --compile` PASS；`exit/run.sh` **21/21
  PASS**；`stress_exit_cleanup` 正常 RC=0（两场景 PASS），only-weft 无引擎
  `[SKIP]` RC=77；`ctest --test-dir build` **20/20 PASS**，其中
  `unit_runtime_thread` **134 passed / 0 failed**（含 slow worker/active call/
  host callback engine `dlclose`/`cleanup` BUSY 回滚重试、preflight/unload
  reservation/cancel 非提交路径全路径清理与提交期保护、cancel snapshot window
  （rollback delay 中幂等 CANCEL 不清 post-FreeBridge 保护快照）、cancel_owner_race
  dlclose/rollback 两模式（`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 放大 owner CANCEL
  清理后与新 close/rollback 交错窗口，新 snapshot 仍有效 FIND_OWNER BUSY/root call
  `WEFT_ERR_NOT_INIT`、invalid direct dlclose 不影响）、OOM fail-closed、fini-time TLS、GNU_UNIQUE、
  动态 >64 链、dep→main 反向 TLS 注册、wrapped unloading window 的
  post-FreeBridge/post-map-remove 延迟窗口（delay 期间 invalid/NULL direct dlclose
  不清 snapshot）+ reload 与 guarded stack 失败回滚回归）；`unit_api_method_stub` 非原子计数器竞争已修复；7.2 消毒器矩阵 ASan+UBSan stress **15/15 PASS**、TSan stress **11 PASS / 4 平台 SKIP / 0 FAIL**（4 个依赖未插桩 box64 engine/JIT/信号路径的夹具显式 SKIP，plain 15/15 PASS 与纯 Weft TSan 夹具替代；`src/runtime/context.c singleton_ctx_reset` 生产数据竞争已修复且 `stress_signal_signal_unload_race` TSan PASS）；`signals` **15/15**、`memory`
  **19/19**、`threads` **34/34**（含 `failed_create_guarded_rollback`、
  `slow_worker_busy_dlclose`、`slow_worker_busy_unload`、
  `dlopen_refcount_nodelete_tls`、`active_call_busy_dlclose`、
  `active_call_busy_unload`、`fini_tls_cleanup`、
  `active_call_host_cb_busy_dlclose`、`fini_tls_host_cb`、
  `callback_loader_lock_sync`、
  `target_unloading_isolation`、`global_stub_unload_lifetime`、
  `committing_nonfinal_busy_retry`、`unload_commit_no_late_busy`、
  `global_owner_race`、`unload_commit_many_threads`、
  `dlclose_unrelated_dlopen_gated`、`hostfunc_global_and_pseudo_stub`、
  `dlclose_concurrent_same_path_dlopen`）、
  `loader` **53/53 PASS + 2 SKIP**（`loader.compile.tls_local_exec`/
  `loader.tls.local_exec` 工具链无法生成 DSO local-exec TLS；`loader.direct_engine_policy`
  锁定默认 wrapped 表 75 项与 box64 默认表一致且 `libxcb-render.so.0`/
  `libxcb-render-util.so.0` emulated；含
  `loader.unload_stub_lifetime`（`weft_unload` 后显式 handle、`RTLD_DEFAULT`
  全局、伪句柄、hostfunc 全局四类旧 stub 安全失败）、
  `loader.global_stub_shared_dependency`、
  `loader.global_hostfunc_pseudo`、`loader.dlclose_ranges_oom`、
  `loader.hostdata_runtime`、`loader.wrapped_quiesce`、
  `loader.path_alias_close_busy`、`loader.path_alias_independent`、
  `loader.realloc_fini_reentry`（libc 依赖 + B/C 存活扩展）、
  `loader.active_indirect`、`loader.unloading_snapshot_oom`、
  `loader.rollback_callback`、`loader.fixup_escape`、
  `loader.snapshot_owner_isolation`（OOM 无 stale owner/stub 正常；并发 invalid
  close `WEFT_ERR_NOT_FOUND`/other close BUSY/stub 可用/commit 后失效/另一
  handle 正常）、`loader.rollback_shared_dependency`、
  `loader.wrapped_resource_cycle`；hostile env 覆盖 `LD_LIBRARY_PATH`/
  `LD_PRELOAD`/`BOX64_*`/`SDL_VIDEO_GL_DRIVER`）、
  `registry` **31/31**（box64 `wrappedlibdl.c` `ERROR_LEN` 128→512 由
  `fb387b49b` 修复长临时路径下 `registry.hard_resolver_error.{interp,dynarec}`
  截断；保留 512 字节诊断长度上限边界）、`callbacks` **13/13**（`callbacks.concurrent_registry` 4 线程 6000 次
  真实分发 + 300 轮注册/注销，`callbacks.vaargs` 真实调用返回 230）、`fork`
  **13/13**、`abi` **41 passed / 0 failed**；
  root smoke `libweft.so=16`、`libweft-engine.so=13` PASS。
  `tests/initial/run_all.sh` suites **14/14 passed**；`run_all.sh --all` extras
  **5 passed / 0 skipped / 0 failed**（compat/perf/packaging/legacy exit red +
  `run_all.extra.real.smoke` PASS；真实 `libbrowserengine-x86_64.so` smoke
  dynarec=0/1 与 `--soak --duration 30` dynarec=0/1 通过；根因默认 wrapped 表把
  不完整的 `libxcb-render.so`/`libxcb-render-util.so` 归 wrapped，已由 box64
  `f30ab73a3` 与根 `src/loader/policy.c` 同步改归 emulated，默认 wrapped 表
  77→75 项）。32 位线程栈仅
  `BOX32=ON` 编译级/代码路径校验，当前仓库无 32 位 guest fixture/suite
  运行时机制，不宣称有 32 位 guest 运行时红转绿证据。
- **边界与交接**：本文档仅更新 exit 领域契约与记录；`docs/api.md`/
  `docs/architecture.md` 的跨领域统一安全边界已由任务 6.10 同步（共享地址
  空间非沙箱、TOCTOU/平台限制、信号 async-safe 边界、exit/线程清理现状），
  7.1/7.3 已完成并在 `docs/testing.md`/`docs/real-browserengine.md` 记录 E2E
  覆盖矩阵与真实库结果（registry 31/31、callbacks 13/13、run_all suites 14/14、
  extras 5/5 PASS；真实库 smoke/soak dynarec=0/1 通过）；7.2 已复核通过并勾选
  （ASan+UBSan 15/15、TSan 11 PASS/4 平台 SKIP/0 FAIL、plain 15/15，详见
  `docs/testing.md` 第 8 章）；7.4 已完成 `docs/review-findings.md`
  74 项状态/证据回写及 `docs/api.md`/`docs/architecture.md`/`docs/testing.md`/
  `docs/packaging.md`/`docs/real-browserengine.md` 的文档回写与一致性同步；
  7.5 待从干净 build 目录完成最终集成验收，不提前宣称 7.5/7.x 全部完成。
  公开 `weft_unload` 仅对最终卸载 ELF 在 `weft_engine_dlclose`
  前完成当前线程 TLS 析构；fini 期间新注册的 TLS 析构由 library.c 链内
  `weft_run_deferred_elf_cleanup(emu,0)` 仅执行 pending TLS 析构而不 unmap
  （wrapped fini 前同样只做 TLS 清理），顶层 `weft_flush_deferred_elfs` 在全部
  fini 后 drain 剩余项并统一 `FreeElfHeader` unmap（4096/64 上限是异常自注册
  资源保护而非常态语义；无 emu 输出 `LOG_NONE` 错误级诊断）；dep→main 反向
  注册回归（B fini 注册位于 A 的 TLS 析构，A 执行时仍 mapped、恰好一次）；
  `Free1Library` 回调前保存稳定 `lib`+`dlopen_idx` 并清空调用方槽位，
  `RemoveDlopen` 按稳定 idx 清理 `dllibs[idx]`；A（NEEDED libc.so.6）fini 内重入
  `dlopen` B（无 libc）触发 `dllibs` realloc 且预开无关 C 后正常，A 关闭及
  wrapped libdl 依赖 teardown 后 B/C 存活/stub 可调用/close/reopen 正常
  （64/32 位 wrappedlibdl `CUSTOM_FINI closeAllDLOpened()` 移除，普通依赖卸载
  不关闭其它 handles，仅 engine cleanup 显式提交点关闭全部 handles；
  `loader.realloc_fini_reentry`）；其它存活线程的 TLS cleanup/detach 由
  owner 线程执行，直接 engine cleanup 等待超时以 BUSY 中止并回滚（不继续
  卸载/不丢弃 cleanup/不关 DSO），公共 `weft_unload` reservation 成功后不可逆
  阶段无界等待已门禁 active frames/guest workers、无 OOM/不可失败提交
  （`weft_thread_detach_nodes` 固定 32 项栈批处理，
  `threads.unload_commit_many_threads`；详见 `docs/architecture.md` 7.3）；
  reservation 只阻断新 root 调用及 preflight/wait 非 active-frame 无关 root
  `weft_engine_dlopen`/`dlsym`（仅 reservation owner 线程可同 reservation
  handle 路径 dlopen 触发引用变化重算，非 owner 同路径/root dlopen fail-closed
  不改 dllib count/refcount；active/fini/TLS frame 放行，commit 阶段其它存活
  handle 可操作），在途 active
  call/callback/fini/TLS/同线程嵌套调用与 teardown 自身 dlclose 的 guest fini
  允许完成；public `weft_dlopen` 以强身份 `P:`/`W:` 与弱别名 `S:`/`R:` 规则互斥同库 open/close（双方均有强身份只比较强身份，不同目录同 basename/SONAME 独立库不冲突，`loader.path_alias_independent`；仅一方有强身份可按 `S:` 匹配未解析 bare soname；双方无强身份只按 `R:`；同库 full+soname 仍 BUSY，`loader.path_alias_close_busy`）
  （pending alias open 时 close BUSY 不提前 last_ref/tombstone；active/fini/
  TLS frame 同库别名 reserved/committing open fail-closed），IFUNC/注册失败经
  `ROLLBACK_PREPARE`（`0x57454608`，非公开导出）→ `DLCLOSE_RANGES` 失效
  global/pseudo stub → `ROLLBACK_DLOPEN`（`0x57454607`）提交，实际 final 回滚
  仅等待其它线程非豁免 active call/callback/untracked frame（扣除自身 non-exempt
  callback 与 overflow/untracked call frame，`loader.rollback_callback`）/
  标记 unloading/走 commit epoch 且不触碰外层状态，失败显式上报（修旧
  并发 probe 泄漏/destructor 时机；`loader.path_alias_close_busy`/
  `loader.path_alias_independent`/`loader.realloc_fini_reentry`/
  `loader.rollback_shared_dependency`）；wrapped-only 最终关闭纳入
  quiesce/commit/unloading/root gate/range，wrapped 初始 `refcnt=0` 最后 close
  释放 wrapper/bridge（wrapped libc 正常 FinishFini 释放 host wrapper 资源而
  宿主 libc 系统库保留，`loader.wrapped_resource_cycle`）；preflight 在 stub 失效前
  以 `weft_unloading_track_libs(engine,&token)` 安装唯一单调 token/owner 绑定的独立 commit 生命周期 bridge ranges 快照（`clear_owned`/`owned_by` 仅匹配/清自己 snapshot，旧无条件 clear 移除；安装与 reservation handle 归属校验在 `lifecycle_lock` 原子完成），
  分配失败返回 NOMEM/清理 reservation/不提前 tombstone/不卸载且重试成功
  （`WEFT_TEST_FORCE_OOM_UNLOADING_TRACK=1` 仅测试注入，
  `loader.unloading_snapshot_oom`）；commit/rollback 在同一 `lifecycle_lock` 内先清
  `dlclose_committing`/reservation/rollback 状态，再释放所属 snapshot，最后 broadcast（`dlclose_commit_epoch` 在进入 commit/rollback commit 时单调递增，不在清理时清零）（所有 early-return/failure 仅 owner 原子清理匹配 token/handle 的 snapshot，不锁外全局 clear），`CANCEL_DLCLOSE` 仅 owner 实际清除本线程 `dlclose_reserved` preflight reservation 时在同一 `lifecycle_lock` 临界区按 reservation handle 与 owner/token 匹配原子清除其 commit snapshot（无 reservation 幂等 CANCEL 完全不触碰 snapshot；`CANCEL_UNLOAD` 不触碰 commit snapshot；rollback 独立 `rollback_reserved`/committing 期间幂等 CANCEL 不清 post-FreeBridge/post-map-remove 保护快照；`WEFT_TEST_CANCEL_CLEANUP_DELAY_MS` 仅测试注入放大清理后交错窗口；unit cancel snapshot window/cancel_owner_race 与扩展 wrapped window/`loader.snapshot_owner_isolation` 回归）；map 移除/
  FreeBridge 后至 commit 清理前 FIND_OWNER/root call 仍按该 commit snapshot
  拒绝旧地址，失败/完成清理后 reload 正常（unit wrapped unloading window 含
  reload 回归），system/callback/hostfunc bridge ownerless 不变；提交期
  reservation/committing 不可被 early return/重入清理，
  同句柄重入 dlclose 返回 BUSY，`other_reservation`/`was_committing` 检查
  先于非最终分支（`nlibs==0 && nelfs==0`）（外部 reservation/commit 期间返回
  BUSY 不调用 `my_dlclose`/不触碰外层状态，`PREFLIGHT_DLCLOSE` 对非最终关闭也
  设置短期 reservation），提交完成唯一原子清理，`CANCEL_DLCLOSE`/
  `CANCEL_UNLOAD` 仅 owner（非 committing/cleanup commit）可取消、非 owner
  返回 BUSY 保留状态；最终卸载批 `unloading` 隔离同路径 dlopen/符号查找，
  `FIND_OWNER` 区分 unloading/unmapped-不可读/no-owner/ownerless host symbol
  （bridge/`dladdr` 或 `/proc/self/maps` 真实可读 hostdata/main-host）/
  实际 owner（guest ELF/wrapped bridge）并在 owner claim
  下原子发布三类隔离的 stub；显式 handle/伪句柄 stub 随对应 handle last_ref
  失效（旧伪句柄 guest/host stub 安全返回 0），`RTLD_DEFAULT` 全局 stub 按
  内部 `DLCLOSE_RANGES` 最终卸载 ELF 与 wrapped bridge brick 地址区间精确
  失效（任何查询失败/容量增长/分配失败保守全失效 global/pseudo stub，
  `loader.dlclose_ranges_oom`；共享依赖未最终卸载不失效，
  `loader.global_stub_shared_dependency`；hostfunc ownerless 全局 stub 不随
  伪句柄/普通 handle 关闭失效，`threads.hostfunc_global_and_pseudo_stub` /
  `loader.global_hostfunc_pseudo`）；不再宣称或执行 cleanup 后
  dlerror 字符串检测/late BUSY 半重置路径，不在本任务宣称 7.x 完成。
