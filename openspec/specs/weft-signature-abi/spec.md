# weft-signature-abi Specification

## Purpose

Weft 签名与 ABI 子系统负责解析类 NBL 签名、计算 x86_64 SysV 类型布局，并在 LoongArch64 宿主调用约定与 x86_64 guest 调用约定之间生成可复用的调用桩和参数/返回值编组。

## Requirements

### Requirement: 签名语法解析

系统 SHALL 解析类 NBL 签名语法 `<ret>F<args>`，支持基本类型 `v B b S s I i L l p f d D`、结构体 `H{...}`、联合体 `U{...}`、数组计数（如 `i2`）、嵌套类型、变参 `V`、`va_list` `A`；非法签名 MUST 返回明确错误且 MUST NOT abort/崩溃宿主。

#### Scenario: 合法签名解析
- **WHEN** 解析 `iFii`、`pFv`、`iFH{ii}`、`iFH{i2}`、`iFH{iH{i}}`、`iFpV`
- **THEN** 解析成功并得到正确返回类型与参数列表

#### Scenario: 非法签名拒绝
- **WHEN** 传入 `F`、未知类型字符、未闭合括号或错误数组计数
- **THEN** API 返回 NULL/错误码并给出可读错误信息，宿主继续运行

#### Scenario: 负向自检
- **WHEN** 测试 runner 故意篡改签名或期望值
- **THEN** 测试能够检测失败并报告 FAIL，不会恒通过

### Requirement: x86_64 类型布局与结构体语义

系统 SHALL 按 x86_64 SysV ABI 计算类型 `sizeof`/`alignof` 与成员偏移，覆盖嵌套结构体、数组、联合体、位域、packed 结构和尾填充；跨边界结构体 MUST 保持与 guest 编译器一致的布局与语义，无法支持的布局或类型 MUST 明确返回不支持错误而非静默错误调用。

#### Scenario: 常见结构体布局
- **WHEN** 解析并计算 8/12/16/24/32/64 字节结构体、嵌套结构体、数组和联合体布局
- **THEN** 计算结果与 x86_64 编译器生成的布局一致

#### Scenario: 位域布局
- **WHEN** 结构体包含不同底层类型、跨存储单元或带未使用位的位域
- **THEN** 布局与读写语义与 x86_64 编译器一致，原值往返不丢失

#### Scenario: packed 与对齐结构
- **WHEN** guest 使用 packed 结构或显式对齐属性
- **THEN** 引擎按实际布局编组参数/返回或明确拒绝不支持的组合

#### Scenario: 长双精度 D
- **WHEN** 函数签名使用 `D`（long double）作为参数或返回值
- **THEN** 引擎在 x86_64 80-bit x87 表示与 LoongArch IEEE binary128 之间按值转换，不进行原始位拷贝；超出支持范围时明确报错

### Requirement: x86_64 SysV 与宿主 ABI 编组

系统 SHALL 实现 x86_64 SysV 调用约定分类与编组：整数/指针使用 `rdi,rsi,rdx,rcx,r8,r9`，浮点使用 `xmm0-7`，超限参数按对齐规则入栈；结构体按八字节分类为 INTEGER/SSE/MEMORY，大于 16 字节或不可直接分类的结构体走 MEMORY；返回值使用 `rax/rdx`、`xmm0/xmm1` 或隐藏 sret 指针；调用前 guest 栈 MUST 保持 SysV 16 字节对齐。

#### Scenario: 整数与浮点寄存器溢出
- **WHEN** 调用含 8 个整数参数、10 个浮点参数或混合溢出参数的函数
- **THEN** 前 6 个整型/8 个浮点进寄存器，其余按 SysV 规则入栈且返回值正确

#### Scenario: 混合结构体按值传递
- **WHEN** 调用参数或返回值为含整数与浮点成员的 8/12/16/24/32 字节结构体
- **THEN** 寄存器/栈/sret 编组与 x86_64 编译器一致，往返值正确

#### Scenario: 小整数与布尔扩展
- **WHEN** 传递和返回 `bool`、`int8`、`uint8`、`int16`、`uint16`、`int32`、`uint32`
- **THEN** 符号/零扩展语义与 x86_64 ABI 一致，包括寄存器高位的未定义/扩展约定

#### Scenario: 隐藏 sret 与返回寄存器
- **WHEN** 函数返回大于 16 字节结构体或含多浮点字段的结构体
- **THEN** 隐藏 sret 指针传递正确，返回值从正确寄存器/内存位置取回

### Requirement: 宿主调用桩生成与缓存

`weft_dlsym_with_signature` 与 `weft_method_stub` SHALL 为指定 guest 函数入口和签名生成宿主可直接调用的入口；宿主侧 MUST 使用 libffi closure 或等效可移植机制，不得依赖宿主架构手写 trampoline、永久可执行槽池或永久共享 closure 上限。桩 MUST 按 `(ctx, entry, signature, 适用时的 lookup/owner 类别)` 缓存且线程安全，重复查询在有效期内语义一致；最后一次目标库关闭或上下文卸载后对应桩 MUST 释放/失效，再次调用属于调用方 UB，不承诺安全返回或继续可调用；关闭失败且目标仍有效时既有桩保持有效。

#### Scenario: 典型函数调用
- **WHEN** 宿主对 `hello`（`pFv`）、`add`（`iFii`）调用 `weft_dlsym_with_signature`
- **THEN** 返回可像本地 C 函数指针一样调用的入口，结果正确

#### Scenario: 同签名不同入口
- **WHEN** 两个不同 guest 函数使用相同签名分别生成调用桩
- **THEN** 各自调用到对应函数，不因签名缓存键冲突而互相串用

#### Scenario: 并发与重入调用桩
- **WHEN** 多个宿主线程同时首次解析同一签名并调用，或在回调中重入调用其他 guest 函数
- **THEN** 缓存初始化无竞态，调用结果正确且不破坏外层调用上下文

#### Scenario: 卸载后桩失效
- **WHEN** 目标库被最后 `dlclose` 或 `weft_unload` 成功后再次使用旧桩
- **THEN** closure、签名与记录已释放且不泄漏；旧指针行为属于 UB（可能崩溃），不要求安全失败、零值或错误码

#### Scenario: 跨宿主架构可构建
- **WHEN** 在没有 LoongArch `$r21` 约定的宿主上编译宿主调用桩源码或目标平台执行标准构建
- **THEN** 调用桩源码不因架构专用手写 thunk/`#error` 阻断编译，使用 libffi closure 或显式分架构的可移植实现；当前目标平台构建与 ABI 测试通过

### Requirement: 变参与 va_list 编组

系统 SHALL 支持签名中的 `V`（变参）与 `A`（va_list），在 x86_64 侧正确设置 `AL`（向量寄存器使用数）、构建寄存器保存区与溢出栈参数、遵循默认参数提升并处理与宿主 `va_list` 布局差异；变参签名解析来自固定签名或运行时签名回调/策略时 MUST 与 NBL 文档语义一致。

#### Scenario: printf 风格变参调用
- **WHEN** 调用接受 `%d %s %.2f %lld` 的变参 guest 函数或回调
- **THEN** 参数按默认提升与寄存器/栈规则传递，输出/返回值正确

#### Scenario: 变参溢出寄存器区
- **WHEN** 变参数量超过整型/向量寄存器可用数量
- **THEN** 超出部分按 x86_64 SysV 变参规则进入栈且仍可正确读取

#### Scenario: va_list 传递
- **WHEN** 签名以 `A` 结尾且调用方传入按 x86_64 ABI 构造的 `va_list`
- **THEN** 被调用方通过标准 `va_arg` 语义读取到正确参数；无法支持的布局返回明确错误
