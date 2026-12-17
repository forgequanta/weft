# Design

## Context

见 `proposal.md` 的 Why。当前约束与环境事实：

- 本机为 LoongArch64、Loongnix 25、gcc 14.2、glibc 2.43，已安装 libffi 3.4.8（`loongarch64-linux-gnu/ffi.h` 中 `FFI_CLOSURES=1`，存在 `ffi_closure_alloc`/`ffi_prep_closure_loc`）与 zig 0.17.1（可交叉编译 x86_64 `.so`）。
- 本地 box64 fork（`forgequanta/box64`，基线 commit `f9d704df5`）已有 `LIBBOX64` 共享库支持：`libbox64_init/fini`、`dlopen/dlsym/dlclose`、`libbox64_call`（仅标量 `fmt` 参数）、`libbox64_bridge_callback`（仅 `vppp`/`ppLpp` 两个固定签名），并复用 `src/wrapped/wrappedlibc.c` 的 `my_exit/my__exit`。`LIBBOX64` 面向 Python/PyTorch，有 `libpython3.so` 预加载、单例且 fini 后不可重初始化等限制。
- box64 已有：ELF loader/relocator、`AddBridge` + `addAlternate`（宿主地址 → x86 bridge 映射）、`RunFunctionFmtArray`、per-thread `x64emu_t`、高地址 guest 内存区（`0x7fff00000000` 或 `0x3f00000000`）、guest `fork/vfork/clone` + `pthread_atfork` 支持、`dlopen/dlclose` 引用计数与 fini/JIT block 清理（`RTLD_NODELETE` 尚未实现）、`my_exit` 会调用 `endBox64()` 做全局销毁（多线程下与翻译线程竞争）。
- NBL 0.8.53 公开头文件确认签名支持 `V`（variadic）、`A`（va_list）、`D`（long double），并提供 `register_hostfunc_with_callback`、`register_hostfunc_with_callback_arg`、`register_hostfunc_with_vaargs_policy`；公开 API 是 `Nbl` 函数表结构体。

## Goals / Non-Goals

**Goals:**

- 交付 `libweft.so` + `libweft-engine.so` 两个动态库，原生 `weft_*` API（方案 C：原生 API + NBL 语义兼容），不依赖 `libbox64.so`，box64 通过 git submodule 引入。
- 以 TDD 为开发流程：每个行为先写可失败的测试（红），再实现最小代码使其通过（绿），最后重构；`exit` 回归必须先复现原始 `my_exit` 崩溃再验证修复。
- 覆盖任意 C 签名（含结构体/联合体/位域/数组/嵌套/`D`/`V`/`A`）、双向回调、hostfunc/hostdata 按名字符号回退、多线程/TLS、信号协同、fork/zygote、Linux 一致退出语义、dlclose 生命周期与 `RTLD_NODELETE`。
- 任务拆分为 DAG：无文件写入冲突的独立工作流可并行分配给 subagent；集成任务只依赖上游产物，测试任务在实现前提供契约。

**Non-Goals:**

- 不支持 x86_64 可执行文件作为进程入口（不做 box64 CLI 模式）。
- 不追求跨进程/分布式 guest 调用；不做多隔离引擎实例（首版单引擎引用计数）。
- 不兼容 NBL 私有二进制接口细节（不导出 `nbl_load`/`Nbl` 结构体作为主 API；可选 `libweft-nbl-compat.so` 仅作为后置适配层）。
- 不复制、反编译或链接龙芯 NBL 二进制，不依赖其许可受限文件。
- 首版不支持 `_Complex`（`C1/C2/C3`），不支持完全静态宿主进程加载 `.so`。

## Decisions

### D1. 产物形态与 API 设计

- **决策**：`libweft.so` 承载公开 `weft_*` C API；`libweft-engine.so` 承载 `weft_engine_*` 内部引擎 API；均用 `-fPIC -shared -fvisibility=hidden` + version script 导出白名单。
- **API 形态**：显式 `weft_ctx *` 参数 + `weft_config` 结构体 + `int` 返回码 + 线程局部 `weft_dlerror`。签名语法与 `dlsym_with_signature`/`method_stub`/`register_hostfunc*`/`register_hostdata`/`unregister_hostfunc` 语义对齐 NBL。
- **备选**：直接实现 NBL 的 `Nbl` 函数表结构体（ABI 锁死、无扩展空间）；纯自研 API 不参考 NBL（失去 oracle 与迁移便利）。选择方案 C，可选 compat 层以后再加。

### D2. box64 集成：git submodule + 独立 engine target

- **决策**：weft 仓库用 git submodule 引用 box64 fork，固定 commit；box64 fork 上维护 `weft` 分支补丁。在 box64 fork 内新增独立 `weft-engine` CMake target：
  - 复用 `mainobj`（core/elfloader/wrapped/interpreter/dynarec）与新增 `weft_support` OBJECT（含原 `LIBBOX64` 的 `no_main_elf`/宿主映射信号适配，宏改为/兼容 `WEFT_EMBEDDED`）；
  - 新增 `src/weft_engine.c` 实现 `weft_engine_*` 与 `my_exit`/resolver/exit 策略 hook；
  - 不编译 `libbox64/src/libbox64.c` 与 `libpython_*` Python 集成源码；不依赖 `libbox64.so`。
- **备选**：直接链接 `libbox64.so`（被 Python 逻辑与单例生命周期绑定）；复制 box64 源码进 weft（维护漂移、体积大）。选择 submodule + 自有 target。
- **配置隔离**：`weft_engine_config` 显式传库路径、dynarec、trace、log、exit_policy、host_dispatch_signal；引擎内部解析自己的路径集合，不修改宿主 `environ`/`LD_LIBRARY_PATH`；保留必要时对 `BOX64_*` 的只读兼容但默认由 config 驱动。

### D3. 调用与 ABI 编组

- **决策**：
  - 宿主侧用 libffi closure/`ffi_call` 描述 C 类型，由 libffi 处理 LoongArch64 ABI。
  - guest 侧实现独立 x86_64 SysV 分类器：`rdi,rsi,rdx,rcx,r8,r9`、`xmm0-7`、栈对齐与溢出、结构体 eightbyte INTEGER/SSE/MEMORY、>16B MEMORY/sret、返回 `rax/rdx`/`xmm0/xmm1`、小整数/`bool` 扩展、`AL`、`va_list`/寄存器保存区。
  - `weft_engine_call(entry, regs)` 接收完整 guest 寄存器上下文，填 `x64emu_t` 并通过 `DynaCall` 执行，保存/恢复调用前后的 deferred flags 与外层上下文以支持重入。
  - 调用桩缓存键为 `(entry, signature)`（不能只按 signature），线程安全；缓存生命周期与库/上下文绑定；卸载后旧桩安全失败。
  - libffi 不支持 variadic closure 时，对“宿主调用 guest 变参函数”实现自研 LoongArch64 trampoline 或限定为 NBL 文档支持的 `V`/`A`+runtime signature 路径；用 NBL SDK 实测结果确定语义，但契约要求 `V`/`A`/NULL 终止/溢出测试通过。
  - `D`（long double）在 x86_64 80-bit 与 LoongArch binary128 间按值转换，禁止位拷贝；`_Complex` 明确不支持报错。
- **备选**：全自研 LoongArch trampoline（工作量大，libffi closure 已可用，作为回退）；仅支持标量如 `libbox64_call`（不满足通用目标）。

### D4. 回调与符号注册表

- **决策**：
  - `weft_register_hostfunc` 使用 `AddBridge` 生成 x86 bridge，并用 `addAlternate(entry, bridge_addr)` 让 guest 调用原始宿主函数指针时被 interpreter/dynarec 改写；分发 wrapper 按签名解码 x86 寄存器/栈，用 `ffi_call` 调宿主函数并写回返回值。
  - 注册表读写锁保护，键包含 `entry`/`name`/`signature`；同名同签名复用，冲突报错；`hostdata` 仅参与数据重定位，不可调用。
  - 符号解析 hook 插入 box64 elfloader（`GetGlobalSymbolStartEnd` 等解析路径），优先级：guest 已加载库 → hostfunc 注册表 → wrapped native → emulated x86 → 明确失败。
  - `unregister_hostfunc` 不立即 free bridge（避免 JIT 缓存 UAF）；标记失效，调用返回安全失败/可诊断错误；必要时刷新对应 dynablock/alternate 状态。文档规定 `RTLD_NOW` 下应在 `dlopen` 前注册；`LAZY` 后注册的生效时机在 API 文档明确。
- **备选**：自造 x86 trampoline（复杂）；让宿主回调无法直接接受原始指针（与 NBL 用法不兼容）。

### D5. 退出语义（TDD 回归）

- **决策**：默认 `WEFT_EXIT_LINUX`：
  - `_exit/_Exit(code)`：直接 `_exit(code)`（glibc 走 `exit_group`），不执行 atexit/fini，不调用 `endBox64()`。
  - `exit(code)`：若 `exit_policy == WEFT_EXIT_LINUX`，在调用线程执行 `CallAllCleanup(emu)`（guest `atexit`/`__cxa_atexit`）后调用宿主 `exit(code)`（由宿主 libc 刷新 stdio/执行宿主持久化 atexit 并 `exit_group`）；**不调用 `endBox64()` 的全局卸载/等待 worker/free context**。需先检查 `my_exit` 被哪些 wrapped 符号引用并确保 `_Exit` 映射到 `my__exit`。
  - `PARK`：在调用线程 `nanosleep` 循环挂起，不终止进程、不调用 endBox64；`RETURN_ERROR`：记录错误并返回调用方（仅调试/测试，不终止进程）。两者仅在 config 显式选择时生效。
- **TDD 顺序**：先编写可重复的 `tests/initial/exit` 多线程 guest 用例 + 基线脚本，在未修改 `my_exit` 的基线 engine 上断言崩溃/超时（红）；再实现策略切换使同一用例 PASS（绿）；随后覆盖 `_exit`、atexit 重入、宿主并发、fork 后退出。
- **备选**：沿用 `endBox64()` 后退出（存在 NBL 已证实的竞争崩溃，否决）。

### D6. fork、dlclose、信号、内存

- **fork**：继承 box64 guest `fork/vfork/clone`、`pthread_atfork` 回调、TLS/栈/tid 更新与锁复位；补充宿主 fork/zygote 的 `pthread_atfork` 子进程回调：重置引擎锁/worker 计数、标记非创建者、禁止子进程执行父清理。`vfork` 按 box64 现有 `fork+waitpid` 语义并在文档标注。
- **dlclose**：继承 box64 引用计数、`RunElfFini`（`CallCleanup`+`.fini_array` 逆序+旧 `.fini`）、atfork 移除、JIT block 清理与 `gnuunique` 保护；补上 `RTLD_NODELETE`（加载后永不卸载，dlclose 仅减引用）；`dlinfo` 保持支持 `RTLD_DI_LINKMAP`，其它请求明确报错。
- **信号**：box64 的 `init_signal_helper()` 默认会直接覆盖 SIGSEGV/SIGBUS/SIGILL/SIGABRT 且 `fini_signal_helper()` 重置为 SIG_DFL，嵌入模式必须改造：初始化时保存宿主原 `sigaction`，不触碰 SIGUSR1/SIGTERM 等无关信号；仅对同步异常安装 engine handler，并在无法处理/非 guest 故障时转发给保存的原 handler（兼容 crashpad）；卸载时仅当当前 handler 仍是 engine handler 时恢复原 handler。`host_dispatch_signal` 模式提供显式转发接口 `weft_handle_signal(w, sig, info, uc)`，未处理时回退宿主链。提供 guest PC→ELF+偏移诊断。
- **内存/所有权**：保留 box64 高地址 guest 区与 `custommem`/`guestalloc`；审计并强制 guest `mmap/mprotect/brk` 边界，拒绝 `MAP_FIXED` 覆盖宿主映射；明确 guest/host 分配器所有权（`FreeStr` 由 guest free 释放）。宿主与 guest 同地址空间不是安全边界，写入 `docs/api.md`。
- **线程/栈**：宿主线程懒建 `x64emu_t` + guest 栈，默认 32MB（`no_main_elf`），允许 `weft_config.guest_stack_size` 覆盖并设置上限；线程退出清理 TLS/栈；支持重入与嵌套深度上限诊断。
- **卸载契约**：调用方必须在无并发 guest 调用/回调时调用 `weft_unload`；卸载后旧句柄/旧调用桩必须安全失败；引擎不负责杀死仍持有回调的其它宿主线程。

### D7. TDD 开发、构建约定与任务 DAG 组织

- **TDD 流程**：每个任务块按“先测试契约 → 确认失败（红）→ 实现 → 回归（绿）→ 重构”执行；测试 runner 逐 case `fork` 隔离，校验退出码/输出/signal/fd；负向自检故意篡改期望值确认能报 FAIL；x86 guest 统一用 zig 编译，纯算法可移植测试加编 LoongArch 原生 oracle。
- **构建约定（避免并行改共享文件）**：根 `CMakeLists.txt` 通过 `cmake/WeftSources.cmake` 用 `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)` 自动收集 `src/**/*.c` 构建 `weft_core`/`libweft.so`；`cmake/WeftTests.cmake` 自动把 `tests/unit/**/test_*.c` 注册为 CTest 可执行文件。后续任务只新增自己目录下的文件，不修改根 CMake/共享头文件。构建命令统一为：
  `cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo`、`cmake --build build -j`、`ctest --test-dir build --output-on-failure -R <name>`、`tests/initial/run_all.sh`、`tests/initial/suites/<name>/run.sh`。
- **DAG 与并行策略**：
  - 任务按“文件所有权”划分为互不冲突的工作流：仓库/构建与 submodule、engine 基础适配、signature/ABI、host bridge、loader、runtime/线程/信号/fork、exit 专项、测试 harness/guest 测试库、真实库接入、文档/打包；
  - 每个并行任务只修改自己声明的文件/目录，共享文件由一个“接口契约/集成任务”提前创建骨架，后续任务通过新增独立模块文件扩展，避免多个 subagent 改同一文件；
  - `third_party/box64/**` 为单写者串行链，链内任务显式互相依赖；
  - 依赖边显式写在 `tasks.md` 每个任务块的 `依赖` 字段，无依赖或依赖已满足的任务可并行；集成与端到端回归任务作为汇合节点；
  - 测试任务与实现任务分开但成对：测试契约任务先于对应实现任务，实现任务依赖红测任务；每个任务块包含前置阅读、文件所有权、实现要点与可执行验收命令，使无对话上下文的 subagent 也能独立执行。

### D8. 公开/引擎接口契约基线（供任务实现引用）

以下原型为头文件契约基线；实现可追加字段/函数但不得改变既有含义。所有公开符号使用 `weft_` 前缀，引擎内部符号使用 `weft_engine_` 前缀，C ABI（`extern "C"` 保护）。

```c
/* include/weft_types.h */
typedef struct weft_ctx weft_ctx;
typedef struct weft_engine weft_engine;

typedef enum {
    WEFT_OK = 0,
    WEFT_ERR_INVALID = -1,
    WEFT_ERR_NOMEM = -2,
    WEFT_ERR_NOT_FOUND = -3,
    WEFT_ERR_UNSUPPORTED = -4,
    WEFT_ERR_BUSY = -5,
    WEFT_ERR_NOT_INIT = -6,
    WEFT_ERR_IO = -7,
    WEFT_ERR_SIGNATURE = -8,
    WEFT_ERR_CONFLICT = -9
} weft_status;

typedef enum {
    WEFT_EXIT_LINUX = 0,        /* 默认，Linux 语义 */
    WEFT_EXIT_PARK = 1,         /* 调试：挂起调用线程 */
    WEFT_EXIT_RETURN_ERROR = 2  /* 调试：记录错误并返回 */
} weft_exit_policy;

typedef enum {
    WEFT_VAARGS_NONE = 0,
    WEFT_VAARGS_NULL_TERMINATED = 1
} weft_vaargs_policy;

typedef struct weft_config {
    const char   *library_paths;        /* NULL/空使用默认路径 */
    int           dynarec;              /* 0=解释器, 1=dynarec, -1=默认 */
    int           trace;                /* 0/1 */
    const char   *log_path;             /* NULL=stderr/无文件 */
    weft_exit_policy exit_policy;       /* 默认 WEFT_EXIT_LINUX */
    int           host_dispatch_signal; /* 0/1 */
    size_t        guest_stack_size;     /* 0=默认(32MB) */
} weft_config;

/* include/weft.h */
weft_ctx   *weft_load(const weft_config *cfg);
int         weft_unload(weft_ctx *w);
void       *weft_dlopen(weft_ctx *w, const char *path, int flags);
int         weft_dlclose(weft_ctx *w, void *handle);
void       *weft_dlsym(weft_ctx *w, void *handle, const char *name);
void       *weft_dlsym_with_signature(weft_ctx *w, void *handle,
                                     const char *name, const char *signature);
void       *weft_method_stub(weft_ctx *w, const char *signature, const void *entry);
int         weft_dlinfo(weft_ctx *w, void *handle, int request, void *arg);
const char *weft_dlerror(weft_ctx *w);
int         weft_register_hostfunc(weft_ctx *w, const void *entry,
                                   const char *name, const char *signature);
int         weft_register_hostfunc_with_callback(weft_ctx *w, const void *entry,
                                                 const char *name, const char *signature,
                                                 const void *c_entry, const char *c_signature);
int         weft_register_hostfunc_with_callback_arg(weft_ctx *w, const void *entry,
                                                     const char *name, const char *signature,
                                                     const void *c_entry, const char *c_signature,
                                                     int callback_arg_index);
int         weft_register_hostfunc_with_vaargs_policy(weft_ctx *w, const void *entry,
                                                      const char *name, const char *signature,
                                                      weft_vaargs_policy policy,
                                                      char vaargs_type, int include_terminator);
int         weft_register_hostdata(weft_ctx *w, const void *addr, const char *name);
int         weft_unregister_hostfunc(weft_ctx *w, const void *entry, const char *name);
int         weft_handle_signal(weft_ctx *w, int sig, siginfo_t *info, ucontext_t *uc);

/* include/weft_engine.h */
typedef struct weft_guest_regs {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, rflags;
    uint64_t xmm[16][2]; /* [0]=低64位, [1]=高64位 */
} weft_guest_regs;

typedef struct weft_engine_config {
    const char   *library_paths;
    int           dynarec;
    int           trace;
    const char   *log_path;
    weft_exit_policy exit_policy;
    int           host_dispatch_signal;
    size_t        guest_stack_size;
} weft_engine_config;

int         weft_engine_init(const weft_engine_config *cfg, weft_engine **out);
void        weft_engine_cleanup(weft_engine *e);
void       *weft_engine_dlopen(weft_engine *e, const char *path, int mode);
void       *weft_engine_dlsym(weft_engine *e, void *handle, const char *name);
int         weft_engine_dlclose(weft_engine *e, void *handle);
int         weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg);
const char *weft_engine_dlerror(weft_engine *e);
int         weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs);
void       *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                             const char *signature, uint32_t token);
int         weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user); /* 内部 hook 占位 */
int         weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info, ucontext_t *uc);
```

> 说明：`weft_dlsym` 返回 guest 原始地址；宿主直接调用必须通过 `weft_dlsym_with_signature` / `weft_method_stub` 获得宿主可调用桩。`weft_engine_make_callback_bridge` 由 box64 `AddBridge + addAlternate` 实现宿主函数指针可供 guest 调用；具体内部签名可由 2.2/4.5 实现时微调，但 1.2 头文件需保留等价声明供上层编译。

## Risks / Trade-offs

- [宿主函数指针 → x86 bridge 映射依赖 `addAlternate` 且缺少单条删除接口] → 早期 spike 验证；unregister 采用标记失效而非释放 bridge；测试 JIT 缓存与重注册场景。
- [libffi 变参 closure 不支持 / 位域 `ffi_type` 表达受限 / `long double` 表示不同] → 阶段 2 前做 spike 与 NBL SDK 行为对照；必要时自研 LoongArch trampoline；对无法支持的组合明确报错并测试。
- [Electron/Chromium 地址空间、信号、crashpad、seccomp 共存] → 独立 spike + ASLR 重复测试 + 真实 Electron 进程 smoke；默认不抢装 handler。
- [dynarec 在真实 `libbrowserengine-x86_64.so` 上崩溃] → 先复现并保留 `BOX64_DYNAREC=0` 回退；带调试符号 + guest PC 映射；fix 后回归。
- [box64 全局状态/符号/glibc wrapped 库与宿主冲突] → submodule 固定 commit、独立 target、`-fvisibility=hidden` + version script、`nm -D` 校验；不预加载 libpython、不修改宿主环境。
- [guest 内存越界/`MAP_FIXED` 覆盖宿主] → 内存边界强制 + 负向测试；文档说明共享地址空间不是安全沙箱。
- [fork 后锁/worker 计数残留] → 宿主 atfork 回调修复 + fork/zygote 测试矩阵。
- [任务并行冲突] → 明确文件所有权矩阵；共享文件由集成任务先建骨架、子任务只增独立文件；DAG 依赖校验。
- [TDD 基线不可复现（原始 `my_exit` 简单用例不崩）] → 增加线程数/超时/`guestalloc`/dynarec 压力；必要时用真实 `libbrowserengine` + 登录 HOME 场景作为最终复现，但先以合成用例为目标。

## Migration Plan

1. 建立仓库结构 + box64 submodule + 测试 harness/接口契约骨架（并行准备）。
2. 实施引擎基础/调用桩/spike：构建 `libweft-engine.so`、`weft_engine_call`、libffi closure、callback bridge、exit 基线复现（任务 2.1/2.4/2.5）；并执行 ABI/变参/NBL 行为与 libffi 能力 spike（2.7）以及真实库/dynarec/Electron 信号与地址空间早期 spike（2.8），其结论作为后续 ABI、信号、内存和真实库接入任务的决策门。
3. 按能力并行实现 signature/ABI、host bridge、loader、runtime 子系统，测试先行；每个能力完成后跑独立测试集。
4. 集成回调/变参/线程/信号/fork/dlclose/退出回归矩阵，修复交叉问题。
5. 真实库接入：将 `nbl-bridge/runtime/nbl_runtime.c` 底层替换为 `libweft.so`，保留 `gen_shim.py`/`libbrowserengine.so` wrapper；接入 `libbrowserengine-x86_64.so` + 自动登录 HOME soak，处理 dynarec/退出/wrapped 库问题；完成对比测试与打包。
6. 回滚路径：真实库接入失败时保留现有 `+nbl-dev1`/`+rpc1` 包；weft 侧可切回 `BOX64_DYNAREC=0` 与旧运行时；不修改系统库。
