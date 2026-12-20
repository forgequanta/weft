# weft-runtime Specification

## Purpose

Weft 运行时在 LoongArch64 宿主进程内提供引擎配置、生命周期、线程与 TLS、退出、fork/zygote、信号协同、内存边界和错误诊断能力，使 x86_64 共享库能够在同一进程内被安全地加载与调用。

## Requirements

### Requirement: 动态库产物与原生 API

系统 SHALL 交付动态共享库 `libweft.so` 与 `libweft-engine.so`；公开 API MUST 使用 `weft_` 前缀并接受显式 `weft_ctx *` 上下文，内部引擎 API MUST 使用 `weft_engine_` 前缀或显式私有内部接口；`libweft.so` MUST 仅导出约定的 16 个公开 `weft_*` 符号；`libweft-engine.so` 为内部实现库，其导出 MUST 由显式白名单与隐藏可见性控制，不得泄漏未授权 `my_*`/`my32_*` 或任意新增 `weft_*` 符号。

#### Scenario: 导出符号受控
- **WHEN** 构建完成后检查 `libweft.so` 与 `libweft-engine.so` 的动态符号表
- **THEN** `libweft.so` 仅存在约定的 16 个公开 `weft_*` 导出；`libweft-engine.so` 仅存在显式允许列表中的内部接口，不存在未授权 `my_*` 内部符号或任意自动泄漏的 `weft_*`

#### Scenario: 不依赖 libbox64 与 NBL 二进制
- **WHEN** 检查构建产物及其 `DT_NEEDED`/运行时依赖
- **THEN** 不依赖 `libbox64.so`、`libnbl.so` 或 `libbox64-shared.so`

#### Scenario: 宿主动态加载 API
- **WHEN** 宿主程序使用 `dlopen` 加载 `libweft.so` 并调用 `weft_load`
- **THEN** 获得可用 `weft_ctx`，且不改变宿主进程已有的非 Weft 符号绑定

### Requirement: 上下文配置与引用计数生命周期

`weft_load(const weft_config *)` SHALL 初始化或引用计数获取引擎上下文，`weft_unload` SHALL 释放引用；`weft_load(NULL)` MUST 使用默认配置；最后一个引用释放时 MUST 清理引擎上下文与仍有句柄的已加载库；配置 MUST 支持库搜索路径、dynarec 开关、跟踪、日志路径、退出策略、信号转发开关与 guest 栈大小，且 MUST NOT 修改宿主环境变量。

#### Scenario: 初始化与卸载
- **WHEN** 宿主调用 `weft_load(NULL)` 后立即调用 `weft_unload`
- **THEN** 初始化与清理成功返回且进程不崩溃

#### Scenario: 重复加载引用计数
- **WHEN** 同一进程多次调用 `weft_load` 并依次调用 `weft_unload`
- **THEN** 上下文在最后一个引用释放前保持可用

#### Scenario: 配置隔离
- **WHEN** 宿主进程预先设置 `LD_LIBRARY_PATH`/`BOX64_*` 等环境变量并使用不同 `weft_config`
- **THEN** 引擎按显式配置解析库路径与选项，且不修改宿主原有环境变量

#### Scenario: 无效配置
- **WHEN** 传入非法配置（如非法退出策略或 dynarec 取值）
- **THEN** `weft_load` 返回 NULL 且错误信息可读，不崩溃

#### Scenario: 卸载前静默
- **WHEN** 宿主准备调用 `weft_unload` 时已无并发 guest 调用、回调或信号处理在执行
- **THEN** 卸载完成并释放引擎与库资源；后续旧句柄和旧调用桩失效，再次使用属于调用方 UB（不承诺安全返回）；若存在并发使用则属于调用方顺序错误，行为在文档中明确为 UB

### Requirement: Linux 一致的退出语义

默认退出策略 MUST 遵循 Linux 进程语义：guest 调用 `_exit`/`_Exit` 时 MUST 直接终止进程且不执行清理；guest 调用 `exit` 时 SHALL 在调用线程执行 guest atexit/stdio 清理后终止进程。该路径 MUST NOT 调用 `endBox64()` 的全局卸载、等待其它翻译线程或释放上下文的清理流程。

#### Scenario: 多线程 guest 调用 exit
- **WHEN** guest 多个线程正在执行 translated 代码时其中一个线程调用 `exit(42)`
- **THEN** 进程以退出码 42 正常终止，且不出现 SIGSEGV/SIGABRT 或挂起超时

#### Scenario: exit 执行 guest 清理
- **WHEN** guest 注册 `atexit`/`__cxa_atexit` 后调用 `exit(42)`
- **THEN** 清理回调在进程终止前恰好执行一次，退出码为 42

#### Scenario: _exit 跳过清理
- **WHEN** guest 注册 `atexit` 后调用 `_exit(43)` 或 `_Exit(43)`
- **THEN** 清理回调不执行，进程以退出码 43 立即终止

#### Scenario: 调试退出策略需显式启用
- **WHEN** 配置显式选择 `PARK` 调试退出策略且 guest 调用 `exit`
- **THEN** 调用线程按该策略挂起而非终止进程，并可通过配置恢复默认 Linux 语义

### Requirement: 宿主线程与 guest 线程

引擎 SHALL 允许任意宿主线程（包括引擎初始化前已存在的线程）调用 guest 函数，并 SHALL 支持 guest 创建、join 和退出 pthread；每个线程 MUST 拥有独立的 guest 栈与 TLS 状态，guest 栈大小 MUST 可配置，线程退出 MUST 清理其模拟器状态。

#### Scenario: 宿主多线程并发调用
- **WHEN** 8 个宿主线程并发调用同一 guest 函数 10k 次
- **THEN** 所有返回值正确且无数据竞争、死锁或崩溃

#### Scenario: guest 线程与 TLS
- **WHEN** guest 创建 100 个线程并在线程局部变量中保存独立值后 join
- **THEN** 每个线程观察到自己的 TLS 值且线程退出清理无崩溃

#### Scenario: 初始化前已存在的宿主线程
- **WHEN** 宿主先创建线程池，随后初始化 Weft，再由线程池线程调用 guest
- **THEN** 调用成功且各线程上下文互不串扰

### Requirement: fork 与 zygote 安全

引擎 SHALL 保留 box64 对 guest `fork`/`vfork`/进程创建型 `clone`、guest `pthread_atfork` 回调、TLS/栈/tid 更新与子进程锁复位的支持；子进程 MUST 被标记为非创建者、不执行父进程资源清理，父进程 MUST 继续正常工作。

#### Scenario: guest fork 后子进程调用 guest
- **WHEN** guest 调用 `fork`，子进程继续调用 guest 函数
- **THEN** 子进程调用结果正确，退出后父进程仍可继续调用 guest

#### Scenario: 宿主 fork 后子进程调用 guest
- **WHEN** 宿主初始化 Weft 后自行 `fork`，子进程调用 guest 函数并卸载引擎
- **THEN** 子进程不释放父进程资源、不破坏父进程，父进程后续调用正常

#### Scenario: guest atfork 回调顺序
- **WHEN** guest 通过 `pthread_atfork`/`__register_atfork` 注册 prepare/parent/child 回调后 fork
- **THEN** prepare 逆序、parent 在父进程、child 在子进程按序执行

### Requirement: 信号协同与宿主共存

默认配置下引擎 MUST NOT 无条件覆盖宿主已有信号处理器或破坏 crashpad 语义：不得改变未涉及的信号（如 SIGUSR1/SIGTERM）的 disposition；若内部需要捕获同步异常信号，MUST 保存原处理器并在无法自行处理时转发给原处理器；卸载时 MUST 恢复原处理器。启用宿主转发配置时，宿主 SHALL 能通过显式接口把信号交给引擎处理并把未处理信号回退给宿主链。引擎 MUST 能在诊断日志中输出 guest PC 对应的 ELF 与偏移。

#### Scenario: 初始化不改变宿主 SIGUSR1/SIGTERM
- **WHEN** 宿主先安装 SIGUSR1/SIGTERM 处理器再初始化 Weft，随后宿主向自身发送信号
- **THEN** 宿主原处理器被调用且 Weft 不拦截该信号

#### Scenario: 保留并链式回退已有同步信号处理器
- **WHEN** 宿主在初始化前已安装 SIGSEGV 处理器，随后 guest 触发未被 guest 捕获的崩溃
- **THEN** 引擎在无法处理时把该信号交给宿主原处理器，且卸载后宿主原处理器仍可工作

#### Scenario: 转发 guest 信号
- **WHEN** 配置宿主转发模式且宿主把由 guest 触发的信号转发给引擎
- **THEN** 引擎按 guest 语义处理并返回处理结果，未处理时回退宿主处理器

#### Scenario: guest 崩溃诊断
- **WHEN** guest 故意访问非法地址并产生崩溃（在隔离进程中）
- **THEN** 日志包含 guest 指令地址、所属 ELF 路径和符号/偏移信息

### Requirement: guest 内存边界

引擎 SHALL 为 guest 分配受控地址区域；guest 的 `mmap`/`mprotect`/`munmap`/`brk` 请求 MUST 被限制在该区域或显式允许区域，禁止通过 `MAP_FIXED` 等方式覆盖宿主映射；超出允许范围或非法请求 MUST 明确失败，不得静默成功。

#### Scenario: 阻止覆盖宿主映射
- **WHEN** guest 请求以 `MAP_FIXED` 映射到宿主已有映射地址
- **THEN** 请求失败且宿主映射内容保持不变

#### Scenario: 合法 guest 内存分配
- **WHEN** guest 反复调用 `malloc/free`、`mmap/munmap` 在允许范围内分配内存
- **THEN** 分配与释放成功，不侵入宿主地址空间

#### Scenario: 非法地址与错误诊断
- **WHEN** guest 使用越界或非法地址触发错误
- **THEN** 引擎返回明确错误或产生可诊断的 guest 崩溃信息，不静默返回野指针
