# Spec Delta

## MODIFIED Requirements

### Requirement: guest 调用宿主函数指针

系统 SHALL 使 guest 使用原始宿主函数指针（或按名字解析出的宿主入口）调用宿主函数：注册时 MUST 建立 x86 侧可调用 bridge 与宿主地址映射，使 guest 的间接/直接 call 正确转到宿主管线；参数与返回值 MUST 按注册签名在 x86_64 与 LoongArch64 ABI 间编组，宿主回调通过 `ffi_call` 或等效机制调用。

#### Scenario: 标量与指针回调
- **WHEN** guest 通过函数指针调用注册的 `int/uint32/int64/uint64/bool/float/double` 参数与返回值宿主函数
- **THEN** 含 NaN、负数与边界值时结果正确

#### Scenario: 字符串与结构体回调
- **WHEN** guest 调用签名为字符串指针、`inout` 指针或结构体返回值的宿主函数
- **THEN** guest 可读取返回值、修改 `inout` 内存且结构体字段往返正确

#### Scenario: 多回调与 NULL 回调
- **WHEN** guest 函数接收 4/8 个回调指针并按序调用，或传入 NULL 回调
- **THEN** 非 NULL 回调按序正确执行，NULL 不导致崩溃且 guest 按约定返回默认/错误值

#### Scenario: 回调重入
- **WHEN** 宿主回调内再次调用 guest 函数，guest 再调用宿主回调形成 2–3 层嵌套
- **THEN** 嵌套调用保持各自寄存器/栈/返回值上下文，最终结果正确

#### Scenario: 多线程与后台线程回调
- **WHEN** guest 创建 8 个线程并发触发宿主回调总计 10k 次，或后台线程延迟回调后返回
- **THEN** 宿主计数与返回值正确，无线程串扰、崩溃或竞态

#### Scenario: 错误路径不崩溃
- **WHEN** 宿主回调返回错误码/NULL 或 guest 传入 NULL 回调指针
- **THEN** 上层能检测错误且进程不产生 SIGSEGV

### Requirement: 注销与生命周期安全

`weft_unregister_hostfunc` SHALL 立即移除对应注册条目，使后续符号解析失败且不再返回该入口；注销前调用方 MUST 保证没有在途或后续分发会使用该回调。注销后旧函数指针立即失效，再次调用属于调用方 UB，可能崩溃；系统 MUST NOT 承诺旧指针继续可调用、返回安全失败或永久保留 bridge 记录。引擎卸载或上下文清理后关联注册状态与缓存 MUST 被释放且不泄漏；box64 无法删除的 alternate 映射残留属于实现层限制，不构成旧指针可调用保证。

#### Scenario: 注销后按名字解析失败
- **WHEN** 注销已注册 hostfunc 后新加载引用该名字的 guest 库
- **THEN** 符号解析失败并报告缺失，不回退到已注销入口

#### Scenario: 注销后旧指针调用安全失败
- **WHEN** 宿主注销 hostfunc 后仍通过旧指针调用并越过调用方顺序要求
- **THEN** 行为属于未定义，可能崩溃；契约不要求安全失败、可诊断错误或零值，测试不将该调用结果作为行为保证

#### Scenario: 卸载清理
- **WHEN** 宿主调用 `weft_unload` 释放最后上下文引用
- **THEN** 注册表、bridge 记录与关联缓存被释放，后续重新 `weft_load` 行为正常
