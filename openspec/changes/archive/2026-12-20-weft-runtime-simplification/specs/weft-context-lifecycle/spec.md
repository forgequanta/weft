# Spec Delta

## MODIFIED Requirements

### Requirement: ABI 版本握手与错误存储

`weft_config` 与引擎配置 SHALL 通过显式版本/结构尺寸字段握手；`libweft` MUST 在初始化引擎前校验引擎 ABI 版本，不匹配时返回明确错误而非继续调用。错误存储 MUST 为线程局部有界存储，不得为任意或已卸载上下文指针创建永久全局节点，也不得随伪造指针调用无界增长；对已卸载/失效上下文指针的再次使用属于调用方 UB，不承诺安全返回。

#### Scenario: 引擎 ABI 不匹配
- **WHEN** `libweft.so` 加载到 ABI 版本不兼容的 `libweft-engine.so`
- **THEN** `weft_load` 失败并给出可读版本不匹配错误，不进行不兼容的引擎调用

#### Scenario: 非法句柄错误不增长全局状态
- **WHEN** 宿主重复用大量不同非法/伪造指针触发错误路径
- **THEN** 错误存储不创建永久全局节点或 tombstone，进程内存不随调用次数增长；不承诺已卸载真实指针后续调用安全

### Requirement: 活动调用保护与卸载协议

系统 MUST NOT 为卸载/关闭维护跨线程活动调用 pin、在途调用等待或 `WEFT_ERR_BUSY` 协商；最后一次 `weft_unload` 的成功清理以调用方已保证没有其它线程、回调或信号处理正在使用该上下文为前提。满足该顺序时卸载 MUST 执行 guest 清理并释放资源；卸载与调用/回调/信号重叠、或继续使用旧句柄/旧桩属于调用方 UB，可能崩溃，不承诺检测、等待或安全失败。

#### Scenario: 卸载时仍有在途 guest 调用
- **WHEN** 一个线程正在调用 guest，另一线程同时释放最后上下文引用
- **THEN** 属于调用方顺序错误（UB），不要求返回 `WEFT_ERR_BUSY`、等待调用完成或阻止崩溃

#### Scenario: 回调内重入卸载
- **WHEN** guest 回调进入宿主函数且在回调返回前释放最后上下文引用
- **THEN** 属于调用方顺序错误，行为未定义，文档明确不支持将该序列作为安全用法

#### Scenario: 静默后卸载成功
- **WHEN** 调用方保证所有 guest 调用、回调和信号处理已结束并释放最后一个上下文引用
- **THEN** `weft_unload` 执行清理成功并释放资源，后续重新 `weft_load` 可用；旧句柄/旧桩失效，再次使用属于 UB

### Requirement: fork 与 atfork 安全

系统 MUST 仅在进程内注册一次引擎/运行时 atfork 回调并支持重复 load/unload；fork 回调 MUST 按固定顺序执行，在用户 child 回调前重置全部内部锁（含清理锁、loader/registry/bridge/signal 锁）并保持链表/状态一致；用户回调 MUST NOT 在持有内部锁时被调用。atfork prepare/child 路径 MUST 避免依赖新堆分配成功或对可能被继承持有的锁做不安全操作；guest 的 `pthread_atfork`/`__register_atfork` 注册、注销移除与 fork 遍历 MUST 使用锁/快照保护，且 MUST NOT 在持内部锁时调用 guest 回调；无法完整快照的非静默多线程 fork 限制 MUST 在文档中明确。

#### Scenario: 静默点 fork 后子进程调用 guest
- **WHEN** 宿主在无并发 Weft API/回调调用时 fork，子进程继续调用 guest 并卸载
- **THEN** 子进程不死锁、不破坏父进程，后续可安全清理

#### Scenario: fork 时另一线程正在注册 atexit
- **WHEN** 一个线程正在注册 atexit 时另一线程 fork，子进程随后执行清理或退出
- **THEN** 子进程清理锁已复位，不因继承锁定状态而永久死锁

#### Scenario: 反复重载不累积 atfork 项
- **WHEN** 宿主反复初始化/清理引擎多次
- **THEN** 后续 fork 不会重复执行旧引擎实例的 atfork 回调，也不会泄漏 atfork 条目

#### Scenario: atfork 路径不依赖新堆分配
- **WHEN** fork 发生时已注册用户 atfork 回调
- **THEN** prepare/parent/child 使用预分配或不可变快照，不因一次 `malloc`/`free` 失败或分配器状态破坏子进程锁复位

#### Scenario: guest atfork 注册与 fork 并发
- **WHEN** 一个 guest 线程调用 `pthread_atfork`/`__register_atfork` 或库卸载移除 atfork 条目，同时另一线程执行 fork
- **THEN** atfork 表读写受锁或不可变快照保护，遍历/回调不在持有该内部锁时执行，不出现越界/UAF 或子进程死锁

### Requirement: 清理顺序与旧调用桩失效

`weft_unload`/`dlclose` 在调用方保证静默的前提下，MUST 先限制本次关闭目标的新解析入口，再执行 guest 清理/卸载 DSO，确认成功后才释放或断开对应调用桩与 bridge 记录并清理状态；成功后旧库或旧上下文的调用桩、旧 bridge 立即失效并回收，再次调用属于调用方 UB，不承诺安全返回或默认值，也不留下可达的悬垂记录。关闭失败且库/上下文仍有效时，属于该仍有效对象的调用桩、正常符号解析与使用 MUST 保持有效，不得因失败尝试提前永久失效或丢失可见性。

#### Scenario: 卸载后调用旧 stub
- **WHEN** 宿主保存 `weft_method_stub`/`weft_dlsym_with_signature` 返回的指针，在目标库/上下文卸载成功后仍再次调用
- **THEN** 行为属于调用方 UB，可能崩溃；不要求安全失败或返回默认值，测试不将该误用作为契约断言；资源必须已释放

#### Scenario: 卸载仍有 bridge 记录
- **WHEN** 引擎清理时释放或断开仍存在的 callback bridge 记录
- **THEN** 不再有可达的悬垂注册状态；清理后旧 bridge 指针不再被合法使用，误用属于 UB

#### Scenario: 关闭失败保留有效桩
- **WHEN** engine `dlclose` 返回失败且 handle 与目标库仍保持加载有效
- **THEN** 调用方此前获取的该库调用桩保持有效并可继续正常调用，正常符号解析/使用也不丢失可见性
