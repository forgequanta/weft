# Weft API 契约

本文档描述 Weft 公开 C API 的契约（公开层）及必要的实现边界说明，字段与函数原型以
`include/weft.h`、`include/weft_types.h` 为准；内部引擎接口（`include/weft_engine.h`、
`include/weft_engine_protocol.h`）与实现细节在文末“内部接口与实现边界”一节仅作概要说明，
不属于面向应用的稳定 API。

所有公开符号使用 C ABI（`extern "C"` 保护），公开 API 使用 `weft_` 前缀并显式接收
`weft_ctx *w`。除特别说明外：

- 返回指针的 API 失败返回 `NULL`；
- 返回 `int` 的 API 成功返回 `WEFT_OK`（0），失败返回 `weft_status` 负值错误码；
- 失败时可通过 `weft_dlerror(w)` 获取线程局部的可读错误文本（读取后消费，符合 POSIX
  `dlerror` 习惯）；
- 参数需要合法非空（除特别声明允许 `NULL` 的配置指针、`RTLD_DEFAULT` 伪句柄与
  `weft_dlerror(NULL)` 等）；非法参数返回错误而不是崩溃。

## 0. 总原则：Bridge 透明与 Linux 生命周期

1. **bridge 透明**：注册并调用宿主函数时，guest 经 bridge 观察到的参数传递、返回值、
   错误传播、重入与 ABI 结果，与按同一签名直接调用宿主函数一致。bridge 只做 ABI
   适配，不引入不同于普通 Linux 函数指针的额外生命周期或兜底语义；除明确的签名不支持、
   参数非法或注册冲突错误外，不得因经过 bridge 改变调用结果。
2. **函数指针/handle/上下文只在目标有效期内有效**：
   - `weft_unregister_hostfunc` 立即移除注册与符号解析可见性（后续按名字解析失败）；
     调用方必须在注销前保证没有在途或后续分发仍使用该入口；
   - 最后一次成功 `weft_dlclose` 释放目标库/引用，最后一次成功 `weft_unload` 释放上下文；
   - 注销/卸载成功后，旧 guest 回调指针、旧 bridge、旧调用桩、旧 handle 与旧 `weft_ctx *`
     立即失效；再次使用属于调用方未定义行为（UB），可能崩溃。系统不承诺检测、等待、
     安全失败、可诊断错误或约定零值，也不为其保留永久记录。
3. **调用方负责生命周期顺序**：最后一次 `weft_unload`、最终 `dlclose` 或注销操作必须
   在调用方已保证无并发 guest 调用、回调或信号处理使用目标时执行；与调用/回调/信号/
   其它线程重叠属于调用方 UB，不返回 `WEFT_ERR_BUSY` 协商，也不等待在途调用。
4. **合法并发下的内部线程安全**：多线程调用 guest、并发注册/查询/注销不同 hostfunc
   条目、加载不同库、引用计数、foreach/prune 安全快照与锁外回调仍由内部锁/引用计数
   保护，不产生内部数据竞争、UAF 或死锁。单个条目的注销与分发重叠、同一条目的并发生命
   周期冲突仍由调用方顺序保证。
5. **不是安全沙箱**：guest 与宿主共享同一 Linux 进程地址空间；Weft 的内存边界用于防止
   guest 经 libc/syscall 路径误伤宿主映射，不是恶意代码隔离边界（见第 6 节）。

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
| `WEFT_ERR_UNSUPPORTED` (-4) | 当前不支持的特性（`_Complex`、不支持的 `dlinfo` 请求、不支持的布局/签名组合等） |
| `WEFT_ERR_BUSY` (-5) | 合法并发/重入冲突的防御性拒绝（例如同一上下文的 `weft_unload` 清理重入、同一 handle 正在关闭或解析、同路径 pending open 冲突、嵌套调用深度超限）。**不是卸载等待/在途调用协商协议**，不会因其它线程在调用 guest 而等待或返回 BUSY |
| `WEFT_ERR_NOT_INIT` (-6) | 引擎/上下文未初始化、已卸载，或卸载/关闭期间新公开入口被拒绝 |
| `WEFT_ERR_IO` (-7) | I/O 或文件打开失败（如日志路径、库文件读取） |
| `WEFT_ERR_SIGNATURE` (-8) | 签名语法或语义非法 |
| `WEFT_ERR_CONFLICT` (-9) | 注册冲突（同指针/同名不同签名、kind 冲突等） |

错误文本为线程局部有界存储：每个线程只有全局槽（`w == NULL`）与当前上下文槽两个固定
槽位，按 `NULL`/非 `NULL` 选择，不按任意指针建表、不创建永久全局节点、不随伪造/已卸载
指针调用增长。错误槽是线程局部状态，其它线程各自独立；`weft_load` 成功时清除当前线程
的旧槽，避免把上一代错误带入新实例。对已卸载/伪造上下文指针的再次使用属于调用方 UB，
不承诺安全返回；但错误读取本身不会解引用上下文指针。

## 2. 配置与枚举

### 2.1 `weft_config`

```c
#define WEFT_ABI_VERSION 1u

typedef struct weft_config {
    const char   *library_paths;        /* NULL/空使用默认路径 */
    int           dynarec;              /* 0=解释器, 1=dynarec, -1=默认 */
    int           trace;                /* 0/1 */
    const char   *log_path;             /* NULL=stderr/无文件 */
    weft_exit_policy exit_policy;       /* 默认 WEFT_EXIT_LINUX */
    int           host_dispatch_signal; /* 0/1 */
    size_t        guest_stack_size;     /* 0=默认(32MB) */
    size_t        struct_size;          /* 必须为 sizeof(weft_config) */
    uint32_t      abi_version;          /* 必须为 WEFT_ABI_VERSION */
} weft_config;
```

| 字段 | 默认值（`weft_load(NULL)`） | 说明 |
| --- | --- | --- |
| `library_paths` | `NULL`/空/纯空白 → 文档默认搜索集 | 显式冒号分隔库搜索目录；显式配置时仅与 ELF RPATH/RUNPATH/`$ORIGIN` 配合，不追加主机默认目录、不读取宿主 loader 环境；详见 2.4 |
| `dynarec` | `-1`（默认，引擎选择） | `0`=仅解释器，`1`=dynarec，`-1`=默认；其它值非法 |
| `trace` | `0` | `0`/`1` 跟踪开关；其它值非法 |
| `log_path` | `NULL` → stderr/不写文件 | 日志输出路径 |
| `exit_policy` | `WEFT_EXIT_LINUX` | 退出策略，见 2.2 与 `docs/exit.md` |
| `host_dispatch_signal` | `0` | `0`=引擎管理同步异常并按 guest 修改保存/恢复信号 disposition；`1`=不安装 engine handler，由宿主显式转发给 `weft_handle_signal`；其它值非法 |
| `guest_stack_size` | `0` → 默认 32MB | 每线程 guest 栈可用大小；显式值范围 64 KiB..1 GiB（按宿主页对齐并保留 guard 页），越界/非法返回 `NULL` + 错误；guest 线程属性尺寸受同一 1 GiB 上限校验 |
| `struct_size` | `sizeof(weft_config)` | ABI 握手字段；显式配置必须等于当前结构尺寸，否则 `weft_load` 返回 `NULL` |
| `abi_version` | `WEFT_ABI_VERSION`（当前为 `1`） | ABI 版本字段；显式配置必须等于 `WEFT_ABI_VERSION`，否则 `weft_load` 返回 `NULL` |

`weft_load(NULL)` 等价于上表默认值，并自动填充 `struct_size`/`abi_version`。显式传入
`cfg != NULL` 时必须先设置 `cfg->struct_size = sizeof(*cfg)` 与
`cfg->abi_version = WEFT_ABI_VERSION`。配置字符串在 `weft_load` 返回后由上下文持有独立
副本，调用方可在返回后释放/修改原字符串。配置校验失败时 `weft_load` 返回 `NULL` 并
记录可读错误，不崩溃。

### 2.2 退出策略 `weft_exit_policy`

```c
typedef enum {
    WEFT_EXIT_LINUX = 0,        /* 默认，Linux 语义 */
    WEFT_EXIT_PARK = 1,         /* 调试：挂起调用线程 */
    WEFT_EXIT_RETURN_ERROR = 2  /* 调试：记录错误并返回 */
} weft_exit_policy;
```

- `WEFT_EXIT_LINUX`（默认）：guest `_exit`/`_Exit` 直接终止整个进程且不执行 guest
  atexit/fini/TLS cleanup；guest `exit(code)` 在调用线程执行 guest per-ELF/context-wide
  cleanup 后调用宿主 `exit(code)`，不调用 box64 全局销毁。并发 `exit`/`__cxa_finalize(NULL)`
  通过清理锁与进程级 gate 串行/等待在途清理，不提前截断或重复执行；同线程回调内重入
  `exit` 直接终止、不重跑清理。
- `WEFT_EXIT_PARK`：调试用。guest `exit` 使调用线程进入 `usleep(1000000)` 循环挂起，
  不清理、不终止进程；调用方需自行终止进程/线程。
- `WEFT_EXIT_RETURN_ERROR`：调试/测试用。记录可读诊断并返回调用方，不清理、不终止进程；
  guest 会继续执行后续路径，不应用于生产。
- `_exit`/`_Exit` 在三种策略下均直接终止进程，不执行 guest atexit/`__cxa_atexit`/fini/TLS
  cleanup，不受 PARK/RETURN_ERROR 影响。完整退出契约、红→绿证据与限制见 `docs/exit.md`。

### 2.3 变参策略 `weft_vaargs_policy`

```c
typedef enum {
    WEFT_VAARGS_NONE = 0,
    WEFT_VAARGS_NULL_TERMINATED = 1
} weft_vaargs_policy;
```

- `WEFT_VAARGS_NONE` (0)：无特殊变参终止策略（需配合运行时签名回调或显式签名）。
- `WEFT_VAARGS_NULL_TERMINATED` (1)：变参部分以 NULL 指针结尾；仅支持 `vaargs_type='p'`
  与 `V` 尾签名，由 `include_terminator`（0/1）控制是否把终止符计入/传给宿主回调。该限制
  在注册阶段校验：`vaargs_type` 为其它类型直接返回 `WEFT_ERR_UNSUPPORTED`，不创建注册
  条目/bridge；`WEFT_VAARGS_NONE` 要求 `vaargs_type==0` 且 `include_terminator==0`。

### 2.4 Loader 搜索路径、分类策略与 ELF/IFUNC 限制

**搜索路径**

- 显式 `library_paths`（非 `NULL` 且至少含一个非空项）：按 `:` 拆分，trim 每项首尾空白
  并忽略空项；显式目录是唯一非 ELF 搜索源，只与 guest ELF 自身的
  `DT_RPATH`/`DT_RUNPATH`/`$ORIGIN`/`${ORIGIN}` 配合，不追加主机默认目录，也不会因显式项
  全部无效/超长而回退默认集合。
- `library_paths` 为 `NULL`/空串/纯空白/全空项时使用默认搜索集：
  - 相对路径：`.:lib:lib64:x86_64:bin64:libs64`；
  - 主机默认目录（仅存在时加入）：`/lib/x86_64-linux-gnu`、
    `/usr/lib/x86_64-linux-gnu`、`/usr/x86_64-linux-gnu/lib`、
    `/usr/lib/box64-x86_64-linux-gnu`、`/opt/box64/lib64`、
    `/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu`、
    `/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu`。
- 超长显式路径条目（长度 `>= 4095`，超过内部路径缓冲安全上限）会被跳过并写诊断日志；
  其它有效显式项仍生效。
- 宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD`/`BOX64_*`/`SDL_VIDEO_GL_DRIVER` 不参与 Weft 的
  搜索或 wrapped/emulated 分类决策；引擎初始化只清除内部派生值，不修改宿主环境变量；
  guest 可见 `environ`/`envp` 仍保留宿主环境，但不作为库搜索或分类来源。
- 已知宿主边界：wrapped 宿主库最终仍由宿主 glibc `dlopen` 装载，可能受进程启动时宿主
  loader 环境/系统搜索配置影响；Weft 保证 guest 依赖路径解析和类别选择不被上述环境变量
  改变。
- 支持 `DT_NEEDED` 递归依赖、`DT_RPATH`/`DT_RUNPATH` 与 `$ORIGIN`、TLS 四模型、weak
  符号、符号版本、copy relocation、构造/析构与 `STB_GNU_UNIQUE` 保护。

**wrapped/emulated 单一策略路径**

- 每个库只经过一条显式策略路径选择 wrapped native 或 emulated x86：核心通过内部策略
  回调安装分类决策，box64 加载器只按返回类别执行对应一条加载路径；wrapped 加载/符号
  失败不静默回退到另一类别。
- 不提供公开的强制 wrapped/emulated 分类配置、`optional_*` 或隐式 fallback 配置。默认
  分类表与默认搜索集由根级共享头（`include/weft_default_policy_table.h`）作为单一
  来源，Weft loader 与引擎无 hook 时的内置默认表引用同一份定义，不能手工分成两份漂移。
- 默认 wrapped 表共 **75 个精确 `.so` token**：
  - 基础系统库：`libc.so`、`libm.so`、`libpthread.so`、`libdl.so`、`librt.so`、
    `ld-linux-x86-64.so`、`libresolv.so`、`libutil.so`、`libanl.so`、`libcrypt.so`、
    `libnsl.so`、`libmvec.so`、`libatomic.so`、`libbsd.so`；
  - X11：`libX11.so`、`libXext.so`、`libXrender.so`、`libXrandr.so`、`libXfixes.so`、
    `libXcursor.so`、`libXi.so`、`libXinerama.so`、`libXxf86vm.so`、`libXft.so`、
    `libXss.so`、`libXpm.so`、`libXau.so`、`libXdmcp.so`、`libX11-xcb.so`、
    `libXtst.so`、`libXt.so`、`libXaw.so`、`libXcomposite.so`、`libXdamage.so`、
    `libXpresent.so`、`libXmu.so`、`libSM.so`、`libICE.so`；
  - xkb/xcb 显式表项：`libxkbcommon.so`、`libxkbcommon-x11.so`、`libxkbfile.so`、
    `libxkbregistry.so`、`libxcb.so`、`libxcb-cursor.so`、`libxcb-xfixes.so`、
    `libxcb-shape.so`、`libxcb-shm.so`、`libxcb-randr.so`、`libxcb-present.so`、
    `libxcb-image.so`、`libxcb-keysyms.so`、`libxcb-xtest.so`、`libxcb-glx.so`、
    `libxcb-dri2.so`、`libxcb-dri3.so`、`libxcb-icccm.so`、`libxcb-util.so`、
    `libxcb-res.so`、`libxcb-sync.so`、`libxcb-xinerama.so`、`libxcb-xinput.so`、
    `libxcb-xkb.so`（固定表项，不是 wildcard）；`libxcb-render.so` 与
    `libxcb-render-util.so` 归 emulated（box64 wrapped 导出集不完整，缺少 `libcairo`
    需要的 `xcb_render_composite_glyphs_*` 等）；
  - GL/音频/Vulkan/tcmalloc：`libGL.so`、`libGLX.so`、`libGLX_nvidia.so`、
    `libEGL.so`、`libGLESv2.so`、`libGLU.so`、`libOpenGL.so`、`libasound.so`、
    `libpulse.so`、`libpulse-simple.so`、`libpulse-mainloop-glib.so`、
    `libvulkan.so`、`libtcmalloc_minimal.so`。
- 其余所有 x86 库（应用自带库、`libstdc++.so.*`、`libgcc_s.so.*`、未列出的库）归
  emulated。版本匹配严格：token 只匹配相同 basename，或 basename 后接一个/多个
  `.<digits>` 段（`libc.so.6` 命中 `libc.so`；`libc.so.6.bad`、`libc.so.6x`、`libc`
  均归 emulated）。

**IFUNC、ELF 解析与 resolver 错误语义**

- IFUNC eager fixup 在 `weft_dlopen` 的 `RTLD_NOW` 或真实 link_map 链中任一 guest ELF
  含 `DT_BIND_NOW`/`DF_BIND_NOW`/`DF_1_NOW` 时执行；收集真实 link_map 链（含依赖）中的
  IFUNC/重定位槽。容量上限为 `link_map=4096`、IFUNC 记录 `65536`，超限明确返回错误，
  不静默截断。
- 记录与修补按对象 base、符号名、resolver 与 `is_irelative` 区分：普通
  `JUMP_SLOT`/`GLOB_DAT`/`64` 使用 `old=resolver+addend`、`new=impl+addend`；
  `R_X86_64_IRELATIVE` 使用 `old=resolver`、`new=impl`。IRELATIVE 槽若在收集阶段已不是
  resolver，则跳过记录、不二次调用 resolver；普通 IFUNC 符号仍在每次 eager fixup 调用
  resolver，仅写入阶段当前槽已等于 impl 时跳过写入；当前没有跨 `weft_dlopen` 的
  resolver 结果缓存（已知限制）。支持同名多库/父库依赖 IFUNC、跨页 GOT 槽与 IRELATIVE；
  跨页写经受控 guest 内存写回调临时启用/恢复页权限并同步保护树。
- resolver 在 loader 锁外调用；失败使 `weft_dlopen` 失败、按普通清理回滚已加载 handle
  并设置 `weft_dlerror`，不留下半修补状态。
- ELF 元数据/版本/图分析基于 ELF64 program header + `PT_DYNAMIC`，无节头（sstrip）库
  仍可解析；畸形、IO 错误、越界、依赖循环或超限返回负错误，不静默成功。当前资源上限：
  单文件 `512 MiB`；`PT_LOAD` 段 `128`；`PT_DYNAMIC` 项 `8192`；dynsym `1<<20`；符号图
  深度 `512`、visited `4096`；`DT_VERNEEDNUM` 与单条 `vn_cnt` `4096`；版本诊断
  `DT_NEEDED` 上限 `4096`；依赖版本缺失时 `weft_dlerror` 尽量列出所需版本/库名。
- Resolver 硬错误（类型/种类冲突、注册冲突、解析失败等非 `NOT_FOUND`）立即终止当前
  重定位并保留 symbol/请求库/reason 诊断，不继续其它 scope、不 fallback wrapped/emulated；
  仅 `kind == WEFT_SYM_KIND_FUNC` 应用 hostfunc bridge，`DATA`/`UNKNOWN`（含 guest
  `dlsym` 命中 hostdata）保留原始数据地址，hostdata 作为函数解析返回冲突失败；缺失符号
  失败在 `weft_dlerror` 中包含请求库名与符号名。已知限制：box64 内部
  `dlprivate_t.last_msg` 固定 `ERROR_LEN=512` 字节上限，超过 512 字节的极长诊断仍会
  截断（Weft loader 错误仍带路径/操作上下文）。

## 3. 公开 API 原型与语义

### 3.1 生命周期

```c
weft_ctx *weft_load(const weft_config *cfg);
int       weft_unload(weft_ctx *w);
```

生命周期遵循**进程级单例 `weft_ctx` 引用计数**契约：

- `weft_load(cfg)`：`cfg == NULL` 使用默认配置；显式配置先做 `struct_size`/`abi_version`
  ABI 校验与字段范围/深比较校验。首次成功 load 初始化引擎并返回持久单例 handle；之后
  相同配置（所有字段及 `library_paths`/`log_path` 字符串内容完全一致）返回**同一
  `weft_ctx *` 指针**并递增引用计数，不重复初始化引擎/日志。配置与活动上下文不一致时
  返回 `NULL`，设置含 `configuration conflict`/`mismatch` 的可读错误，已有活动上下文
  保持不变。
- `weft_unload(w)`：释放一个引用。非最后引用仅递减计数并返回 `WEFT_OK`；最后引用在
  调用方已保证静默（无并发 guest 调用、回调、信号处理或其它 Weft API 使用该上下文）
  的前提下执行单次清理并释放资源。
- **旧句柄与持久地址复用**：最后一次成功 `weft_unload` 后旧指针失效（liveness 清除）；
  下一次成功 `weft_load` 复用同一地址作为新实例。该模型**不提供跨 unload/reload 的
  ABA/generation-token 区分保证**：保存的旧 `weft_ctx *` 不能在重载后继续使用，再次
  使用属于调用方 UB；必须重新通过 `weft_load` 获取句柄。`weft_unload(NULL)` 返回
  `WEFT_ERR_INVALID`；对未知/已卸载上下文调用 `weft_unload` 返回错误并写可读诊断，
  不因伪造地址创建永久状态或解引用旧上下文。
- **无 active pin/BUSY 卸载协商**：不维护活动调用计数、不等待在途调用，也不通过
  `WEFT_ERR_BUSY` 协商卸载。最后一次 `weft_unload` 在调用方静默前提下直接执行清理；
  与调用/回调/信号处理重叠、或在回调内重入最终 `weft_unload`，属于调用方顺序错误
  （UB）或同线程重入被防御性拒绝为 `WEFT_ERR_BUSY`；不要求系统检测、等待或安全失败。
  清理开始后上下文处于 `UNLOADING` 状态：新公开解析/加载/注册入口被拒绝（返回
  `NULL`/`WEFT_ERR_NOT_INIT` 等明确错误，或按接口语义返回 `WEFT_SIGNAL_INVALID`），
  清理期间的 guest fini/TLS 回调仍按内部回调生命周期规则合法执行。
- **清理顺序（公开契约视角）**：
  1. 先阻止本次关闭目标的新解析入口，再执行 guest 库清理/卸载 DSO（包括
     `__cxa_atexit`/`__cxa_exit`、fini 与 owner 线程 TLS 析构），期间 guest fini/TLS 回调
     仍能看到仍有效的 callback/resolver 状态；
  2. 确认库关闭成功后，释放对应调用桩、callback bridge/注册表状态与上下文模块状态
     （signature、fork、dl_api/error 状态），最后清理引擎上下文；
  3. 清理后释放注册表、bridge 记录与关联缓存，不泄漏；后续重新 `weft_load` 正常。
  - 若 guest DSO 的关闭失败，仍有效的 handle/库及其解析可见性与既有调用桩保持有效
    （见 3.2）；最终上下文清理按 best-effort 完成并失效上下文。有效上下文的
    `weft_runtime_ctx_teardown` 返回 `WEFT_OK`，`weft_loader_ctx_destroy` 不回报
    per-handle `dlclose` 失败并直接释放 loader 状态；不宣称回报 teardown 错误状态，也不
    留下半 torn 的 live 上下文。
- **错误与关闭期间调用**：清理开始后的新公开入口按接口返回类型拒绝（指针 API 返回
  `NULL`、`int` API 返回错误码、`weft_handle_signal` 返回 `WEFT_SIGNAL_INVALID` 并写
  诊断）；清理期间 `weft_dlerror` 可安全重入；清理线程内重入 `weft_load` 被拒绝并写
  错误而不死锁；其它线程并发的 `weft_load` 等待清理完成后继续。

**迁移说明**：

1. 不要把每次 `weft_load` 当独立上下文或配置命名空间；活动期间重复 load 共享单例引擎，
   配置不一致返回 `NULL` + 冲突错误。
2. 不要依赖 `weft_unload` 返回 `WEFT_ERR_BUSY` 作为“仍有在途调用，稍后重试”协议；调用
   方必须在最终 unload 前自行停止/汇合所有 guest 调用、回调与信号处理。
3. 不要在 unload 后长期缓存旧 `weft_ctx *` 或旧调用桩/回调指针；卸载/注销后使用属 UB。
4. 显式构造 `weft_config` 的代码必须设置 `struct_size = sizeof(cfg)` 与
   `abi_version = WEFT_ABI_VERSION`；旧布局会被 ABI 握手拒绝。

**单例/引用计数示例**：

```c
weft_config cfg = {0};
cfg.library_paths = "/opt/weft/lib";
cfg.exit_policy = WEFT_EXIT_LINUX;
cfg.struct_size = sizeof(cfg);
cfg.abi_version = WEFT_ABI_VERSION;

weft_ctx *w1 = weft_load(&cfg);
weft_ctx *w2 = weft_load(&cfg);          /* w2 == w1，引用计数=2 */
weft_config other = cfg;
other.library_paths = "/opt/weft/other";
weft_ctx *bad = weft_load(&other);        /* NULL + configuration conflict */

weft_unload(w1);                          /* 仅递减引用 */
/* 调用方先汇合所有 guest 调用/回调/信号处理 */
int rc = weft_unload(w2);                 /* 最后引用：静默前提下执行清理 */
/* rc == WEFT_OK 后 w1/w2 均失效；后续 weft_load 会复用同一地址作为新实例 */
```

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

- `weft_dlopen(w, path, flags)`：加载 x86_64 ELF 共享库（或按 2.4 唯一策略选择
  wrapped/emulated），支持 `RTLD_NOW`/`RTLD_LAZY`/`RTLD_LOCAL`/`RTLD_GLOBAL`/
  `RTLD_NOLOAD`/`RTLD_DEEPBIND`/`RTLD_NODELETE`。`path == NULL` 或空字符串返回代表
  全局/主程序作用域的引用计数伪句柄（不加载新库；`dlsym` 按全局作用域解析）。成功返回
  句柄；失败返回 `NULL` 并设置 `weft_dlerror`（缺失/冲突符号、resolver 硬错误、IFUNC
  eager fixup 失败、版本需求缺失、畸形/超限 ELF 等均返回明确错误，不返回野指针/半加载
  状态）。支持 `DT_NEEDED` 递归依赖、`DT_RPATH`/`DT_RUNPATH` 与 `$ORIGIN`、构造/析构、
  `RTLD_NOW` 及任一依赖带 BIND_NOW 时的 IFUNC/IRELATIVE eager fixup。搜索路径与分类
  策略见 2.4。
- `weft_dlclose(w, handle)`：减少库引用计数；同一库重复 `dlopen` 共享句柄并维持库引用/
  依赖引用，直到最后一个引用归还才进入最终卸载。归零时执行清理（guest
  `__cxa_atexit`/`.fini_array`/`.fini`、移除该 ELF 注册的 atfork 项、清理 JIT block、
  解除映射）；guest `pthread_atfork`/`__register_atfork` 项按回调或 `dso_handle` 的 ELF
  归属移除，`RTLD_NODELETE` 或多引用库在仍有引用时保留 atfork/构造/析构直到最终卸载。
  `RTLD_NODELETE` 库保持映射/符号可解析/可调用，`dlclose` 只减引用；`RTLD_NOLOAD` 未加载
  时返回 `NULL` 并报错、加载后不重新加载而返回已有句柄。`dlopen(NULL)` 返回的全局伪句柄
  按上下文引用计数关闭（归零后再次关闭返回 `WEFT_ERR_NOT_FOUND`）；未知/已关闭/伪造
  句柄返回错误。
  - **关闭成功才失效调用桩**：最终关闭成功后，归属该 handle 的显式调用桩与该上下文中的
    相关 bridge/注册状态被释放，旧指针立即失效（再调用属 UB）；非最终关闭、关闭无关库或
    共享依赖仍被其它 owner 引用，不使仍有效库的调用桩失效。`RTLD_DEFAULT` 全局查找创建的
    调用桩不随首个 root handle 或伪句柄关闭失效，仅在目标映射真实卸载（或上下文卸载/
    全局清理）时按实际卸载归属清理。
  - **关闭失败保留有效对象**：若最终关闭过程中引擎 `dlclose` 返回失败且 handle/库仍保持
    加载有效，则恢复其解析可见性，既有调用桩保持有效并可继续正常调用，不得因失败的关闭
    尝试提前释放/失效。该失败尝试不消耗调用方的有效使用权限。
  - **并发顺序责任**：最终 `dlclose` 必须由调用方保证目标库无其它线程调用/使用，且无
    并发最终 unload；重叠属 UB。内部对同一 handle 的并发关闭/解析、同路径 pending open
    等冲突可能防御性返回 `WEFT_ERR_BUSY`（不等待、不保证安全卸载），不构成 API 契约的
    并发安全承诺。
- `weft_dlsym(w, handle, name)`：按符号名查找，返回 **guest 原始地址**（见 3.3 重要
  警告）。`handle == NULL`/`RTLD_DEFAULT` 在全局/已加载作用域查找（`RTLD_GLOBAL` 加载的
  符号可见）；显式非 `NULL` handle 仅按该库自身 + `DT_NEEDED` 递归依赖查找，不进入全局
  resolver scope。`RTLD_NEXT` 在公开 `weft_dlsym`/`weft_dlsym_with_signature` 中始终无
  caller link map、返回 `WEFT_ERR_UNSUPPORTED`。未知符号返回 `NULL` 并设置非空
  `weft_dlerror`；resolver 硬错误和 hostdata 当函数解析保留冲突诊断并失败。
- `weft_dlsym_with_signature(w, handle, name, signature)`：按名字解析 guest 符号并按
  `signature` 生成/复用**宿主可直接调用的调用桩**（普通 libffi closure，无架构专用
  trampoline），返回宿主函数指针。三类 lookup 缓存键隔离：
  - 显式 handle（键含该 owner handle）；
  - `RTLD_DEFAULT`/`NULL` 全局查找（键按 entry+signature，不绑定单一 owner）；
  - 全局伪句柄 `weft_dlopen(w, NULL/"")`（键含伪句柄）。
  - `handle == NULL`/`RTLD_DEFAULT` 在全局作用域查找；创建前区分 unloading、未映射/
    不可读地址、无存活 owner、合法 ownerless host symbol（box64 system/callback/hostfunc
    bridge 与可读宿主符号）及实际 owner handle；hostdata 作为函数解析返回冲突失败。仅
    当前地址处于真实可读映射不是任意解引用或生命周期保证，调用方需保证 hostdata/stub
    在合法使用期内有效。
  - 调用桩按 `(ctx, entry, signature, lookup/owner)` 缓存且线程安全；重复查询在有效期
    内语义一致；目标库/上下文最终关闭成功后对应桩释放/失效，再次调用属 UB；关闭失败且
    目标仍有效时既有桩保持有效。
  - 拒绝非法签名、`_Complex`、静态 `V` 变参签名与任何 `A` 参数（返回 `NULL`/
    `WEFT_ERR_UNSUPPORTED`）；创建前拒绝 unloading/已卸载/未映射不可读 entry。
- `weft_method_stub(w, signature, entry)`：针对给定 guest 入口 `entry` 和签名生成/复用
  宿主可调用桩（键为 `(ctx, entry, signature, owner_handle)`；无 owning handle，记为
  `owner_handle=NULL`，不同入口即使同签名也不串用）。无 handle 的 stub 仅随内部
  signature ops 变更/全局失效或上下文卸载失效；失效后需重新调用 `weft_method_stub` 获取
  新桩。线程安全；卸载/失效后旧桩指针立即失效，再调用属调用方 UB。
- **调用桩资源模型**：每个 stub 使用普通 per-stub libffi closure；签名解析、CIF/类型树
  按内容指纹缓存并引用计数（当前实现为 64 项 LRU、key 上限 16 KiB，锁外创建、锁内发布，
  并发 miss loser 在锁外释放；注销/上下文卸载清空缓存）。失效/最终关闭成功后直接释放
  closure、签名解析结果、类型树引用和记录，不设永久 trampoline/共享 closure 槽池、
  RWX 内存或永久容量上限；成功后再次调用旧指针属 UB。
- `weft_dlinfo(w, handle, request, arg)`：支持 `RTLD_DI_LINKMAP`（通过 `arg` 返回链接
  映射信息）；其它不支持请求返回 `WEFT_ERR_UNSUPPORTED`；全局伪句柄无 link map 返回
  `WEFT_ERR_UNSUPPORTED`；未知句柄返回错误。
- `weft_dlerror(w)`：返回该线程最近一次错误文本（只读、由引擎管理生命周期），无错误时
  返回 `NULL`；读取后清除该线程对应错误槽。错误文本线程局部隔离。

**引用计数示例**：同一库连续 `dlopen` 两次，`dlclose` 一次后仍保持加载、符号可查；第二
次 `dlclose` 后按卸载规则释放，随后可重新 `dlopen` 并重新执行构造。

### 3.3 `weft_dlsym` 原始地址警告

> **重要**：`weft_dlsym` 返回的是 **guest x86_64 地址**（guest 地址空间中的符号地址），
> **不是宿主 LoongArch64 可调用函数指针**。宿主直接调用它会导致跳转到错误指令/崩溃。

需要从宿主调用 guest 函数时，必须使用：

- `weft_dlsym_with_signature(w, handle, name, signature)`，或
- `weft_method_stub(w, signature, entry)`（当已有 guest 入口地址时）。

两者返回可在宿主侧像普通 C 函数指针一样调用的桩，由 ABI 编组层完成 LoongArch64 ↔
x86_64 转换。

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

- `weft_register_hostfunc(w, entry, name, signature)`：注册宿主函数 `entry`（非 NULL）、
  导出名字 `name`（非空）和签名 `signature`（合法签名）。引擎建立 x86 侧可调用 bridge 与
  宿主地址映射，使 guest 使用原始宿主函数指针或按名字解析都能调用到宿主管线。参数/返回值
  由通用 callback dispatcher 按解析后的 NBL 签名在 x86_64 与 LoongArch64 之间编组。
  - **dispatcher 强制与安全白名单**：公共注册路径总会安装通用 dispatcher。若直接调用
    引擎层 `weft_engine_make_callback_bridge()` 而没有安装 dispatcher，则仅显式安全标量
    白名单 `iFi`、`iFii`、`dFd`、`dFdd` 允许通过直接 C 签名调用实现；其它签名（含
    `iFS`、`iFb`、`iFI`、结构体/聚合/复杂签名）明确失败（`NULL` + 错误），不创建 bridge。
  - 已删除“把 NBL 签名字符串直接当 box64 原始 wrapper 名查表调用”的 fallback；NBL 签名
    字母与 box64 wrapper 命名空间不互换（例如 `iFS` 是 `int (uint16_t)`，不是 `FILE*`）。
  - 清除 dispatcher 后新建 bridge 被拒绝（白名单除外）；已有 bridge 调用时若既无
    dispatcher 又不在白名单则记录诊断并走内部失败路径（不调用宿主函数）。
- `weft_register_hostfunc_with_callback(...)`：用于变参宿主函数。固定签名需以 `V` 或
  单个尾部 `A` 表示变参（不可 `V` 与 `A` 混用）；调用时引擎调用宿主回调 `c_entry`
  （`c_signature` 需解析为 `vFpp` 形态；运行时签名回调返回完整 NBL 签名如 `iFiii`/
  `vFppp`，不能只给参数部分或带尾部 `V`——运行时返回尾部 `V` 时返回
  `WEFT_ERR_SIGNATURE`/明确不支持，**不调用宿主函数**），再按该签名编组并调用 `entry`。
  `ctx` 为最后一个命名固定参数值。
- `weft_register_hostfunc_with_callback_arg(...)`：从某个固定参数（如格式字符串）推导
  变参签名；`callback_arg_index` 是命名固定参数的 0-based 索引（尾部 `A` 本身不计入），
  引擎调用 `c_entry`（`ctx` 为对应固定参数值）获取完整运行时签名并按 `va_list`/变参规则
  执行。尾部 `A` 的 guest x86_64 va_list 会转换为宿主原生 va_list；当前宿主 va_list 镜像
  仅支持 **LoongArch64**（编译期断言 `sizeof(va_list)==8` 且 `_Alignof(va_list)==8`；布局
  不匹配或非 LoongArch64 平台在调用宿主前返回 `WEFT_ERR_UNSUPPORTED`/明确错误，不调用
  宿主函数）；标量/指针/整数/浮点（提升后）按 8 字节槽写入；聚合体与 `long double` 在
  va_list 内返回 `WEFT_ERR_UNSUPPORTED`。缓冲区按 `n` 个声明槽 + 1 个额外 8 字节哨兵槽
  分配（上界 `WEFT_SIG_MAX_ARGS` 并检查 `n*8` 溢出），宿主多读一个 `va_arg` 落在哨兵槽
  内而非越界；更多越界或错误 runtime 签名仍为未定义/不支持场景。`with_vaargs_policy` 的
  NULL 终止策略仅支持 `'p'`。
- **宿主回调 CIF/类型树缓存**：固定签名以及 runtime `V`/A-tail 回调的 libffi CIF/类型树
  按完整 ret + promoted 参数类型内容指纹（含 `nargs`/`nfixed`，覆盖嵌套 struct/union/
  array）缓存；当前 LRU 64 项、key 上限 16 KiB，线程安全，类型树由 CIF 深拷贝自持（不
  引用 registry AST 生命周期）。miss 时解析/类型树/`ffi_prep_cif*` 在缓存锁外构建，锁内
  复核并发布；并发 miss loser 正确释放，调用方通过引用计数 pin 正在使用的 CIF。注销
  hostfunc、context destroy/unload/代际切换清空/失效缓存；fork 子进程 `after_fork` 重置
  锁并丢弃继承条目；极端超限/构建失败安全回退为不缓存路径或返回原错误，不泄漏类型树。
- `weft_register_hostfunc_with_vaargs_policy(...)`：按策略处理变参，如
  `WEFT_VAARGS_NULL_TERMINATED`：指针参数列表以 NULL 结束；`vaargs_type` 指定变参元素
  类型字符，当前仅接受 `'p'`（其它类型在注册阶段返回 `WEFT_ERR_UNSUPPORTED`，不创建
  条目/bridge）；`include_terminator` 控制是否把终止符计入/传递（0/1）。非法策略/类型
  返回错误。
- `weft_register_hostdata(w, addr, name)`：注册数据符号地址 `addr`（非 NULL）与名字
  `name`（非空）；仅参与 guest 数据符号/GOT 重定位。**hostdata 不可调用**；通过
  `weft_dlsym_with_signature` 对 hostdata 地址创建 stub 时，需在 `dladdr` 之后确认其位于
  真实可读映射（支持 `weft_load` 后新增 mmap/malloc；未映射或 `PROT_NONE` 拒绝），该
  检查只代表考察时刻映射可读，不是任意解引用/生命周期保证；guest 把 hostdata 当函数
  解析返回冲突错误。
- **注册契约**：
  - 注册身份为 `(name, kind, entry, signature 及 callback/vaargs metadata)`；metadata
    是身份的一部分。
  - **重复注册复用**：同 `name` + 同 `entry` + 同 `signature` + 相同 metadata 成功复用
    现有 active 条目（底层 `*_ex` 接口原子返回 `created=0`）；返回条目身份不变。
  - **冲突**：与现有 active 条目冲突时——同一 `name` 对应不同 `kind`/`entry`/`signature`，
    或同一指针以不同 `signature`/`kind` 注册——返回 `WEFT_ERR_CONFLICT` 且不产生可见
    副作用；重复注册时 metadata 不一致同样返回 `WEFT_ERR_CONFLICT`。
  - **别名**：同一指针 + 同一 `signature`（同一 `kind`）以不同 name 注册成功，创建别名
    条目（`created=1`）。所有别名共享同一条 engine bridge 记录，各别名有独立 token；
    bridge 分发 token 指向某个当前活跃别名。注销别名时若仍有其它同 entry+signature 的
    active 别名，只重定向 token 并保持 bridge 有效；最后一个别名注销才移除/失效 bridge。
    别名 guest 指针在任一别名仍存活时继续可用。
  - **hostfunc/hostdata 共享名称命名空间**：同一 name 不能同时是函数和数据；解析 kind
    不匹配返回 `WEFT_ERR_CONFLICT`。
  - **立即回收**：注销/clear 立即从注册表移除条目并释放记录（并发读者通过原子引用计数
    保护到其快照/查询结束），不保留永久失效记录；旧条目在注销后按名字不再可见，重复注册
    同/不同签名创建新 active 条目。内部兼容 prune 接口为空操作。
  - **注册原子性与失败回滚**：registry 在同一写锁内完成冲突检查、复用/创建与 `created`
    归属判定；绑定/engine bridge 创建失败只回滚本次原子创建且仍未发布的条目，不注销并发
    线程已发布的同名条目。
  - 无效参数（NULL `w`/`entry`/`addr`、空 `name`、非法签名）返回 `WEFT_ERR_INVALID`/
    `WEFT_ERR_SIGNATURE` 且不写入注册表；注册表使用读写锁保护，允许合法并发查询、解析与
    其它线程注册/注销不同符号。
- `weft_unregister_hostfunc(w, entry, name)`：注销匹配 `entry+name` 的函数条目（未找到
  返回 `WEFT_ERR_NOT_FOUND`）。注销成功后：
  - 后续按名字的符号解析立即不再命中已注销条目（缺失则明确失败，不回退到已注销入口）；
    新加载/重定位的 guest 代码看不到该注册项；
  - 调用方必须先保证没有在途或后续分发仍使用该回调；注销后旧 bridge/旧 guest 函数指针
    立即失效，再次调用属调用方 UB，可能崩溃；系统不承诺其可调用、返回安全失败或写诊断；
    内部 bridge 记录被移除并释放（若仍有其它 active 别名则只重定向 token）；
  - 注销一个 hostfunc 或关闭无关库不影响其它仍有效 hostfunc/stub；同指针别名按上述规则；
  - 引擎卸载或上下文清理后关联注册状态与缓存被释放；之后重新 `weft_load` 可正常使用。
- **回调 dispatch 失败/清理路径（仅内部失败，不改变合法调用结果）**：
  - 缺少 dispatcher 且不在安全白名单、dispatcher 返回非 `WEFT_OK`（例如状态正在关闭）、
    或内部记录/参数错误时，调用走内部失败路径：清理通用返回寄存器 `rax`/`rdx` 与
    `xmm0`/`xmm1`，写 `weft_dlerror` 诊断，且不调用宿主函数；
  - 若返回签名为 x87 类（`D` 标量或精确单 x87 成员的 `H{D}`/`U{D}`/嵌套聚合），失败
    路径还会按 guest x87 栈语义压入零 `ST(0)=0.0` 并维护 x87 栈槽；其它 MEMORY/sret
    聚合及非 x87 签名不触碰 x87 栈；
  - 该失败路径仅用于内部错误/清理窗口，不是注销后旧指针可继续调用的保证：注销后旧
    bridge 记录已释放，调用旧指针属 UB。
- 生效时机：`RTLD_NOW` 下 hostfunc 应在 `dlopen` 之前注册（重定位立即解析）；
  `RTLD_LAZY` 下后注册的函数在首次延迟绑定解析时可见（具体以 loader 实现与测试为准，
  文档建议始终在 `dlopen` 前注册以行为确定）。

### 3.5 符号解析优先级

guest 未定义符号及 GOT/PLT 重定位按以下顺序解析：

1. guest 已加载库；
2. hostfunc 注册表（函数）/ hostdata 注册表（数据）；
3. wrapped native 库；
4. emulated x86 库；
5. 明确失败（设置非空错误，包含缺失符号名与所属库名，不返回 0/随机地址）。

解析细节与限制：

- resolver 返回 `WEFT_ERR_NOT_FOUND`（或无地址的 decline）才继续后续 scope；其它负错误
  为**硬错误**，首次即终止当前重定位并保留 `weft_dlerror` 中的请求符号/库与原因，不继续
  其它 scope、不 fallback wrapped/emulated；`weft_dlopen` 失败并清理已部分加载的 handle。
- 仅 `kind == FUNC`（函数/PLT/JUMP_SLOT）应用 hostfunc bridge；`DATA` 与 `UNKNOWN`（含
  guest `dlsym` 命中 hostdata）返回原始数据地址，不改写为函数 bridge；hostdata 作为函数
  解析返回冲突/明确失败，诊断包含该符号为 hostdata/不可调用。
- 缺失符号失败诊断同时保留请求库名与符号名（或要求版本）；已知限制：box64 内部
  `dlprivate_t.last_msg` 固定 `ERROR_LEN=512` 字节上限，超过 512 字节的极长诊断仍会截断，
  Weft loader 层补充路径/操作上下文。

### 3.6 信号转发

```c
int weft_handle_signal(weft_ctx *w, int sig, siginfo_t *info, ucontext_t *uc);
```

> 头文件使用 `siginfo_t`/`ucontext_t`，调用方若使用严格 `-std=c11` 等模式，需像其它
> POSIX API 一样在包含任何系统头前定义 `_POSIX_C_SOURCE=200809L` 或 `_GNU_SOURCE`；
> Weft 公共头不会自行定义 feature-test macro 污染调用方环境。

返回值约定（也适用于 `weft_engine_handle_signal`）：

- `WEFT_SIGNAL_HANDLED` (0)：引擎已处理该信号（例如交给 guest handler 或完成内部故障
  恢复），调用方不应再转发；
- `WEFT_SIGNAL_UNHANDLED` (1)：引擎未处理（含非 guest 故障、宿主上下文故障、guest 无
  handler 的致命故障），调用方应转发给宿主原有信号处理链；引擎在可诊断时已写入
  日志/错误；
- `WEFT_SIGNAL_INVALID` (负值)：参数无效、上下文不可用/卸载中，或引擎信号 API 不可用。

用于 `host_dispatch_signal = 1` 模式（或宿主显式转发）：宿主把信号交给
`weft_handle_signal()`，公开函数校验上下文后只调用引擎 hook 并返回
`WEFT_SIGNAL_HANDLED`/`WEFT_SIGNAL_UNHANDLED`/`WEFT_SIGNAL_INVALID`；引擎未处理返回
`WEFT_SIGNAL_UNHANDLED` 时由调用方/宿主自行转发给原 handler，公开函数内部不会自动调用
宿主链，也不会直接走 `SIG_DFL + raise`。

信号所有权、保存/恢复与转发：

- 默认配置（`host_dispatch_signal=0`）初始化时保存并安装 `SIGSEGV`/`SIGBUS`/`SIGILL`/
  `SIGABRT` 四个同步异常的 engine handler；`host_dispatch_signal=1` 不安装自身 handler、
  不保存同步异常原 handler。
- 当 guest 通过 `sigaction`/`signal`/`rt_sigaction` 修改其它（异步）信号时，引擎在首次
  覆盖前保存宿主原 disposition，安装 guest wrapper 或按 guest 请求直接写入 `SIG_DFL`/
  `SIG_IGN`，并记录 Weft 最后写入的 disposition（按 native signal 表、seqlock 供 handler
  无锁读取、配置写入受锁保护）；fork child 复位该锁。
- 卸载时仅当当前内核 disposition（`sa_flags`、`sa_mask`、`sa_restorer`、handler，含
  `SA_SIGINFO + NULL`）与 Weft 最后写入完全一致时才恢复宿主原 disposition；未涉及的
  `SIGTERM`/`SIGUSR1` 等保持宿主设置，宿主在 `weft_load` 后自行替换的 handler 不被覆盖
  （条件恢复）。
- **链式转发与 host_dispatch 回退**：仅引擎内部安装的 handler / `EmitSignal` 在无 guest
  handler、非 guest 故障或无法处理时调用宿主原 handler（兼容 crashpad），跳过 Weft 自身
  handler 防递归；默认模式优先已保存原 handler，`host_dispatch_signal=1` 优先实时查询宿主
  当前 disposition（仅 live 为 Weft handler 或查询失败时回退已保存项）；`SA_SIGINFO`
  handler 始终收到非 NULL `siginfo_t`/`ucontext_t`；普通 handler 按信号调用、`SIG_IGN`
  不调用、只有确认 `SIG_DFL` 才解除阻塞后 `raise`，`SA_RESETHAND` 先重置 `SIG_DFL`。公开
  `weft_handle_signal` 不走这条内部链式回退，返回 `WEFT_SIGNAL_UNHANDLED` 后由调用方/
  宿主转发。
- `EmitSignal`/引擎内部链式 fallback 为宿主 handler 构造合成 `ucontext_t`（`getcontext`
  为基底，x86_64 与 LA64 填入 guest PC/RSP/GPR，其它宿主保留合法 host 上下文）；guest
  `SA_SIGINFO` handler 路径也提供 guest x86_64 `ucontext`（PC/SP 等）。
- 诊断日志输出 guest PC 对应的 ELF 路径、符号与偏移。

**异步信号安全边界（公开层与内部边界分层）**：

- **预解析与缓存**：`weft_load` 预解析并缓存信号转发状态（`READY`/`UNAVAILABLE`）；直接
  解析失败后的重复调用不重试 `dlopen`，后续普通 `weft_load`/新的 bridge 解析成功会刷新
  缓存为 `READY`，不永久阻止 load 重试。`weft_handle_signal` 只读缓存状态与已解析函数表，
  信号 handler 路径不触发 resolve/`dlopen`/重试。
- **公开转发层**：`weft_handle_signal` 验证/有效快路径不获取普通互斥锁、不堆分配、不
  `dlopen`、不做 libc 格式化，也不做活动 pin 或等待卸载（上下文并发卸载属调用方顺序责任
  UB；上下文已卸载/无效返回 `WEFT_SIGNAL_INVALID` 并写固定 TLS 诊断）。错误/诊断路径经
  `weft_error_set_text()` 有界直接复制到线程局部错误槽，不调用 `vsnprintf`/`snprintf`/
  `sprintf`、不取普通互斥锁、不分配内存。
- **已知内部边界（不扩大为完全异步信号安全承诺）**：box64 真实信号分发路径中的
  `thread_get_emu()` 可能获取内部线程/emu 注册锁；`weft_embed_active`/
  `weft_embed_host_dispatch` 等普通标志与另一线程 configure/cleanup 存在并发生命周期
  边界；`weft_signal_chain_host`/guest 信号循环的严格 TSan/seqlock 语义未在 box64 内部
  全路径证明无竞争；日志模块（`log_path` 写锁）与引擎内部诊断不保证异步信号安全。
  `weft_load`/`weft_unload`/`weft_dlopen`/`weft_dlclose` 等生命周期与加载 API 不是
  异步信号安全的，不得在信号 handler 中调用；也不应在信号 handler 内调用会打印/格式化
  日志或触发 guest callback/loader 的路径。不能据公开转发层无锁快路径宣称对任意并发
  reload/unload 或任意信号 handler 内部路径完全异步信号安全。详见 `docs/architecture.md`
  7.4 与 `docs/review-findings.md`。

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

- `_Complex` 类型 `C1`/`C2`/`C3` **不支持**，解析返回 `WEFT_ERR_UNSUPPORTED` 并给出明确
  错误信息。
- 非法签名（缺少 `F`、未知类型字符、未闭合括号、错误数组计数等）不得 abort/崩溃宿主，
  API 返回 NULL/错误并设置可读 `weft_dlerror`。
- 顶层数组计数（返回类型或函数参数位置，如 `i2Fi`、`iFi2`）被拒绝并返回
  `WEFT_ERR_SIGNATURE`；数组计数只允许用于结构体/联合体成员。
- `A`（va_list）只允许作为最后一个参数、不可出现多个，也不可与 `V` 混用；`A` 不可作为
  返回类型。hostfunc 变参注册路径（`with_callback*`）保留尾部 `A` 的 guest va_list →
  宿主 va_list 低层能力，不受 host→guest stub 限制影响；公开 host→guest 调用桩创建入口
  `weft_method_stub`/`weft_dlsym_with_signature` 当前在创建阶段拒绝任何 `A` 参数（包括
  尾部 `A`），返回 `NULL` 并记录 `WEFT_ERR_UNSUPPORTED` 错误。
- `V` 用于 hostfunc 固定签名尾部表示变参；运行时签名回调返回的签名严格拒绝尾部 `V`
  （返回 `WEFT_ERR_SIGNATURE`/明确不支持且不调用宿主）；host→guest 调用桩创建入口也在
  创建阶段拒绝静态 `V` 变参签名（`NULL`/`WEFT_ERR_UNSUPPORTED`）。
- `weft_vaargs_policy`：`WEFT_VAARGS_NULL_TERMINATED` 仅接受 `vaargs_type='p'`，在注册
  阶段拒绝其它类型并返回 `WEFT_ERR_UNSUPPORTED`；`WEFT_VAARGS_NONE` 要求
  `vaargs_type==0`、`include_terminator==0`。
- 布局按 x86_64 SysV ABI；无法支持的布局组合明确返回不支持错误，不静默错误调用。
- `D` 在 x87 80-bit 与宿主 binary128 边界按值转换，处理 NaN/Inf/-0/舍入；NaN
  quiet/signaling/payload 位对称保留，binary128 被丢弃的低 payload 位折叠到 x87 sticky
  bit0 且防止 sNaN 退化为 Infinity。直接 `D` 标量参数/返回值支持；含 `long double` 的
  聚合体（如 `H{D}`）在 host stub/ffi/va_list 转换路径返回 `WEFT_ERR_UNSUPPORTED`（不做
  静默位拷贝），但 guest→host 回调 dispatcher 对 x87 返回类（`D`/`H{D}`/`U{D}`/嵌套
  单 x87 成员）支持经 `x87_ret` 传回，失败路径压入零 `ST(0)` 并保持 x87 栈槽；
  `H{D i}`/`H{DD}` 等非 x87 类聚合（MEMORY/sret）不误推 x87 栈。
- **x87 返回值直出与精度（含已知非目标）**：宿主→guest `weft_engine_call` 在 `DynaCall`
  返回后、恢复外层 emu 上下文前直接从 ST(0) 读取 raw x87（`fpu_st_get_raw`）写入
  `regs->x87_ret`（LE 10 字节 + 6 字节零 padding）；空栈、ST0 tag 无效、执行错误或
  lazy-PLT abort 时返回 16 字节全零。不生成宿主堆 x86 thunk、不改写返回地址、不依赖
  r14/r15。`HAVE_LD80BITS` 宿主按 `C87_PC` 24/53/64-bit 与 `C87_RD` 舍入；
  `fpu_st_set_ld_exact`/`fpu_st_set_double`/`fpu_st_set_raw` 保持精确/raw 语义。LA64
  `!HAVE_LD80BITS` 下 box64 以 raw 80-bit 缓存 + host binary128 实现算术与精度/舍入，
  LA64 dynarec 对 x87 指令回退解释器以保证精度（性能取舍）。已知非目标：不追求完整
  x87 指令语义/异常标志/transcendental/legacy raw 清理；`HAVE_LD80BITS` 数值转换路径会把
  宿主 long double NaN 规范化（保留符号，但不保留 signaling/payload 位）；未拥有的若干
  legacy 文件仍有 raw 10 字节拷贝待后续统一清理（详见 `docs/architecture.md` 4.1）。

## 5. 内部接口与实现边界（非公开 ABI）

以下内容供维护/集成参考，不构成面向应用的公开契约；公开 `libweft.so` 仅导出
`include/weft.h` 中约定的 16 个 `weft_*` 符号（`weft.map` 逐项白名单 + `local: *;`），
其余内部符号不进入公开 ABI。

- **引擎层**：`include/weft_engine.h` 定义供 `libweft.so` 使用的 `libweft-engine.so` 内部
  接口（init/cleanup、dlopen/dlsym/dlclose/dlinfo/dlerror、call、
  make_callback_bridge、set_symbol_resolver、set_callback_dispatcher、
  invalidate_callback_bridge、handle_signal、exec_main）。`weft_engine_config` 与 `weft_config` 同样
  携带 `struct_size`/`abi_version` 握手，可选尾部字段仅用于核心注入策略回调与受控 guest
  内存写/保护回调。`libweft-engine.so` 是内部实现库，导出由显式允许列表控制（当前列表含
  14 个接口，含 `weft_engine_exec_main`；不再作为不可变的固定数量 ABI；私有协议演进时
  同步允许列表与文档）。`weft_engine_exec_main(cfg, guest_argv0, argc, argv, envp,
  status_fd, auxv)` 供 `weft-exec` 在新进程内启动 guest 主 ELF：校验并拒绝未支持配置字段、
  一次性原子入口、失败回滚全局/TLS 状态并写状态通道；guest 环境精确等于 envp（保留
  `_=` 条目），auxv 使用调用方在替换 environ 前捕获的真实内核辅助向量；`host_dispatch_signal`
  与 `guest_stack_size` 通过私有协议传入 helper 并生效。`weft_exec_protocol.h` 版本 2
  同时传递根宿主 `host_pid`；`weft-exec` 启动进程级 watchdog 监听该宿主进程，宿主退出
  后对 helper 先发 `SIGTERM`、有界等待后 `SIGKILL`，因此 guest helper 不会在宿主进程
  退出后继续残留（对具体应用完全通用，不依赖 guest 进程名或业务语义）。
- **私有协议与确定性加载**：`include/weft_engine_protocol.h` 定义版本化私有请求头
  （`WEFT_ENGINE_PROTOCOL_VERSION=2`）与类型化请求结构（如 `FIND_OWNER`），取代魔数
  `dlinfo` 请求与重复结构体。`libweft.so` 与 `libweft-engine.so` 必须由同一 Weft 版本/
  协议版本成对构建并部署（同目录 `$ORIGIN` 确定性加载；不混合构建，不支持旧 root +
  新 engine 或反向兼容）。引擎通过 `dladdr` 实时库路径推导 `$ORIGIN`，不使用弱符号或
  通用 `dlopen("libweft-engine.so")` 搜索回退，不受宿主 `LD_LIBRARY_PATH` 劫持；已解析后
  进程期缓存函数表，替换磁盘引擎文件不保证生效。构建选项 `WEFT_PREBUILT_ENGINE` 与
  `WEFT_SKIP_ENGINE_BUILD` 见 `docs/architecture.md` 与 `docs/packaging.md`。
- **内部 callback/信号/线程钩子**：`weft_engine_make_callback_bridge` 同
  `host_entry+signature` 活跃记录可复用，别名注册/注销时重定向 dispatch token；失效时
  仅标记 inactive 并保留稳定记录/桥到引擎清理（重新注册复用同一记录/桥；旧桥调用方
  直接调用仍属调用方 UB）。引擎内部失败/失效路径仍清理通用/SSE 返回寄存器
  并对 x87 返回类维护零 `ST(0)`，但这不是旧指针继续可调用的保证。`weft_engine_call` 在
  嵌套调用时保存/恢复完整 guest 状态（含 x87/MMX/MXCSR、段/TLS、deferred signal 队列），
  顶层调用保留 guest 进程级状态；guest 栈帧使用 guarded per-thread guest 栈并校验栈参数
  边界。内部 ops hook 的 set/clear/destroy 会在返回前等待已拷贝 hook 退出，调用方可随后
  释放 `ops.user`；该内部 quiesce 只用于 hook 生命周期，不是上下文/库卸载协议。
- **实现资源与已知限制**：
  - 单例持久 handle 地址在 reload 后复用，不提供永久 ABA/generation-token 区分；
  - 错误存储为每线程全局/上下文两个固定槽，host↔guest 调用边界通过每线程 guest errno
    值 + host errno 边界栈 + callback guest errno 帧栈隔离两侧 errno，嵌套
    host→guest→host→guest 与回调互不覆盖；host 帧离开时恢复进入 guest 前的宿主
    errno 快照，回调内的宿主 errno 更新不污染外层宿主快照或 guest errno，嵌套
    host→guest 重新进入时从当前 guest errno 起步（内部同步/futex 不改 guest errno）；
    事件日志/log_path、生命周期与加载 API 不是异步信号安全；
  - callback record/bridge 稳定保留到引擎清理：注销仅标记 inactive 并阻止分发，同
    host_entry 同签名重新注册复用稳定 bridge 并更新活跃 token；不同签名返回冲突。旧
    bridge 指针注销后直接调用仍属调用方 UB，但不再通过 alternate 残留访问已释放内存；
    box64 alternate 映射使用写入串行化 + 原子不可变快照，读取热路径无锁，旧快照在引擎
    清理时回收；
  - guest `pthread_once` 使用 glibc 兼容 0/1/2 状态机 + futex + 每线程回调帧链，支持
    嵌套、`pthread_exit`/取消 cleanup、guest `longjmp` 恢复与 fork child 复位；内部保存
    恢复 errno；LA64 信号帧在 `la64_next` spill 窗口从宿主 `ucontext` 重建完整状态且
    合并 LBT 标志；
  - 信号内部路径与 `thread_get_emu`/宿主 handler 共存边界见 3.6；
  - x87 未覆盖语义、LA64 回退解释器性能取舍、legacy raw 清理见 4 节与
    `docs/architecture.md`；
  - 32 位线程栈校验仅在 `BOX32=ON` 编译级与代码路径验证，仓库无 32 位 guest 运行时
    fixture；
  - task 8 最终全量验收矩阵见 `docs/testing.md` 与 `docs/acceptance.md`。

## 6. 内存、所有权与安全边界

- **共享地址空间（非安全沙箱）**：guest 与宿主运行在同一 Linux 进程地址空间，guest
  代码可访问进程可访问的内存。Weft 的限制用于防止 guest 经 libc/syscall 路径误伤宿主
  映射，不是安全沙箱或恶意代码隔离边界，不可用于运行不受信任的任意 guest 代码；需要
  恶意代码隔离时必须使用独立进程/独立地址空间。
- **检查范围与拒绝行为**：
  - `mmap`/`mmap64`/`mremap` 的 `MAP_FIXED`/`MAP_FIXED_NOREPLACE`/`MREMAP_FIXED` 检查
    不得覆盖宿主已有映射（`MEM_*`/host/共享/堆/栈/libc/ELF 等）；`mprotect`/`munmap`/
    `mremap` 检查 guest owned/逻辑保护范围；越界/冲突请求明确失败（guest libc/syscall
    路径主要返回 `EPERM`/`EINVAL`；内部策略 helper 以 `WEFT_ERR_CONFLICT` 表示 host
    overlap），不静默成功，不改变宿主映射内容/权限。回归覆盖 `memory.map_fixed_anon`、
    `memory.map_fixed_file`、`memory.map_fixed_host_heap_libc`、`memory.guest_alloc`、
    `memory.premap_aslr`。
  - `madvise`/`posix_madvise` 仅允许 guest 自有区域；宿主私有匿名映射、宿主共享映射、
    堆/栈/libc、ELF 或 box64 内部 `MEM_*` 区域在调用 host `madvise`/清零前即拒绝
    （`EPERM`/`EINVAL`），不修改内容。未知 advice、未按 guest 4 KiB 对齐、`length==0` 且
    未知 advice 返回 `EINVAL`；`length==0` 且已知 advice 成功。**所有支持的宿主页大小
    （含 4 KiB 与 16 KiB）执行同一套逐 guest 4 KiB 页两阶段校验**：owned/逻辑保护、非
    ELF/file、私有匿名可写或共享 guest 映射；混合 file/ELF 或只读/未跟踪页整段拒绝、不
    部分破坏；共享 guest 映射按 native 语义保留内容不清零（成功返回，不执行 memset），
    仅确认的私有匿名可写 guest 页执行清零；不支持/非法宿主页大小明确 fail-closed
    （`EINVAL`），不保留直接调用 host `madvise` 的弱路径。回归覆盖
    `memory.madvise_host_*`、`memory.madvise_guest_allowed`、`memory.madvise_guest_edges`、
    `unit_runtime_memory`。
  - `brk` arena 以 `PROT_NONE` 预留，按宿主页随 brk 增长增量 `RW`/收缩回收 `PROT_NONE`；
    页保护变更分两阶段（逐页 `mprotect` 并记录原保护，全部成功后统一提交保护树并更新
    `guest_brk_cur`，失败逆序恢复 host 保护并返回错误，保护树与 brk 不变）；仅改精确
    brk 页，跳过被 guest `MAP_FIXED`/重映射页、线程栈与 ELF 映射；越出当前 brk 读写触发
    受控 `SIGSEGV`（`memory.brk_oob_*`/`memory.brk_shrink_guard_*`/`memory.brk_fixed_remap_shrink`）。
- **TOCTOU/共享地址空间限制**：`guestmem` 记账、保护树、`/proc/self/maps` 读取以及内核
  `mmap/mprotect/munmap/madvise` 操作不是同一原子事务；多线程 guest 并发执行这些操作或
  修改同一范围时，检查与操作之间存在 TOCTOU 窗口。`MAP_FIXED` 保护有回归覆盖，但不构成
  安全边界；恶意 guest 可直接读写共享地址空间中的宿主可访问内存。
- **分配器所有权**：guest 通过 guest 堆/分配器返回的指针（如 `FreeStr` 返回的字符串）
  必须由对应 guest 分配器释放；宿主分配并传给 guest 的内存按同样原则管理。
- **`inout` 指针**：guest 传入的指针仅在调用期间有效；跨回调/异步线程使用时调用方需
  保证生命周期。
- **错误与诊断**：错误文本线程局部有界（全局/上下文两个固定槽，含信号安全固定文本
  入口）；崩溃诊断日志包含 guest PC、所属 ELF 路径、符号与偏移，但日志/生命周期 API
  本身不是异步信号安全的。

## 7. 当前状态与已知限制

公开 API 与引擎层已落地并通过单元/初始/真实库集成测试；最新测试矩阵、消毒器结果与
验收摘要以 `docs/testing.md`、`docs/acceptance.md` 与 `docs/real-browserengine.md` 为准。

- **产物与加载**：`build/libweft.so`（恰好 16 个公开 `weft_*` 导出）与
  `build/libweft-engine.so`（内部实现库，导出由显式允许列表控制；当前列表含 14 个
  `weft_engine_*` 接口与 4 个 LOCAL glue 条目，允许随私有协议演进并同步文档/脚本）；
  `weft-exec` 为同目录部署的 stripped guest helper 启动器（`$ORIGIN` RPATH，随引擎和
  payload 校验）；
  `libweft.so` 通过集中式 `engine_bridge` 按 `$ORIGIN` 确定性加载成对引擎，不依赖
  `libbox64.so`/NBL 库。
- **生命周期**：单例 `weft_ctx` 引用计数与深配置比较；相同配置返回同一持久 handle，配置
  冲突返回 `NULL`；最后引用在调用方静默前提下直接卸载，无 active pin/在途等待/BUSY
  协商，成功后旧句柄/旧桩失效属 UB，允许新配置重载（地址复用、不提供永久 ABA token）。
- **线程/调度与栈**：嵌套深度 guard 接入引擎调用桩与 callback dispatcher（超过上限返回
  `WEFT_ERR_BUSY` 并写可读错误）；`guest_stack_size` 显式范围 64 KiB..1 GiB；guest
  pthread 栈属性上限 1 GiB，超限 `EINVAL` 不创建；自有 guarded stack 失败/销毁时释放，
  外部栈（`own=0`）不归 box64 释放。每个宿主线程 `x64emu_t` 绑定 context/generation，
  重载后旧 emu 销毁重建；TLS 析构在 owner 线程执行，引擎清理不代跑其它线程析构；线程
  注册表跨 unload/reload 保留节点防 stale ABA；32 位线程栈仅编译级/代码路径校验。
- **退出/cleanup**：per-ELF、context-wide、quick 与每线程 cleanup 表统一由
  `cleanup_mutex` 保护，锁内弹出、锁外回调；回调前释放并恢复递归 loader 锁；
  `CallAllCleanup` 使用进程级 single-owner gate，等待在途清理完成，同线程重入直接返回；
  atfork child 复位 cleanup 锁/gate；`_exit`/`_Exit` 在三种策略下均直接终止且不执行
  guest cleanup；`exit`/PARK/RETURN_ERROR 语义见 `docs/exit.md`。最终关闭成功前执行目标
  ELF 的 TLS 析构、延迟 unmap 批处理在全部 fini 后统一 unmap，失败时按普通清理回滚。
- **fork/atfork**：root fork proxy 使用不可变引用计数快照，prepare/parent/child 阶段
  不依赖新堆分配；guest `pthread_atfork`/`__register_atfork` 表受锁保护并快照遍历/卸载
  移除，不在持内部锁时执行 guest 回调，子进程复位锁并安装独立可变副本（继承的旧表指针
  可能撕裂/悬空，直接丢弃不检查不释放，属于 child 生命周期残留边界）；非静默点 fork
  完整跨模块一致快照仍为明确限制，需在静默点 fork。
- **x87 / long double**：见 4 节；LA64 回退解释器性能取舍、`HAVE_LD80BITS` NaN 规范化
  与 legacy raw 组件清理属于已知边界/非目标。
- **已知限制摘要**：
  - 单进程单引擎；持久 handle 地址在 reload 后复用，不提供旧实例区分保证；
  - bridge 透明但不提供恶意 guest 隔离（共享地址空间、TOCTOU）；
  - callback record/bridge 稳定保留到引擎清理：注销仅标记 inactive 并阻止分发，同
    host_entry 同签名重新注册复用稳定 bridge；不同签名返回冲突。旧 bridge 指针注销后
    直接调用仍属调用方 UB，但不会通过 alternate 残留访问已释放内存；
  - 宿主信号 handler 与引擎 handler 共存、条件恢复与链式转发已实现，但 box64 内部信号
    分发路径（如 `thread_get_emu` 锁/配置生命周期标志）不宣称完全 async-signal-safe；
  - 含 `long double` 的聚合体在 host stub/ffi/va_list 路径明确返回不支持；宿主 va_list
    镜像仅支持 LoongArch64 8 字节槽布局并带 1 个 8 字节哨兵槽；
  - 日志/加载/lifecycle API 非异步信号安全；32 位 guest 运行时无 fixture；最终验收摘要
    由 `docs/testing.md`/`docs/acceptance.md` 维护。
