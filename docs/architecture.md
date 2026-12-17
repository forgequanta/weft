# Weft 架构说明

本文档描述 Weft 的总体架构、动态库产物、两层 API、box64 集成方式以及运行时关键机制。接口细节与错误码见 `docs/api.md`，测试与开发流程见 `docs/testing.md`。

> 说明：本文档描述 Weft 的目标架构与已实现的运行时契约（对应 `openspec/changes/weft-generic-nbl/design.md` D1–D8 与四个能力 spec）。`libweft.so`、`libweft-engine.so` 及公开 `weft_*` API 已集成落地；当前测试状态与已知限制见 `docs/api.md` 第 7 节。

## 1. 产物形态与依赖边界

Weft 交付两个动态共享库：

| 产物 | 源码/构建归属 | 职责 | 导出符号 |
| --- | --- | --- | --- |
| `libweft.so` | 本仓库 `src/**/*.c`（`weft_core` + `weft` target） | 公开 C API：上下文、动态加载、签名调用桩、hostfunc/hostdata 注册、信号转发入口 | 仅 `weft_*`（白名单；`weft.map` 也兼容 `weft_engine_*` 供引擎测试/链接） |
| `libweft-engine.so` | `third_party/box64` fork 中独立 `weft-engine` CMake target（`libweft/`、`weft_support`） | 内部引擎 API：初始化/清理、ELF 加载与符号解析、guest 调用、回调 bridge、信号处理 | 仅 `weft_engine_*`（白名单） |

约束：

- 两个动态库均使用 `-fPIC -shared -fvisibility=hidden` 并配合 version script（`weft.map` / engine version script）导出白名单；公共/引擎头文件中的导出函数声明带有 `WEFT_API`（`visibility("default")`）属性，否则 hidden 符号不会进入动态符号表供 version script 导出。
- **不依赖** `libbox64.so`、`libbox64-shared.so`、`libnbl.so` 或其它龙芯 NBL 二进制；不预加载 `libpython3.so`；不编译 box64 的 `libbox64/src/libbox64.c` 与 `libpython_*` 集成源码。
- 不修改宿主 `environ`、`LD_LIBRARY_PATH`、`LD_PRELOAD`；引擎配置由 `weft_config` / `weft_engine_config` 显式传入，库路径解析默认隔离宿主环境。
- `libweft.so` 在未链接引擎强符号时通过 `$ORIGIN/libweft-engine.so`（或普通库搜索路径）显式 `dlopen` 定位 `libweft-engine.so`，不依赖当前工作目录。
- `weft.map` 当前白名单为 `weft_*` 与 `weft_engine_*` 两组，其余全部 `local: *;`。

## 2. 两层 API 与版本脚本

### 2.1 公开层（`include/weft.h`、`include/weft_types.h`）

面向宿主应用的稳定接口：

- 显式上下文 `weft_ctx *`；
- 配置结构 `weft_config` + 默认配置（`weft_load(NULL)`）；
- `int` 返回码（`weft_status` 负值表示错误）+ 线程局部错误文本 `weft_dlerror(w)`；
- 动态加载：`weft_dlopen` / `weft_dlclose` / `weft_dlsym` / `weft_dlsym_with_signature` / `weft_method_stub` / `weft_dlinfo` / `weft_dlerror`；
- 宿主桥接：`weft_register_hostfunc*` / `weft_register_hostdata` / `weft_unregister_hostfunc`；
- 信号转发：`weft_handle_signal`；
- 生命周期：`weft_load` / `weft_unload`。

所有公开符号使用 `weft_` 前缀，C ABI（`extern "C"` 保护）。语义参考 NBL，但采用原生上下文/错误码/配置结构，不导出 `nbl_load` 或 NBL 函数表结构体。

### 2.2 引擎层（`include/weft_engine.h`）

供 `libweft.so` 内部调用的低层接口，也可用于引擎测试与 spike：

- `weft_engine_init` / `weft_engine_cleanup`；
- `weft_engine_dlopen` / `weft_engine_dlsym` / `weft_engine_dlclose` / `weft_engine_dlinfo` / `weft_engine_dlerror`；
- `weft_engine_call(engine, entry, weft_guest_regs *)`：接收完整 guest 寄存器上下文执行调用；
- `weft_engine_make_callback_bridge(engine, host_entry, signature, token)`：把宿主函数指针映射为 guest 可调用 bridge；
- `weft_engine_set_symbol_resolver`：符号解析 hook（FUNC/DATA/UNKNOWN kind，见 `weft_engine_symbol_resolver_fn`）；
- `weft_engine_set_callback_dispatcher` / `weft_engine_invalidate_callback_bridge`：回调 dispatcher 注入与 bridge tombstone 失效；
- `weft_engine_handle_signal`：引擎信号分发。

`weft_guest_regs` 包含通用寄存器（`rax`–`r15`）、`rip`、`rflags` 与 `xmm[16][2]`（`[0]` 低 64 位、`[1]` 高 64 位），用于宿主侧 ABI 编组与引擎之间传递调用现场。

### 2.3 符号可见性

- 头文件中的导出函数使用 `WEFT_API`（展开为 `__attribute__((visibility("default")))`）声明，编译单元统一使用 `-fvisibility=hidden`；实际导出由链接期 version script 白名单决定，只有带 `WEFT_API` 的约定接口进入动态符号表。
- 构建后应可用 `nm -D --defined-only build/libweft.so` 与 `nm -D --defined-only build/libweft-engine.so` 核对：只出现约定的 `weft_*` / `weft_engine_*`，不出现 box64 内部 `my_*` 符号。
- `ldd` 检查不得出现 `libbox64.so` / libnbl 等被禁止依赖。

## 3. box64 集成：git submodule 与独立 engine target

### 3.1 submodule 固定 commit

- `third_party/box64` 是 git submodule，远端 `https://github.com/forgequanta/box64.git`（本地 fork 副本 `/home/wgq/workspace/box64`）。
- 固定基线 commit：`f9d704df57af33b0c4409cb00e9ef4cb46a2e648`；当前 fork `weft` 分支 HEAD：`e135e59fe`（含 libweft engine、exit/信号/线程/内存/fork/符号 resolver/x87 等补丁，基线 + 这些提交）。
- Weft 所需补丁（`libweft/**`、独立 target 配置、信号/退出/线程/内存等适配）在 box64 fork 的 `weft` 分支上维护，并更新 submodule 指向。
- `third_party/box64/**` 由单一任务链串行写入，避免并行冲突。

### 3.2 独立 `weft-engine` CMake target

在 box64 fork 中新增独立 target，构建 `libweft-engine.so`：

- 复用 box64 的 `mainobj`（core/elfloader/wrapped/interpreter/dynarec）与新增的 `weft_support` OBJECT 库；
- `weft_support` 复用原 `LIBBOX64` 中的宿主嵌入适配（`no_main_elf`、宿主映射信号适配等），宏统一为/兼容 `WEFT_EMBEDDED`；
- 新增 `src/weft_engine.c` 与 `libweft/` 实现 `weft_engine_*`、resolver/exit 策略 hook；
- **不编译** `libbox64/src/libbox64.c` 与 `libpython_*`；不链接 `libbox64`；保留 box64 MIT 许可证声明（见 `THIRD-PARTY-NOTICES.txt`）。

配置隔离原则：

- `weft_engine_config` 显式传递 `library_paths`、`dynarec`、`trace`、`log_path`、`exit_policy`、`host_dispatch_signal`、`guest_stack_size`；
- 引擎内部解析自己的路径集合，不改写宿主环境变量；
- 必要时仅做 `BOX64_*` 的只读兼容，默认由显式配置驱动。

## 4. 签名、ABI 与调用桩

### 4.1 签名解析与类型布局

- 支持类 NBL 签名语法 `<ret>F<args>`，类型包括 `v B b S s I i L l p f d D`（void/bool/有符号与无符号 8/16/32/64 位整数/指针/float/double/long double）、结构体 `H{...}`、联合体 `U{...}`、数组计数（如 `i2`）、嵌套类型、变参 `V`、`va_list` `A`。
- 按 x86_64 SysV ABI 计算 `sizeof`/`alignof`/成员偏移，覆盖嵌套结构体、数组、联合体、位域（含不同底层类型、跨存储单元、未使用位）、packed/显式对齐与尾填充。
- `D`（long double）在 x86_64 80-bit x87 表示与 LoongArch IEEE binary128 之间按值转换（处理 NaN/Inf/-0/舍入），禁止位拷贝。LA64 `!HAVE_LD80BITS` 下引擎为 x87 维护 raw 80-bit 缓存并用 host long double 执行运算、手动按精度/舍入控制字舍入，所有写 ST 的路径同步失效 `fpu_ld/fpu_ll` 缓存；LA64 dynarec 将 x87 指令回退解释器以保证精度（性能取舍）。已知边缘限制：部分 x87 异常标志/transcendental 细节、`HAVE_LD80BITS` 路径 PC 窄化、`BOX64_X87_NO80BITS` 历史 raw 编码细节未完全重写。
- `_Complex`（`C1`/`C2`/`C3`）明确不支持并返回错误。
- 非法签名返回明确错误且不 abort/崩溃宿主。

### 4.2 两侧 ABI 编组

- 宿主侧优先使用 libffi closure / `ffi_call`（LoongArch64 已确认 `FFI_CLOSURES=1`）；libffi 不可用或不支持某些组合时回退到自研 LoongArch64 trampoline。
- guest 侧实现独立 x86_64 SysV 分类器：整数/指针寄存器 `rdi,rsi,rdx,rcx,r8,r9`、浮点 `xmm0-7`、栈对齐与溢出、结构体八字节分类（INTEGER/SSE/MEMORY）、大于 16 字节或不可直接分类结构体走 MEMORY 与隐藏 sret、返回值 `rax/rdx`/`xmm0/xmm1`/sret、小整数与 `bool` 扩展、变参 `AL` 与寄存器保存区。
- `weft_engine_call` 接收完整 guest 寄存器上下文，填充 box64 `x64emu_t`，通过 `DynaCall` 执行，并保存/恢复调用前后的 deferred flags 与外层上下文以支持重入与嵌套。
- 变参：正确设置 `AL`、默认参数提升（float→double、小整数提升）、寄存器保存区/溢出栈；处理宿主与 guest `va_list` 布局差异。

### 4.3 调用桩与缓存

- `weft_dlsym` 返回 **guest 原始地址**，宿主不可直接当作 C 函数指针调用。
- 宿主可调用入口通过 `weft_dlsym_with_signature` 或 `weft_method_stub` 生成宿主侧调用桩。
- 调用桩缓存键为 `(entry, signature)`（不能仅按签名），线程安全；缓存生命周期与上下文/库绑定；`weft_unload` 或目标库 `dlclose` 归零后桩失效，旧桩调用安全失败。

### 4.4 回调 bridge

- 方向：宿主函数指针（或按名字解析出的宿主入口）→ guest 可调用 x86 入口。
- 机制：使用 box64 `AddBridge` 生成 x86 bridge，并通过 `addAlternate(host_entry, bridge_addr)` 让 guest 间接/直接调用原始宿主函数指针时被 interpreter/dynarec 改写。
- 分发 wrapper 按注册签名解码 x86 寄存器/栈，经 `ffi_call` 调用宿主函数，并按 ABI 写回返回值；支持结构体/浮点/指针/inout、重入、多线程、NULL 结尾变参与运行时签名回调。
- 由于 box64 缺少单条 alternate 删除接口，注销采用**标记失效**而非释放 bridge，避免 JIT 缓存悬空访问；失效入口调用返回安全失败/可诊断错误。

## 5. 注册表与符号解析

- 线程安全注册表（读写锁）保存函数条目（entry/name/signature/类型/状态）与数据条目；同名同签名重复注册复用，同指针或同名不同签名冲突报错；`hostdata` 仅参与数据重定位，不可调用。
- 解析 hook（`weft_engine_set_symbol_resolver`）插入 box64 elfloader 路径，kind-aware（FUNC/DATA/UNKNOWN），优先级固定为：

  1. guest 已加载库；
  2. hostfunc 注册表；
  3. wrapped native 库；
  4. emulated x86 库；
  5. 明确失败（报告库名与符号名，不返回野指针）。

- `RTLD_NOW` 下应在 `dlopen` 前注册 hostfunc；`RTLD_LAZY` 后注册的生效时机由 API 文档约束（见 `docs/api.md`）。
- 失败时设置非空 `weft_dlerror`。

## 6. 加载器、wrapped/emulated 策略与 dlclose

### 6.1 loader 策略

- 每个 `DT_NEEDED` 库按显式策略选择 wrapped native 或 emulated x86；
- `forced_wrapped` / `forced_emulated` 优先；
- 默认系统基础库（libc/libm/libpthread/libdl/librt 等）wrapped，应用自带 x86 库 emulated，X11/GL/ALSA 等可配置；
- wrapped 符号缺失时明确回退或报错，不得静默返回错误地址；
- 搜索路径来自显式配置，不受宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD` 污染；
- 支持 `DT_NEEDED` 递归依赖、`DT_RPATH`/`DT_RUNPATH` 与 `$ORIGIN`、TLS 四模型、IFUNC（`R_X86_64_IRELATIVE`）、weak 符号、symbol versioning、copy relocation、构造/析构函数与 `STB_GNU_UNIQUE` 保护。

### 6.2 dlclose 与 `RTLD_NODELETE`

- 基于句柄与库引用计数决定是否真正卸载；
- 真正卸载前执行 guest `__cxa_atexit`/`.fini_array`/`.fini`、移除该库注册的 atfork 项、清理关联 JIT/dynablock、解除映射；
- `RTLD_NODELETE` 库保持映射，`dlclose` 仅减引用，`RTLD_NOLOAD` 仍可查到，符号仍可解析；
- 引用归零卸载后重新 `dlopen` 可重新执行构造并调用；
- `dlinfo` 支持 `RTLD_DI_LINKMAP`，其它请求明确报错。

## 7. 运行时：生命周期、线程/TLS、信号、fork/zygote、内存、exit

### 7.1 上下文与生命周期

- `weft_load` 校验配置并初始化/引用计数获取引擎上下文；`weft_load(NULL)` 使用默认配置（详见 `docs/api.md`）；每次 load 返回独立句柄并共享单进程引擎 core，首个成功配置决定共享引擎配置；
- `weft_unload` 释放引用：每个句柄退休时通过 `src/api/runtime_api.c` 协调该上下文的 loader 句柄关闭、callback 注册表与 engine resolver/dispatcher 失效/切换、signature 调用桩隔离、fork 状态销毁及 dl_api 槽清理；最后一个引用释放时清理引擎上下文；
- 已卸载上下文指针以 tombstone 保留地址身份；liveness 使用 4096 槽锁无关 live-slot 表（信号快路径只比较指针值、不解引用；槽满极端情况属已知上限），旧句柄/旧桩安全失败且不产生 UAF；
- 错误信息为线程局部（每线程独立缓冲），不会跨线程污染。

### 7.2 退出策略

- 默认 `WEFT_EXIT_LINUX`：
  - `_exit`/`_Exit(code)` 直接 `_exit(code)`（glibc 走 `exit_group`），不执行 atexit/fini，不调用 `endBox64()`；
  - `exit(code)` 在调用线程执行 guest `atexit`/`__cxa_atexit`（`CallAllCleanup(emu)`）后调用宿主 `exit(code)`，由宿主 libc 刷新 stdio 并 `exit_group`；**不调用 `endBox64()`** 的全局卸载/等待 worker/free context 流程，避免与其它翻译线程竞争。
- 显式调试策略（仅 config 显式选择时生效）：
  - `WEFT_EXIT_PARK`：调用线程 `nanosleep` 循环挂起，不终止进程、不调用 `endBox64()`；
  - `WEFT_EXIT_RETURN_ERROR`：记录错误并返回调用方（仅调试/测试）。
- TDD 顺序：先在未修改 `my_exit` 的基线引擎上复现多线程 `exit` 崩溃/超时（红），再实现策略切换验证同一用例 PASS（绿）。

### 7.3 线程与 TLS

- 任意宿主线程（包括引擎初始化前已存在的线程）可调用 guest，首次调用时懒建 per-thread `x64emu_t` 与 guest 栈；
- 支持 guest 创建/join/退出 pthread；
- 每线程有独立 guest 栈与 TLS 状态（覆盖 initial-exec/local-dynamic/global-dynamic 等模型）；栈默认 32MB，可由 `weft_config.guest_stack_size` 覆盖并受上限约束；
- 线程退出时清理其模拟器状态/栈；支持重入与嵌套深度上限诊断；
- `src/runtime/thread.c` 的线程局部嵌套深度 guard 已接入调用桩到引擎的 dispatch 路径及 callback dispatcher：每层 host→guest/guest→host 调度递增，超过上限返回 `WEFT_ERR_BUSY` 并写入上下文可读错误；
- 所有共享缓存（调用桩、注册表、错误缓冲等）需线程安全。

### 7.4 信号协同

- 引擎初始化时保存宿主原有 `sigaction`，**不触碰** `SIGUSR1`/`SIGTERM` 等无关信号；
- 仅对同步异常信号（如 `SIGSEGV`/`SIGBUS`/`SIGILL`/`SIGABRT`）安装 engine handler，并在非 guest 故障或无法处理时**链式转发给保存的原 handler**（兼容 crashpad）；
- 卸载时仅当当前 handler 仍是 engine handler 时恢复原 handler；
- `host_dispatch_signal` 模式提供显式转发接口 `weft_handle_signal(w, sig, info, uc)`，未处理时回退宿主链；
- 诊断日志输出 guest PC 对应的 ELF 路径、符号与偏移。

### 7.5 fork / zygote

- 继承 box64 对 guest `fork`/`vfork`/`clone`、guest `pthread_atfork` 回调、TLS/栈/tid 更新与子进程锁复位的支持；
- 增加宿主侧 `pthread_atfork` 子进程回调：重置引擎锁/worker 计数、把子进程标记为非创建者、禁止子进程执行父进程资源清理；
- 每个 `weft_ctx` 内嵌 `weft_fork_state`，在 `weft_load` 时初始化并注册到进程 atfork proxy；每次 guest 调用进入/离开维护 worker 计数，fork 子进程自动重置 worker 计数/递增 generation/lock-reset 序号并将子进程标记为非创建者；上下文还提供 `weft_runtime_ctx_is_zygote_safe`/`weft_runtime_ctx_get_worker_count` 等内部查询；
- 宿主 fork 子进程 atfork 回调会重置/解锁 runtime 状态锁，并重新初始化 loader/callback/signature/dl_api/signal/log/registry/fork 等模块锁（避免子进程 `weft_unload` 死锁）；这不等价于支持在并发 Weft API/guest fini 内部任意时刻 fork，调用方应在静默点 fork；用户 atfork 回调内重入 Weft API 的限制见 `src/runtime/fork.c` 注释；
- `vfork` 按 box64 现有 `fork+waitpid` 语义实现，并在文档中标注；
- 子进程可继续调用 guest 或 `weft_unload`，父进程不受影响。

### 7.6 内存边界模型

- 保留 box64 高地址 guest 区（如 `0x7fff00000000` / `0x3f00000000`）与 `custommem`/`guestalloc` 机制；
- 审计并强制 guest 的 `mmap`/`mprotect`/`munmap`/`brk` 限制在受控/显式允许区域内；拒绝 `MAP_FIXED` 等方式覆盖宿主已有映射；
- 越界或非法请求明确失败，不静默成功、不返回野指针；
- 所有权约定：guest 分配的字符串（如 `FreeStr` 返回）必须由 guest 分配器对应的 free 释放（见 `docs/api.md`）。

### 7.7 卸载契约与安全边界

- 调用方必须在**无并发 guest 调用/回调**时调用 `weft_unload`；
- 卸载后旧句柄/旧调用桩必须安全失败，不访问已解除映射内存；
- 卸载后有意的内存保留：上下文句柄以 tombstone 保留地址身份；被隔离的签名调用桩闭包页/记录/x87 thunk 不释放以保证旧函数指针仍可安全失败调用；stale ctx 错误键可能在 dl_api 中保留节点；这些随 load/桩创建/不同伪造指针数增长，不随 guest 调用次数增长；
- 信号与异步信号安全：`weft_handle_signal` 有效快路径不做锁/分配，错误诊断路径、日志与生命周期 API 不是异步信号安全的（详见 `docs/api.md` 3.6）；
- 宿主与 guest 共享同一进程地址空间：Weft 不是安全沙箱/隔离边界，内存边界检查用于防止意外破坏宿主映射，而非抵御恶意 guest。

## 8. TDD 测试分层

开发采用红→绿→重构循环，测试分层如下：

| 层级 | 位置 | 目标 | 运行方式 |
| --- | --- | --- | --- |
| unit | `tests/unit/**/test_*.c` | 纯模块与算法（签名解析、布局、ABI 分类、注册表、loader 策略、runtime 上下文等），链接 `weft_core` | `ctest --test-dir build --output-on-failure -R <name>` |
| spike | `tests/spikes/` | 机制可行性验证（libffi closure、box64 基线、callback bridge、NBL 行为对照、真实库/dynarec 探针） | 对应 shell/c 程序 |
| initial | `tests/initial/` | 端到端 guest `.so` + 宿主 runner，逐 case fork 隔离，覆盖加载/ISA/ABI/回调/loader/线程/信号/内存/fork/exit/negative | `tests/initial/run_all.sh` 或单 suite `run.sh` |
| real / browserengine | `tests/real/`（及 `tests/compat/`、`tests/perf/`） | 真实 `libbrowserengine-x86_64.so` 接入冒烟、soak、性能与迁移兼容 | 对应脚本（环境缺失时 SKIP 并记录原因） |

详见 `docs/testing.md`。
