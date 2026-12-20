# Spec Delta

## ADDED Requirements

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

## MODIFIED Requirements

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
