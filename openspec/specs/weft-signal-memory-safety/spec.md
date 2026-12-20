# weft-signal-memory-safety Specification

## Purpose

定义 Weft 与宿主信号处理器共存/转发/恢复、异步信号安全边界以及 guest 内存分配/保护边界的契约，防止引擎破坏宿主信号语义或允许 guest 越界改动宿主映射。

## Requirements

### Requirement: 同步异常信号保存、链式转发与条件恢复

引擎初始化时 SHALL 保存宿主原有同步异常信号处理器（如 `SIGSEGV`/`SIGBUS`/`SIGILL`/`SIGABRT`），只安装自己需要接管的处理器；无法处理或非 guest 故障 MUST 链式转发给保存的宿主处理器并传递合法 `siginfo_t`/`ucontext_t`，不得无条件改为 `SIG_DFL` 或向 `SA_SIGINFO` 处理器传 `NULL` ucontext；卸载时 MUST 仅在当前 handler 仍为引擎 handler 时恢复原 handler。

#### Scenario: 宿主已安装 SIGSEGV 处理器
- **WHEN** 宿主先安装使用 `SA_SIGINFO` 的 SIGSEGV handler 再初始化 Weft，随后 guest 触发未处理故障
- **THEN** 引擎链式调用宿主 handler 且 `ucontext` 非空，宿主 handler 能看到完整故障上下文；卸载后恢复原 handler

#### Scenario: guest 崩溃诊断
- **WHEN** guest 访问非法地址产生未处理故障（隔离进程）
- **THEN** 诊断日志包含 guest PC、所属 ELF 路径与符号/偏移，随后信号按宿主链处理

### Requirement: host_dispatch_signal 模式不绕过宿主

当 `weft_config.host_dispatch_signal=1` 时，引擎 MUST 不接管宿主信号处理器，但仍需记录/查询宿主当前 handler 以便 guest 无处理器或 `EmitSignal` 路径正确回退到宿主链；`weft_handle_signal` 返回 `WEFT_SIGNAL_HANDLED` 时不再转发，返回 `WEFT_SIGNAL_UNHANDLED` 时调用方/stub 必须能让宿主原 handler 收到合法信号上下文，不得直接 `SIG_DFL + raise` 绕过宿主 handler。

#### Scenario: host_dispatch 模式 guest 非法指令
- **WHEN** 配置 `host_dispatch_signal=1`，宿主已安装 SIGILL handler，guest 执行未处理非法指令且 guest 未安装 handler
- **THEN** 宿主 SIGILL handler 被调用（或信号按宿主链正常分发），进程不被直接以默认 SIGILL 杀死，Weft 不覆盖宿主 handler

#### Scenario: 宿主转发未处理信号
- **WHEN** 宿主把 guest 触发的信号传给 `weft_handle_signal`
- **THEN** 引擎返回 `WEFT_SIGNAL_HANDLED` 或 `WEFT_SIGNAL_UNHANDLED`；未处理时宿主可继续转发到原 handler 且处理器收到有效参数

### Requirement: guest 信号处理器保存与恢复

guest 通过 `sigaction` 等接口修改宿主可见信号处理器时，引擎 SHALL 在首次覆盖前保存对应信号的宿主原处理器，并在卸载时恢复所有被 Weft 覆盖过的信号；不得把 `SIGUSR1`/`SIGTERM`/`SIGCHLD` 等未被涉及的宿主处理器随意改为 `SIG_DFL`；宿主在引擎初始化后自行重装 handler 的场景 MUST 不破坏宿主当前设置。

#### Scenario: guest 修改 SIGUSR1 后卸载
- **WHEN** 宿主已安装 SIGUSR1 handler，guest 调用 `sigaction(SIGUSR1, ...)` 修改处理器，随后引擎卸载
- **THEN** 宿主原 SIGUSR1 handler 被恢复，后续向进程发送 SIGUSR1 命中宿主原处理器

#### Scenario: 未涉及的信号不被改动
- **WHEN** 宿主安装 SIGTERM handler 后仅初始化/卸载 Weft 而不由 guest 修改该信号
- **THEN** SIGTERM disposition 在整个过程中保持不变

### Requirement: 信号转发路径异步信号安全边界

`weft_handle_signal` 在上下文有效期间的快路径 MUST 不做堆分配、不获取普通互斥锁、不在信号上下文调用 `dlopen/dlsym`；引擎转发函数应在 `weft_load` 等加载阶段预解析并缓存成功/失败状态；错误/诊断路径 MUST 使用不会与普通 API 锁自死锁的线程局部有界存储，且文档 MUST 明确哪些路径不可在信号 handler 中调用。并发卸载与信号处理重叠属于调用方顺序责任（UB），不要求通过生命周期引用/状态 pin 等待或阻止卸载；只要上下文有效，已缓存的信号转发路径继续遵守无锁/无分配约束。

#### Scenario: 信号打断错误处理路径
- **WHEN** 信号 handler 调用 `weft_handle_signal` 时恰好打断另一线程正在执行的错误设置/公开 API 锁持有路径
- **THEN** handler 快路径不等待该锁而自死锁，返回约定处理结果；无效参数路径也不会因获取全局锁卡死

#### Scenario: 首次信号前引擎已预解析
- **WHEN** `weft_load` 成功后宿主第一次在信号 handler 中调用 `weft_handle_signal`
- **THEN** 不进行 `dlopen`/互斥锁解析，直接使用预解析的转发函数；解析失败状态不会每次信号重试加载

#### Scenario: 信号处理与卸载重叠属 UB
- **WHEN** 调用方在其它线程/信号 handler 仍处理该上下文信号时执行最后 `weft_unload`
- **THEN** 属于调用方顺序错误（UB），运行时不需要 active pin、等待或 BUSY 返回保证

### Requirement: guest 内存边界完整覆盖

引擎 SHALL 对 guest 发起的 `mmap`/`mmap64`/`mprotect`/`munmap`/`mremap`/`madvise`/`posix_madvise`/`brk` 等内存操作统一执行 guest 允许区域校验；`MAP_FIXED`/`MAP_FIXED_NOREPLACE`/`MREMAP_FIXED` 等不得覆盖宿主已有映射；`madvise` 建议操作不得作用于宿主私有映射或 box64 内部 `MEM_*` 区域；越界或非法请求 MUST 明确失败并保持宿主映射内容不变。

#### Scenario: guest 对宿主地址调用 madvise
- **WHEN** guest 以宿主栈/堆/libc 地址调用 `madvise(..., MADV_DONTNEED/MADV_FREE/MADV_REMOVE)` 或 `posix_madvise`
- **THEN** 调用失败并返回 `EPERM`/`EINVAL`，宿主页面内容不被清零或丢弃

#### Scenario: guest 以 MAP_FIXED 覆盖宿主映射
- **WHEN** guest 请求以 `MAP_FIXED` 映射到宿主已有映射地址
- **THEN** 请求失败，宿主映射内容和权限保持不变

#### Scenario: 合法 guest 内存分配释放
- **WHEN** guest 在允许区域反复调用 `malloc/free`、`mmap/munmap`、`mprotect`
- **THEN** 合法操作成功且不侵入宿主已有映射

### Requirement: 宿主页大小一致的 madvise 校验

guest 的 `madvise`/`posix_madvise`（含 `MADV_DONTNEED` 类操作）SHALL 在所有支持的宿主页大小上执行等价的 guest 归属/逻辑保护、私有共享与 ELF/file 校验；宿主页为 4 KiB 时 MUST 与 16 KiB 分支执行同等两阶段校验，或在无法支持等价校验时明确 fail-closed 返回错误，不得保留更弱的静默路径。

#### Scenario: 4 KiB 宿主页拒绝宿主映射
- **WHEN** 在 4 KiB 宿主页平台 guest 对宿主私有/共享/ELF 映射调用 `MADV_DONTNEED`
- **THEN** 校验拒绝并返回明确错误，宿主映射内容不变，不执行 host `madvise`

#### Scenario: 4 KiB 宿主页允许合法 guest 内存
- **WHEN** 在 4 KiB 宿主页平台 guest 对自有私有匿名映射调用 `MADV_DONTNEED`
- **THEN** 按与 16 KiB 路径一致的逐 guest 页校验后成功执行并清零私有页

#### Scenario: 不支持时显式失败
- **WHEN** 某宿主页大小无法实现等价校验
- **THEN** 相关请求返回明确不支持/错误，而不是退化为仅区间检查后直接调用 host `madvise`

### Requirement: brk 按页保护与线程栈约束

guest `brk` arena SHALL 按当前 brk 边界维护页保护：未分配页不得同时以 RW 暴露给 guest，增长/收缩时按页调整保护；越出当前 brk 的访问 MUST 触发受控故障/错误而非静默成功。guest 线程栈属性超过实现支持范围时 MUST 返回明确错误，不得截断为错误大小；配置栈与线程栈 MUST 带 guard 页。

#### Scenario: guest 访问当前 brk 之外地址
- **WHEN** guest 在未扩展 brk 的情况下读写当前 heap 末端之外的 arena 地址
- **THEN** 触发受控 SIGSEGV/明确错误，而不是静默读写 1 GiB RW 区域

#### Scenario: guest pthread 请求超大栈
- **WHEN** guest 调用 `pthread_attr_setstacksize` 请求超过支持上限的栈并创建线程
- **THEN** 创建/属性设置按实现契约返回错误，不把尺寸截断为负/小值后继续创建

### Requirement: 内存边界声明不是安全沙箱

文档 MUST 明确 guest 与宿主共享同一地址空间，Weft 内存边界用于防止 guest 误伤宿主映射而非抵御恶意 guest；共享地址空间下 guest 本来可读写宿主可访问内存，不得把 `mem_ops` 或边界检查宣传为安全隔离。若需要恶意代码隔离，MUST 使用独立进程/地址空间，而不是依赖 wrapped libc 检查。

#### Scenario: 文档与 API 安全声明一致
- **WHEN** 用户阅读 `docs/api.md`/`docs/architecture.md` 的内存边界章节
- **THEN** 文档明确共享地址空间、非安全沙箱、`mmap` 检查的 TOCTOU 限制与推荐隔离方式，不承诺抵御恶意 guest
