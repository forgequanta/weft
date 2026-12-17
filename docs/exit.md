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
- **清理表并发**：`third_party/box64/src/tools/cleanup.c` 用互斥锁保护
  `my_context->cleanups` 的增删/释放；`CallAllCleanup` 在锁内弹出一个表项，
  释放锁后调用回调，循环直到表为空，再在锁内释放列表。这样回调内注册/重入
  以及多线程同时进入 `CallAllCleanup` 都不会 UAF 或重复执行同一表项。
- **宿主并发调用**：`exit.host_concurrent` 中宿主创建的线程持续经 engine
  调用 guest 代码，同时另一线程触发 guest `exit(42)`；进程以 42 正常退出，
  无 SIGSEGV/SIGABRT/超时。

### 3.4 `_exit` / `_Exit`

策略生效时，`my__exit` 直接调用宿主 `_exit(code)`，不执行 guest cleanup，
不调用 `endBox64()`。`_Exit` 由宿主 native 映射直接终止进程。两者在
`exit._exit`（43）与 `exit._Exit`（44）用例中均验证：不产生 atexit 标记，
退出码正确。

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
  `__cxa_atexit` / `_exit` / `_Exit` / reentrant / `exit_then_mark`）。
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

- **进程级终止**：`exit`/`_exit`/`_Exit` 终止整个宿主进程（包含所有宿主
  线程），不会只结束单个 guest 调用；宿主需要隔离 guest 生命周期时应在子进程
  （fork/zygote）中运行。
- **清理线程**：guest `atexit`/`__cxa_atexit` 回调在调用 `exit` 的线程上
  执行，不保证是进程主线程。
- **`__cxa_atexit` 归属**：无主 ELF（`no_main_elf`/libbox64/weft 模式）的
  `AddCleanup1Arg` 表项进入全局清理列表，由 `CallAllCleanup` 统一执行；
  通过 `dlopen` 加载对象的 `h->cleanups` 路径不在本次全局清理改动范围内。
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
