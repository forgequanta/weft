# weft-host-bridge Specification

## Purpose

Weft 宿主桥接子系统负责把宿主函数与数据符号暴露给 x86_64 guest，并把 guest 回调转发到宿主任意 C 函数，支持按名字符号回退、任意签名、重入、多线程和变参策略。

## Requirements

### Requirement: hostfunc 与 hostdata 注册表

系统 SHALL 提供线程安全的 `weft_register_hostfunc`、`weft_register_hostfunc_with_callback`、`weft_register_hostfunc_with_callback_arg`、`weft_register_hostfunc_with_vaargs_policy`、`weft_register_hostdata` 与 `weft_unregister_hostfunc`；同名同签名重复注册 SHALL 复用，同指针或同名不同签名冲突 MUST 报错；注册表 MUST 支持 guest 执行期间并发查询与更新。

#### Scenario: 注册并调用宿主函数
- **WHEN** 宿主注册 `host_i`（签名 `iFip`）并把该指针传给 guest，由 guest 调用
- **THEN** guest 调用到宿主函数并得到正确返回值

#### Scenario: 重复注册与签名冲突
- **WHEN** 同一指针同签名重复注册，随后以不同签名再次注册同一指针
- **THEN** 首次重复注册成功复用，不同签名注册返回明确冲突错误

#### Scenario: 注册表并发访问
- **WHEN** 一个线程执行 guest 并查询/调用注册函数，另一线程同时注册或注销其它符号
- **THEN** 操作线程安全，不出现 UAF、死锁或错误解析

#### Scenario: 无效注册参数
- **WHEN** 传入 NULL 入口、空名称、非法签名或空 hostdata 地址
- **THEN** 返回明确错误且不写入注册表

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

### Requirement: 按名字的符号解析回退

guest 未定义符号与 GOT/PLT 重定位解析 SHALL 按优先级 `guest 已加载库 → hostfunc 注册表 → wrapped native 库 → emulated x86 库 → 明确失败` 进行；hostdata SHALL 仅参与数据符号重定位且 MUST NOT 作为可调用函数；解析失败 MUST 返回非空 `dlerror`/明确错误。

#### Scenario: guest 未定义符号命中 hostfunc
- **WHEN** guest 库引用未定义函数符号 `test_host_i`，宿主在加载前注册同名 hostfunc
- **THEN** 重定位解析到该宿主函数，guest 通过 PLT/GOT 调用成功

#### Scenario: hostdata 数据重定位
- **WHEN** guest 库引用未定义数据符号且宿主通过 `register_hostdata` 注册该地址
- **THEN** guest 数据重定位指向宿主数据对象，读写结果一致且不能调用该地址

#### Scenario: 解析优先级
- **WHEN** 同名符号同时存在于 guest 已加载库、hostfunc 注册表和 wrapped/emulated 库
- **THEN** 按约定优先级选择最高优先级提供者

#### Scenario: 解析失败不留野指针
- **WHEN** guest 符号在所有来源均不存在
- **THEN** 解析失败并报告缺失符号名和库名，不静默返回 0 或随机地址

### Requirement: 变参宿主函数注册语义

系统 SHALL 支持 NBL 文档中的变参宿主函数注册方式：`register_hostfunc_with_callback` 在调用时通过宿主回调返回变参部分签名；`register_hostfunc_with_callback_arg` 从指定固定参数（如格式字符串）推导变参签名；`register_hostfunc_with_vaargs_policy` 支持 `NULL` 结尾策略与终止符计数语义；变参部分 MUST 正确结合 x86_64 `AL`、默认提升、寄存器/栈溢出规则执行。

#### Scenario: 运行时签名回调
- **WHEN** 宿主以固定签名 `iFiiV` 与回调 `get_args`（`vFpp`）注册变参函数，guest 传入固定参数与运行时决定的变参
- **THEN** 宿主回调被调用以获取变参签名，参数按该签名编组并调用宿主函数成功

#### Scenario: 指定固定参数推导变参
- **WHEN** 使用 `register_hostfunc_with_callback_arg` 从签名为 `iFppppA` 的固定参数索引 2 选择格式字符串
- **THEN** 引擎调用宿主签名回调获取变参部分并按 `va_list`/变参规则执行

#### Scenario: NULL 结尾策略
- **WHEN** 使用 `NBL_VAARGS_NULL_TERMINATED` 注册指针变参函数，并测试 `include_terminator` 两种取值
- **THEN** 参数列表按 NULL 终止语义解析且终止符计数行为与配置一致

#### Scenario: 变参回调多参数溢出
- **WHEN** 变参回调接收的变参数量超过寄存器区容量
- **THEN** 超出参数从栈读取正确，结果与预期一致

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
