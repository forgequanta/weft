# Weft API 契约

本文档是 Weft 公开 C API 的契约说明，依据 `include/weft.h` / `include/weft_types.h` / `include/weft_engine.h`（`openspec/changes/weft-generic-nbl/design.md` D8）编写。接口字段与函数原型以头文件为准；实现按 `tasks.md` 逐阶段推进，文中会标注当前实现状态。

所有公开符号使用 C ABI（`extern "C"` 保护），公开 API 使用 `weft_` 前缀并显式接收 `weft_ctx *w`，内部引擎 API 使用 `weft_engine_` 前缀。除特别说明外：

- 返回指针的 API 失败返回 `NULL`；
- 返回 `int` 的 API 成功返回 `WEFT_OK`（0），失败返回 `weft_status` 负值错误码；
- 失败时可通过 `weft_dlerror(w)` 获取线程局部的可读错误文本；
- 所有 `w`、`entry` 等参数在头文件契约下都需要合法非空（除特别声明允许 `NULL` 的配置指针、`RTLD_DEFAULT`/`RTLD_NEXT` 伪句柄与 `weft_dlerror(NULL)`），非法参数返回错误而不是崩溃。
- 句柄规则：`weft_dlsym`/`weft_dlsym_with_signature` 接受 POSIX 伪句柄 `RTLD_DEFAULT`（glibc 中数值为 `NULL`）在全局作用域查找；`weft_dlopen(w, NULL 或 "", flags)` 返回代表全局/主程序作用域的全局伪句柄，按该上下文引用计数管理（每次成功 open 需对应一次 `dlclose`；引用归零后再次 `dlclose` 返回 `WEFT_ERR_NOT_FOUND`，`dlclose` 后对旧伪句柄 `dlsym` 失败，`dlinfo` 对全局伪句柄返回 `WEFT_ERR_UNSUPPORTED`）；`RTLD_NEXT` 在不具备调用点链接映射上下文时返回错误。

## 1. 错误码 `weft_status`

```c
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
```

| 值 | 含义 |
| --- | --- |
| `WEFT_OK` (0) | 成功 |
| `WEFT_ERR_INVALID` (-1) | 非法参数/非法配置（NULL 上下文、空名称、无效句柄、非法枚举值等） |
| `WEFT_ERR_NOMEM` (-2) | 内存/资源不足 |
| `WEFT_ERR_NOT_FOUND` (-3) | 未找到库、符号、注册项或句柄 |
| `WEFT_ERR_UNSUPPORTED` (-4) | 当前不支持的特性（如 `_Complex`、不支持的 `dlinfo` 请求、不支持的布局组合） |
| `WEFT_ERR_BUSY` (-5) | 资源正被占用/仍有未清零引用或并发约束冲突 |
| `WEFT_ERR_NOT_INIT` (-6) | 引擎/上下文未初始化或已卸载 |
| `WEFT_ERR_IO` (-7) | I/O 或文件打开失败（如日志路径、库文件读取） |
| `WEFT_ERR_SIGNATURE` (-8) | 签名语法或语义非法 |
| `WEFT_ERR_CONFLICT` (-9) | 注册冲突（同指针/同名不同签名等） |

错误文本为线程局部（每线程独立），`weft_dlerror(w)` 返回最近一次错误说明。`w == NULL` 时返回当前线程针对无上下文/全局操作（特别是 `weft_load` 失败）的最近错误文本；存在错误时返回非空可读字符串，无错误时返回 `NULL`。错误读取遵循 POSIX `dlerror` 习惯：读取后清除该线程对应上下文的错误状态；成功调用通常清除/不保留旧错误。

## 2. 配置与枚举

### 2.1 `weft_config`

```c
typedef struct weft_config {
    const char   *library_paths;        /* NULL/空使用默认路径 */
    int           dynarec;              /* 0=解释器, 1=dynarec, -1=默认 */
    int           trace;                /* 0/1 */
    const char   *log_path;             /* NULL=stderr/无文件 */
    weft_exit_policy exit_policy;       /* 默认 WEFT_EXIT_LINUX */
    int           host_dispatch_signal; /* 0/1 */
    size_t        guest_stack_size;     /* 0=默认(32MB) */
} weft_config;
```

| 字段 | 默认值（`weft_load(NULL)`） | 说明 |
| --- | --- | --- |
| `library_paths` | `NULL`/空 → 引擎默认搜索路径 | 库搜索路径列表；不读取宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD` |
| `dynarec` | `-1`（默认，引擎选择） | `0`=仅解释器，`1`=dynarec，`-1`=默认；其它值非法 |
| `trace` | `0` | `0`/`1` 跟踪开关；其它值非法 |
| `log_path` | `NULL` → stderr/不写文件 | 日志输出路径 |
| `exit_policy` | `WEFT_EXIT_LINUX` | 退出策略，见 2.2 |
| `host_dispatch_signal` | `0` | `0`=引擎自行安装/链式处理同步异常；`1`=由宿主显式转发给 `weft_handle_signal`；其它值非法 |
| `guest_stack_size` | `0` → 默认 32MB | 每个线程 guest 栈大小；实现施加上限约束，非法/过大返回错误 |

`weft_load(NULL)` 等价于使用上表默认值初始化。配置字符串在调用期间被复制或由引擎持有，调用方应保证调用返回前有效。配置校验失败（如非法 `exit_policy`/`dynarec`/`trace`/`host_dispatch_signal`/过大 `guest_stack_size`）时 `weft_load` 返回 `NULL`，并记录可读错误，不崩溃。

### 2.2 退出策略 `weft_exit_policy`

```c
typedef enum {
    WEFT_EXIT_LINUX = 0,        /* 默认，Linux 语义 */
    WEFT_EXIT_PARK = 1,         /* 调试：挂起调用线程 */
    WEFT_EXIT_RETURN_ERROR = 2  /* 调试：记录错误并返回 */
} weft_exit_policy;
```

- `WEFT_EXIT_LINUX`（默认）：guest `_exit`/`_Exit` 直接终止进程（不执行 atexit/fini）；guest `exit(code)` 在调用线程执行 guest atexit/stdio 清理后调用宿主 `exit(code)`；不调用 `endBox64()` 全局销毁。
- `WEFT_EXIT_PARK`：调试用。guest `exit` 使调用线程 `nanosleep` 循环挂起，不终止进程、不做全局销毁。
- `WEFT_EXIT_RETURN_ERROR`：调试/测试用。记录错误并返回调用方，不终止进程。

后两者仅在配置显式选择时生效。

### 2.3 变参策略 `weft_vaargs_policy`

```c
typedef enum {
    WEFT_VAARGS_NONE = 0,
    WEFT_VAARGS_NULL_TERMINATED = 1
} weft_vaargs_policy;
```

- `WEFT_VAARGS_NONE` (0)：无特殊变参终止策略（需配合运行时签名回调或显式签名）。
- `WEFT_VAARGS_NULL_TERMINATED` (1)：变参部分以 NULL 指针结尾；仅支持 `vaargs_type='p'` 与 V 尾签名；由 `include_terminator`（0/1）控制是否把终止符计入/传给宿主回调（语义与 NBL `with_vaargs_policy` 对齐）。注册层接受语法合法的 `vaargs_type` 字符，但非 `'p'` 会在调用/plan 阶段返回 `WEFT_ERR_UNSUPPORTED`（分层校验）；`include_terminator=0` 时宿主函数不应在 va_list 中继续读取 NULL 终止符（NBL 兼容注意项）。

## 3. 公开 API 原型与语义

### 3.1 生命周期

```c
weft_ctx *weft_load(const weft_config *cfg);
int       weft_unload(weft_ctx *w);
```

- `weft_load(cfg)`：`cfg == NULL` 使用默认配置；成功返回非 NULL 上下文并增加引擎引用计数，失败返回 `NULL`（配置非法/资源不足/初始化失败）。多次调用引用计数递增，在最后一个引用释放前上下文保持可用。
- `weft_unload(w)`：释放一个引用。引用归零时清理引擎上下文、调用桩缓存、注册表、bridge 映射、信号 handler 条件恢复以及仍有句柄的已加载库。`w` 为 `NULL` 返回 `WEFT_ERR_INVALID`；未知/已释放上下文返回明确错误/安全失败。

**卸载契约**：调用方必须保证在调用 `weft_unload` 时**没有并发的 guest 调用或回调正在执行**（引擎不负责杀死仍持有回调的其它宿主线程）。卸载后旧句柄、旧调用桩的再次使用必须安全失败（返回错误或安全返回，不访问已解除映射内存、不崩溃）。并发卸载属未定义行为，不受支持。

### 3.2 动态加载

```c
void       *weft_dlopen(weft_ctx *w, const char *path, int flags);
int         weft_dlclose(weft_ctx *w, void *handle);
void       *weft_dlsym(weft_ctx *w, void *handle, const char *name);
void       *weft_dlsym_with_signature(weft_ctx *w, void *handle,
                                      const char *name, const char *signature);
void       *weft_method_stub(weft_ctx *w, const char *signature, const void *entry);
int         weft_dlinfo(weft_ctx *w, void *handle, int request, void *arg);
const char *weft_dlerror(weft_ctx *w);
```

- `weft_dlopen(w, path, flags)`：加载 x86_64 ELF 共享库（或按策略选择 wrapped/emulated），支持 `RTLD_NOW`/`RTLD_LAZY`/`RTLD_LOCAL`/`RTLD_GLOBAL`/`RTLD_NOLOAD`/`RTLD_DEEPBIND`/`RTLD_NODELETE`（语义见下）。`path == NULL` 或空字符串返回代表全局/主程序作用域的引用计数伪句柄（不加载新库；`dlsym` 按全局作用域解析）。成功返回句柄，失败返回 `NULL` 并设置 `weft_dlerror`。支持 `DT_NEEDED` 递归依赖、`DT_RPATH`/`DT_RUNPATH` 与 `$ORIGIN`、构造/析构等 ELF 特性。
- `weft_dlclose(w, handle)`：减少库引用计数；归零时执行清理（guest `__cxa_atexit`/`.fini_array`/`.fini`、移除 atfork、清理 JIT block、解除映射）。`RTLD_NODELETE` 库保持映射、符号仍可解析，`dlclose` 只减引用。`dlopen(NULL)` 返回的全局伪句柄按上下文引用计数关闭（归零后再次关闭返回 `WEFT_ERR_NOT_FOUND`）；未知/已关闭/伪造句柄返回错误。成功 `dlclose` 后该上下文已缓存的旧签名调用桩保守失效（即使同库仍有其它引用，旧桩调用安全返回默认值，重新 dlsym 可获新桩）。
- `weft_dlsym(w, handle, name)`：按符号名查找，返回 **guest 原始地址**（见 3.3 重要警告）。`handle == NULL`/`RTLD_DEFAULT` 在全局作用域查找（仅 `RTLD_GLOBAL` 加载的符号可见）；未知符号返回 `NULL` 并设置非空 `weft_dlerror`。
- `weft_dlsym_with_signature(w, handle, name, signature)`：按名字解析 guest 符号并按 `signature` 生成/复用**宿主可直接调用的调用桩**，返回宿主函数指针；`handle == NULL`/`RTLD_DEFAULT` 在全局作用域查找；失败返回 `NULL` 并设置错误（含非法签名、未知符号、`_Complex` 不支持等）。
- `weft_method_stub(w, signature, entry)`：针对给定 guest 入口 `entry` 和签名生成/复用宿主可调用桩（键为 `(entry, signature)`，不同入口即使签名相同也不串用）。线程安全；卸载或目标库 `dlclose` 归零后旧桩必须安全失败。
- `weft_dlinfo(w, handle, request, arg)`：支持 `RTLD_DI_LINKMAP`（通过 `arg` 返回链接映射信息）；其它不支持请求返回 `WEFT_ERR_UNSUPPORTED`；未知句柄返回错误。
- `weft_dlerror(w)`：返回该线程最近一次错误文本（只读、由引擎管理生命周期），无错误时返回 `NULL`。错误文本线程局部隔离。

**引用计数示例**：同一库连续 `dlopen` 两次，`dlclose` 一次后仍保持加载、符号可查；第二次 `dlclose` 后按卸载规则释放，随后可重新 `dlopen` 并重新执行构造。

### 3.3 `weft_dlsym` 原始地址警告

> **重要**：`weft_dlsym` 返回的是 **guest x86_64 地址**（guest 地址空间中的符号地址），**不是宿主 LoongArch64 可调用函数指针**。宿主直接调用它会导致跳转到错误指令/崩溃。

需要从宿主调用 guest 函数时，必须使用：

- `weft_dlsym_with_signature(w, handle, name, signature)`，或
- `weft_method_stub(w, signature, entry)`（当已有 guest 入口地址时）。

两者返回可在宿主侧像普通 C 函数指针一样调用的桩，由 ABI 编组层完成 LoongArch64 ↔ x86_64 转换。

### 3.4 宿主函数/数据注册与回调

```c
int weft_register_hostfunc(weft_ctx *w, const void *entry,
                           const char *name, const char *signature);
int weft_register_hostfunc_with_callback(weft_ctx *w, const void *entry,
                                         const char *name, const char *signature,
                                         const void *c_entry, const char *c_signature);
int weft_register_hostfunc_with_callback_arg(weft_ctx *w, const void *entry,
                                             const char *name, const char *signature,
                                             const void *c_entry, const char *c_signature,
                                             int callback_arg_index);
int weft_register_hostfunc_with_vaargs_policy(weft_ctx *w, const void *entry,
                                              const char *name, const char *signature,
                                              weft_vaargs_policy policy,
                                              char vaargs_type, int include_terminator);
int weft_register_hostdata(weft_ctx *w, const void *addr, const char *name);
int weft_unregister_hostfunc(weft_ctx *w, const void *entry, const char *name);
```

语义：

- `weft_register_hostfunc(w, entry, name, signature)`：注册宿主函数 `entry`（非 NULL），导出名字 `name`（非空）和签名 `signature`（合法签名）。引擎建立 x86 bridge 与宿主指针映射（`AddBridge` + `addAlternate`），使 guest 使用原始宿主函数指针或按名字解析都能调用到宿主管线。参数/返回值按签名在 x86_64 与 LoongArch64 之间编组。
- `weft_register_hostfunc_with_callback(...)`：用于变参宿主函数。固定签名需以 `V` 或单个尾部 `A` 表示变参（不可 `V` 与 `A` 混用）；调用时引擎调用宿主回调 `c_entry`（`c_signature` 需解析为 `vFpp` 形态；运行时签名回调返回完整 NBL 签名如 `iFiii`/`vFppp`，不能只给参数部分或带尾部 `V`），再按该签名编组并调用 `entry`。`ctx` 为最后一个命名固定参数值。
- `weft_register_hostfunc_with_callback_arg(...)`：从某个固定参数（如格式字符串）推导变参签名；`callback_arg_index` 是命名固定参数的 0-based 索引（尾部 `A` 本身不计入），引擎调用 `c_entry`（`ctx` 为对应固定参数值）获取完整运行时签名并按 `va_list`/变参规则执行。尾部 `A` 的 guest x86_64 va_list 会转换为宿主原生 va_list；转换支持标量/指针/整数/浮点（提升后），聚合体与 `long double` 在 va_list 内当前返回 `WEFT_ERR_UNSUPPORTED`。`with_vaargs_policy` 的 NULL 终止策略仅支持 `'p'`。
- `weft_register_hostfunc_with_vaargs_policy(...)`：按策略处理变参，如 `WEFT_VAARGS_NULL_TERMINATED`：指针参数列表以 NULL 结束；`vaargs_type` 指定变参元素类型字符；`include_terminator` 控制是否把终止符计入/传递。非法策略/类型返回错误。
- `weft_register_hostdata(w, addr, name)`：注册数据符号地址 `addr`（非 NULL）与名字 `name`（非空）；仅参与 guest 数据符号/GOT 重定位。**hostdata 不可调用**，若 guest 尝试把该地址作为函数调用应产生明确失败/诊断而不是跳转执行。
- 注册规则：
  - 同名同签名重复注册：成功复用现有条目；
  - 同一指针以不同签名注册、或同名以不同签名注册：返回 `WEFT_ERR_CONFLICT`；
  - 无效参数（NULL `w`/`entry`/`addr`、空 `name`、非法签名）返回 `WEFT_ERR_INVALID`/`WEFT_ERR_SIGNATURE` 且不写入注册表；
  - 注册表使用读写锁保护，允许 guest 执行期间并发查询与其它线程注册/注销其它符号。失败/成功后的错误文本通过上下文线程局部 `weft_dlerror` 获取（成功通常清除旧错误）。
- `weft_unregister_hostfunc(w, entry, name)`：注销函数条目（要求 `entry` 与 `name` 同时匹配已注册条目；未找到返回 `WEFT_ERR_NOT_FOUND`）。注销后：
  - 后续按名字的符号解析不再命中已注销条目（缺失则明确失败，不回退到已注销入口）；
  - 旧 bridge **不立即释放**，而是标记失效，防止 guest/JIT 缓存悬空访问（UAF）；guest 保留旧指针调用时应得到安全失败/可诊断错误，不产生 SIGSEGV。
  - 引擎卸载或相关库卸载后，关联注册状态与缓存被清理；之后重新 `weft_load` 可正常使用。
- 生效时机：`RTLD_NOW` 下 hostfunc 应在 `dlopen` 之前注册（重定位立即解析）；`RTLD_LAZY` 下后注册的函数在首次延迟绑定解析时可见（具体以 loader 实现与测试为准，文档建议始终在 `dlopen` 前注册以行为确定）。

### 3.5 符号解析优先级

guest 未定义符号及 GOT/PLT 重定位按以下顺序解析：

1. guest 已加载库；
2. hostfunc 注册表（函数）/ hostdata 注册表（数据）；
3. wrapped native 库；
4. emulated x86 库；
5. 明确失败（设置非空错误，包含缺失符号名与所属库名，不返回 0/随机地址）。

### 3.6 信号转发

```c
int weft_handle_signal(weft_ctx *w, int sig, siginfo_t *info, ucontext_t *uc);
```

> 头文件使用 `siginfo_t`/`ucontext_t`，调用方若使用严格 `-std=c11` 等模式，需像其它 POSIX API 一样在包含任何系统头前定义 `_POSIX_C_SOURCE=200809L` 或 `_GNU_SOURCE`；Weft 公共头不会自行定义 feature-test macro 污染调用方环境。

返回值约定（也适用于 `weft_engine_handle_signal`）：

- `WEFT_SIGNAL_HANDLED` (0)：引擎已处理该信号（例如交给 guest handler 或完成内部故障恢复），调用方不应再转发；
- `WEFT_SIGNAL_UNHANDLED` (1)：引擎未处理（含非 guest 故障、宿主上下文故障、guest 无 handler 的致命故障），调用方应转发给宿主原有信号处理链；引擎在可诊断时已写入日志/错误；
- `WEFT_SIGNAL_INVALID` (负值)：参数无效或上下文不可用。

用于 `host_dispatch_signal = 1` 模式（或宿主显式转发）：宿主把信号交给引擎处理，引擎按 guest 语义尝试处理；未处理时必须返回 `WEFT_SIGNAL_UNHANDLED`，不得吞掉宿主信号。默认配置下引擎自行管理同步异常 handler：初始化时保存原 handler、无法处理时链式转发给保存的宿主 handler（兼容 crashpad）、不触碰 `SIGUSR1`/`SIGTERM`、卸载时仅在当前 handler 仍为引擎 handler 时条件恢复原 handler。`w` 无效返回 `WEFT_SIGNAL_INVALID`（负值）。

**异步信号安全注意/限制**：

- `weft_handle_signal` 在参数与上下文有效、且引擎信号 hook 已解析（正常 `weft_load` 时已预解析）的快路径上不获取 dl_api/全局锁、不分配内存，可从信号 handler 调用并转发给引擎；但引擎内部处理与 guest 信号语义本身的异步信号安全性仍以引擎实现为准。
- 参数无效/上下文失效/引擎拒绝等错误诊断路径会写线程局部错误存储（涉及锁与格式化），**不是异步信号安全的**；不要在信号 handler 中依赖这些路径的 `dlerror` 或日志文本。
- 日志模块（`log_path` 文件写入）使用互斥锁；诊断日志不保证异步信号安全，不应当在信号 handler 内依赖日志输出。
- `weft_load` / `weft_unload` / `weft_dlopen` 等生命周期与加载 API 不是异步信号安全的，不得在信号 handler 中调用。

## 4. 签名语法

签名格式为 `<ret>F<args>`，例如：

- `iFii`：`int f(int, int)`
- `pFv`：`void *f(void)`
- `iFH{ii}`：`int f(struct { int; int; })`
- `iFH{i2}`：`int f(struct { int a[2]; })`
- `iFH{iH{i}}`：嵌套结构体
- `iFpV`：变参函数
- `iFppppA`：末尾为 `va_list` 参数

类型字符：

| 字符 | C 类型 | 说明 |
| --- | --- | --- |
| `v` | `void` | 仅用于返回类型或空参数 |
| `B` | `uint8_t` | 无符号 8 位（C `_Bool` 值可用此传递，0/1） |
| `b` | `int8_t` | 有符号 8 位 |
| `S` | `uint16_t` | 无符号 16 位 |
| `s` | `int16_t` | 有符号 16 位 |
| `I` | `uint32_t` | 无符号 32 位 |
| `i` | `int32_t` | 有符号 32 位 |
| `L` | `uint64_t` | 无符号 64 位 |
| `l` | `int64_t` | 有符号 64 位 |
| `p` | 指针 (`void *` 等) | |
| `f` | `float` | 变参默认提升为 `double` |
| `d` | `double` | |
| `D` | `long double` | x86 80-bit ↔ LA binary128 按值转换 |
| `H{...}` | 结构体 | 成员类型连续书写，支持嵌套 |
| `U{...}` | 联合体 | 成员共享存储 |
| `V` | 变参（variadic） | 用于函数固定签名尾部；配合运行时签名/策略 |
| `A` | `va_list` | 布局转换与参数传递 |
| `<type><N>` | 数组计数，如 `i2`、`p4` | 用作结构体成员时表示 `type[N]` |

限制与错误：

- `_Complex` 类型 `C1`/`C2`/`C3` **不支持**，解析返回 `WEFT_ERR_UNSUPPORTED` 并给出明确错误信息。
- 非法签名（缺少 `F`、未知类型字符、未闭合括号、错误数组计数等）不得 abort/崩溃宿主，API 返回 NULL/错误并设置可读 `weft_dlerror`。
- 顶层数组计数（返回类型或函数参数位置，如 `i2Fi`、`iFi2`）被拒绝并返回 `WEFT_ERR_SIGNATURE`；数组计数只允许用于结构体/联合体成员。
- `A`（va_list）只允许作为最后一个参数、不可出现多个，也不可与 `V` 混用；`A` 不可作为返回类型。
- 布局按 x86_64 SysV ABI；无法支持的布局组合明确返回不支持错误，不静默错误调用。
- `D` 不做原始位拷贝，按数值转换处理 NaN/Inf/-0/舍入；直接 `D` 标量参数/返回值支持，但**含 `long double` 的聚合体**（如 `H{D}`）当前在宿主流用桩/ffi/va_list 转换路径返回 `WEFT_ERR_UNSUPPORTED`（不做静默位拷贝）。

## 5. 内部引擎 API（概要）

`include/weft_engine.h` 定义供 `libweft.so` 使用的引擎层，不属于面向应用的主 API：

- `weft_guest_regs`：完整 guest 寄存器现场（通用寄存器、`rip`、`rflags`、`xmm[16][2]`）。
- `weft_engine_config`：与 `weft_config` 对应字段。
- `weft_engine_init(const weft_engine_config *cfg, weft_engine **out)` / `weft_engine_cleanup(weft_engine *e)`。
- `weft_engine_dlopen/dlsym/dlclose/dlinfo/dlerror`：底层加载接口。
- `weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)`：按寄存器上下文执行 guest 入口。
- `weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry, const char *signature, uint32_t token)`：生成宿主函数指针的 guest 可调用 bridge。
- `weft_engine_set_symbol_resolver`：已实现的符号解析 hook（回调原型见 `weft_engine_symbol_resolver_fn` / `weft_symbol_kind`：FUNC/DATA/UNKNOWN；FUNC 命中后应用 `getAlternate` bridge，DATA 不应用）。
- `weft_engine_set_callback_dispatcher` / `weft_engine_invalidate_callback_bridge`：宿主回调通用 dispatcher 注入与 bridge 失效（4.5/4.7 使用；X87 返回通过 `WEFT_ENGINE_CALLBACK_X87_RETURN` 标志与 `x87_ret` 传回）。
- `weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info, ucontext_t *uc)`：引擎信号处理（返回值见 3.6）。

## 6. 内存、所有权与安全边界

- **共享地址空间**：guest 与宿主运行在同一进程地址空间。Weft 限制 guest `mmap`/`mprotect`/`munmap`/`brk` 到受控区域并拒绝 `MAP_FIXED` 覆盖宿主映射，但**不是安全沙箱或恶意代码隔离边界**；不可用于运行不受信任的任意 guest 代码。
- **分配器所有权**：guest 通过 guest 堆/分配器返回的指针（如 `FreeStr` 返回的字符串）必须由对应 guest 分配器释放（guest `free`），不可用宿主 `free` 释放；宿主分配并传给 guest 的内存按同样原则管理。
- **`inout` 指针**：guest 传入的指针仅在调用期间有效；跨回调/异步线程使用时调用方需保证生命周期。
- **错误与诊断**：错误文本线程局部；崩溃诊断日志包含 guest PC、所属 ELF 路径、符号与偏移。

## 7. 当前实现状态与已知限制

本仓库公开 API 与引擎层已落地并通过端到端集成（包括 `weft_load/unload`、动态加载、签名调用桩、hostfunc/hostdata 回调、信号转发、线程/TLS、退出策略、内存边界、fork/zygote、NBL compat 层、真实 `libbrowserengine-x86_64.so` smoke/soak）：

- 产物：`build/libweft.so`（导出 16 个公开 `weft_*` API）与 `build/libweft-engine.so`（GLOBAL/WEAK 导出仅 `weft_engine_*`，另有少量被 version script 本地化的 `t calloc/free/dlopen/dlsym` glue 条目不可 dlsym 解析）。`libweft.so` 通过 `$ORIGIN/libweft-engine.so` 的显式 `dlopen`（或已链接的强符号）解析引擎接口，不对 `libweft-engine.so`/`libbox64.so`/NBL 库产生 `DT_NEEDED`；宿主仅用 `dlopen("libweft.so")` 加载即可工作。
- 生命周期：每次 `weft_load` 返回独立上下文句柄并共享单进程引擎引用计数，最后一次 `weft_unload` 触发引擎清理；卸载路径协调关闭该上下文仍持有的 loader 句柄、销毁 callback 注册表并失效/切换 engine resolver/dispatcher、隔离（quarantine）旧签名调用桩、销毁 dl_api 错误/句柄槽与 fork 状态。旧句柄/旧桩/旧 hostfunc 指针调用安全失败。
- 线程/调度：`src/runtime/thread.c` 的嵌套深度 guard 已接入引擎调用桩路径与 callback dispatcher（超过上限返回 `WEFT_ERR_BUSY` 并在上下文记录可读错误）；每个上下文维护 `weft_fork_state`，guest 调用期间累计 worker 计数，fork 子进程自动重置为非创建者/worker=0 并重置 loader/callback/signature/dl_api/signal/log/registry/fork 等模块锁；上下文与 fork 用户回调仍应避免在持有 Weft 生命周期锁时重入 Weft API（详见 architecture 7.5）。
- x87 / long double：LA64 `!HAVE_LD80BITS` 下 box64 以 raw 80-bit 缓存 + host binary128 实现 x87 算术与精度/舍入控制，LA64 dynarec 对 x87 指令回退解释器以保证 80-bit 精度（x87 密集路径性能会下降）；`weft_engine_call` 重入保存/恢复完整 x87/MXCSR 状态。已知边缘限制（如部分 x87 异常标志/transcendental 细节、`HAVE_LD80BITS` 路径 PC 窄化）见 docs/architecture.md。
- 测试状态：`ctest --test-dir build --output-on-failure` 全通过（17/17）；`tests/initial/run_all.sh` 14/14 suites 全 PASS（`isa.tls_local_exec` 因 x86_64 工具链拒绝 DSO 中 `R_X86_64_TPOFF32` 而按约定 `[SKIP]`）；`tests/compat/test_nbl_shim_swap.sh`、`tests/real/run_browser_engine.sh --smoke`（dynarec=0/1）与 `--soak --duration 30`（Xvfb，临时 HOME）通过；legacy exit 红证保留在 `docs/spikes/exit-legacy-repro.md`（不纳入普通 `run_all.sh` suite 列表）。
- 已知限制：
  - guest 与宿主共享地址空间，Weft 不是安全沙箱；guest 内存边界仅防止误覆盖宿主映射；
  - 异步信号安全边界见 3.6：`weft_handle_signal` 有效快路径只做无锁 live-slot 表查询与原子函数指针读取，不做堆分配/不获取 dl_api 锁；但首次引擎解析回退、错误记录路径、日志和生命周期 API 不是异步信号安全的；信号 handler 中的 `weft_ctx_is_live` 使用 4096 槽锁无关表（槽满极端情况另见架构说明）；
  - 卸载后的上下文句柄以 tombstone 形式保留地址身份（避免旧指针与新上下文混淆/UAF）；被隔离的旧签名调用桩的闭包 trampoline 永久保留以保证旧函数指针安全失败，因此反复创建/卸载调用桩或 ctx 会保留少量进程内存（ctx 墓碑、闭包页/记录、stale 错误节点），这是有意的安全取舍；
  - 单进程单引擎：首个成功 `weft_load` 的配置决定共享引擎配置，后续并发/重复 load 共享该引擎配置并递增引用计数；
  - 真实库 `global_init` 会 guest fork+execve 启动 x86 `netdisk_service`，嵌入式 Weft 无 x86 可执行入口（Non-goal），当前 runner 识别该 re-exec 并退出 126，真实 Electron 后台服务需外部托管/后续 CLI 集成；
  - 含 `long double` 的聚合体（`H{D}`）在 stub/ffi/va_list 路径明确返回 `WEFT_ERR_UNSUPPORTED`；host→guest 变参 `V/A` 静态桩不支持；IFUNC eager fixup 仅处理常见 JUMP_SLOT/GLOB_DAT/64 且受限上限/按名匹配，IRELATIVE 等边缘形式未完整覆盖（见 docs/architecture.md）。
