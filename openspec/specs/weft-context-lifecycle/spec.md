# weft-context-lifecycle Specification

## Purpose

定义 Weft 进程级上下文、引擎生命周期、活动调用保护、错误/liveness、线程 TLS、fork 与退出清理的并发安全契约，确保卸载、重载、多线程和重入路径不会产生 UAF、死锁或无界泄漏。

## Requirements

### Requirement: 单例上下文与配置一致性

系统 SHALL 采用进程级单例 `weft_ctx` 引用计数语义；重复 `weft_load` 成功调用 MUST 增加引用并返回同一活动句柄、共享配置，配置与之不一致时 MUST 返回失败并设置可读错误；最后一个引用释放后 MUST 清理引擎并允许后续重新初始化。系统 MUST 不再维护多上下文独立命名空间、跨上下文 resolver 搜索或按上下文重复打开日志。

#### Scenario: 重复加载共享配置
- **WHEN** 宿主使用相同配置连续调用两次 `weft_load`
- **THEN** 两次调用返回同一活动上下文句柄，引用计数增加，且只初始化一个引擎配置与一个日志 sink

#### Scenario: 不同配置被拒绝
- **WHEN** 活动引擎已按配置 A 初始化后宿主以不同的 `dynarec`/`exit_policy`/`guest_stack_size`/`library_paths` 调用 `weft_load`
- **THEN** 该调用返回 `NULL`，`weft_dlerror(NULL)` 给出配置冲突说明，已有上下文不被改变

#### Scenario: 最后一个引用卸载后可重载
- **WHEN** 宿主释放最后一个上下文引用后再次使用重建后的配置调用 `weft_load`
- **THEN** 引擎按新配置重新初始化并可正常加载调用 guest 函数

### Requirement: ABI 版本握手与错误存储

`weft_config` 与引擎配置 SHALL 通过显式版本/结构尺寸字段握手；`libweft` MUST 在初始化引擎前校验引擎 ABI 版本，不匹配时返回明确错误而非继续调用。错误存储 MUST 为线程局部固定容量存储，不得为任意或已卸载上下文指针创建永久全局节点；非法/已卸载句柄 MUST 安全返回错误且不泄漏内存。

#### Scenario: 引擎 ABI 不匹配
- **WHEN** `libweft.so` 加载到 ABI 版本不兼容的 `libweft-engine.so`
- **THEN** `weft_load` 失败并给出可读版本不匹配错误，不进行不兼容的引擎调用

#### Scenario: 非法句柄错误不增长全局状态
- **WHEN** 宿主重复用大量不同伪造或已卸载 `weft_ctx *` 指针调用公开 API
- **THEN** 每次调用安全失败，进程全局节点/tombstone 数量与内存不随这些调用增长

### Requirement: 活动调用保护与卸载协议

系统 SHALL 为进入引擎的 guest 调用、callback 分发、信号处理以及 loader 打开/解析/关闭等 API 操作维护活动引用；当存在活动调用或操作时，最后一个引用的 `weft_unload` MUST 返回 `WEFT_ERR_BUSY` 并保持引擎可用，不得释放正在使用的引擎状态；系统 MUST 在无活动引用时才执行最终清理并安全失效旧句柄/旧调用桩。

#### Scenario: 卸载时仍有在途 guest 调用
- **WHEN** 线程 A 正在执行 guest 调用且线程 B 对最后一个上下文引用调用 `weft_unload`
- **THEN** 线程 B 得到 `WEFT_ERR_BUSY`，线程 A 的调用正常完成，引擎状态保持有效

#### Scenario: 回调内重入卸载
- **WHEN** guest 回调进入宿主函数且宿主函数在回调返回前调用 `weft_unload`
- **THEN** 卸载返回 `WEFT_ERR_BUSY`，不会在返回路径释放当前回调所依赖的引擎状态

#### Scenario: 静默后卸载成功
- **WHEN** 所有 guest 调用/回调/信号处理均已返回且宿主释放最后一个引用
- **THEN** `weft_unload` 成功清理引擎，旧上下文句柄和旧调用桩后续调用安全失败

### Requirement: 统一锁序与禁止持锁调用外部代码

系统 MUST 定义并遵守全局锁获取顺序；任何模块 MUST NOT 在持有内部互斥锁时调用引擎 hook、guest 构造/析构/resolver、用户回调或其它可能重入 Weft API 的代码；需要执行此类操作时 SHALL 先在锁内获取对象引用/状态，释放锁后执行，再用 generation 复核结果。

#### Scenario: 并发注册与符号解析不死锁
- **WHEN** 线程 A 执行 `weft_dlopen`/`weft_dlsym` 并触发符号解析，同时线程 B 执行 `weft_register_hostfunc`
- **THEN** 两个线程在有限时间内完成，不出现 `g_cb_lock` 与引擎 `op_lock` 的 ABBA 死锁

#### Scenario: guest fini 重入 Weft API
- **WHEN** `weft_unload` 关闭 guest 库时 guest 析构函数调用 `weft_load` 或 `weft_dlerror`
- **THEN** 不出现非递归状态锁自死锁；重入操作按当前生命周期状态安全成功或返回明确错误

### Requirement: 线程 TLS 生命周期

引擎 MUST 将每个宿主线程的模拟器状态与当前引擎实例绑定；卸载/重载后旧线程 MUST 不得复用指向已释放引擎上下文的 `x64emu_t`。线程退出、引擎卸载与重复初始化 MUST 清理或失效对应线程状态并回收/复位 pthread key，不得泄漏 guest 栈或对已释放上下文执行析构。

#### Scenario: 线程池线程在重载后继续调用
- **WHEN** 宿主线程池线程调用 guest 后保持存活，另一线程执行最后一次 `weft_unload` 并重新 `weft_load`，随后该线程池线程再次调用 guest
- **THEN** 调用使用新引擎上下文成功执行，不访问旧已释放内存

#### Scenario: 重复加载卸载不泄漏 pthread key
- **WHEN** 宿主在同一进程反复执行初始化、调用与清理循环
- **THEN** 线程 key 与线程模拟器状态不会随循环次数无界增长，宿主线程退出时可安全清理

### Requirement: fork 与 atfork 安全

系统 MUST 仅在进程内注册一次引擎/运行时 atfork 回调并支持重复 load/unload；fork prepare/parent/child MUST 按固定锁序静默或在仍有活动操作时明确拒绝；子进程 MUST 在用户 child 回调执行前重置所有内部锁（含清理锁、loader/registry/bridge/signal 锁）并看到一致的链表/状态，用户回调 MUST NOT 在持有内部锁时被调用。

#### Scenario: 静默点 fork 后子进程调用 guest
- **WHEN** 宿主在无并发 Weft API/回调调用时 fork，子进程继续调用 guest 并卸载
- **THEN** 子进程不死锁、不破坏父进程，后续可安全清理

#### Scenario: fork 时另一线程正在注册 atexit
- **WHEN** 一个 guest 线程正在注册 atexit 时另一线程 fork，子进程随后执行清理或退出
- **THEN** 子进程清理锁已复位，不因继承锁定状态而永久死锁

#### Scenario: 反复重载不累积 atfork 项
- **WHEN** 宿主反复初始化/清理引擎多次
- **THEN** 后续 fork 不会重复执行旧引擎实例的 atfork 回调，也不会泄漏 atfork 条目

### Requirement: 退出与清理并发安全

系统 SHALL 对 per-ELF 与全局 cleanup 列表使用一致的同步；多线程同时触发退出或 atexit 注册 MUST 不重复执行清理项、不越界/UAF；线程局部清理 MUST 在相关 DSO 卸载前执行；`_exit`/`_Exit` 与 `PARK`/`RETURN_ERROR` 的语义 MUST 在 API 文档中明确并与实现一致。

#### Scenario: 多线程同时 exit
- **WHEN** guest 多线程同时调用 `exit`/注册 atexit 且进程处于退出清理阶段
- **THEN** 每个清理项最多执行一次，无竞态崩溃或 UAF，进程按约定退出码结束

#### Scenario: 线程 TLS 析构引用 DSO 代码
- **WHEN** 引擎清理期间某线程存在使用 guest DSO 线程局部存储的析构函数
- **THEN** 该析构在对应 DSO 解除映射前执行，不跳转到已卸载代码

### Requirement: 清理顺序与旧调用桩失效

`weft_unload`/`dlclose` MUST 按“阻止新调用 → 等待或拒绝在途调用 → 使相关调用桩安全失败 → 执行 guest 清理/卸载 DSO/释放状态”的顺序执行；旧库或旧上下文调用桩后续调用 MUST 安全返回失败或默认值，不进入已解除映射代码；卸载后 MUST 清理关联的 bridge/callback 记录，不留下可达的悬垂记录。

#### Scenario: 卸载后调用旧 stub
- **WHEN** 宿主保存 `weft_method_stub`/`weft_dlsym_with_signature` 返回的指针，在目标库/上下文卸载后再次调用
- **THEN** 调用安全失败（不 SIGSEGV、不跳入已卸载代码），并满足公开 API 的返回约定

#### Scenario: 卸载仍有 bridge 记录
- **WHEN** 引擎清理时仍存在由 guest JIT/alternate 缓存的 callback bridge
- **THEN** 这些 bridge 不再指向已释放记录或宿主函数，调用得到安全失败结果
