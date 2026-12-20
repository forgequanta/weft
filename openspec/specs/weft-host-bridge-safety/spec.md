# weft-host-bridge-safety Specification

## Purpose

定义 hostfunc/hostdata 注册表、callback bridge、符号解析与注销/卸载的安全并发契约，确保回调在注册、查询、分发、失效与卸载交错时保持内存安全和 ABI 正确。

## Requirements

### Requirement: 注册表与 callback 生命周期安全

注册表 SHALL 使用锁或等效同步保护共享元数据，使合法并发查询、符号解析、`foreach` 与注册/注销不同条目不产生数据竞争、UAF 或死锁；回调分发期间调用方 MUST 保证对应条目不会被并发注销/销毁。注销或上下文清理后可立即回收对应 entry/bridge 记录；系统 MUST NOT 为“注销与在途分发/后续旧指针调用重叠”提供永久安全失败或延迟回收契约。

#### Scenario: 合法并发注册与查询
- **WHEN** 线程 A 查询/分发已注册函数，线程 B 同时注册或注销另一个 hostfunc
- **THEN** 两个操作线程安全完成，不出现数据结构损坏、UAF 或死锁

#### Scenario: 分发与注销并发
- **WHEN** 线程 A 通过 callback bridge 分发已注册宿主函数，同时线程 B 注销同一条目
- **THEN** 属于调用方顺序错误（UB），不要求等待在途分发或保证安全失败；仅对不同条目的合法并发保证内部安全

#### Scenario: foreach 回调触发 prune
- **WHEN** 宿主在 registry `foreach` 回调中查询或修改其它注册条目并触发条目清理
- **THEN** 遍历保持内部数据结构安全，不因条目释放而破坏注册表

### Requirement: 注册/注销与引擎操作无 ABBA 死锁

系统 MUST 禁止在持有 callback registry 锁时调用引擎 hook/loader 操作；符号解析路径 MUST 不在持有引擎操作锁时反向获取 registry 锁而形成死锁；所有跨模块调用 SHALL 遵守统一锁序或使用无锁快照。

#### Scenario: 并发加载与 hostfunc 注册
- **WHEN** 线程 A 加载需要符号解析的 guest 库，线程 B 同时注册/注销 hostfunc
- **THEN** 两个操作在有限时间内完成，不出现相互持锁等待

### Requirement: 精确失效与旧指针安全

`weft_unregister_hostfunc`、最后一次 `dlclose` 与最后 `weft_unload` SHALL 清理对应条目/所属库的 bridge 与调用桩；同一上下文中其它仍有效库或条目的调用桩 MUST 继续可用。已注销或已卸载后的旧 guest 回调指针、旧调用桩立即失效，再次调用为调用方 UB，可能崩溃；MUST NOT 承诺安全失败、可诊断错误或约定默认值。

#### Scenario: 注销一个 hostfunc 不影响其它回调
- **WHEN** 宿主注册两个 hostfunc，注销其中一个后调用另一个
- **THEN** 另一个 hostfunc 仍按原签名正常执行，已注销旧指针不再被合法使用

#### Scenario: 关闭无关库不使其它库 stub 失效
- **WHEN** 宿主持有库 A 的调用桩，同时关闭库 B 或减少 A 的一个非最后引用
- **THEN** 仍有效的库 A 调用桩继续工作，不被无关 `dlclose` 全局失效

#### Scenario: 失效旧指针不承诺安全返回
- **WHEN** 卸载或注销成功后调用方仍使用保存的旧指针
- **THEN** 行为为未定义并可能崩溃，不作为安全失败或默认值契约验证

### Requirement: 符号解析语义与错误传播

符号解析 SHALL 维持 `guest 已加载库 → hostfunc/hostdata 注册表 → wrapped native → emulated x86 → 明确失败` 的优先级；resolver 的硬错误（如类型/种类冲突）MUST 立即作为重定位失败向上传播并保留诊断，不得被当作未找到继续回退；hostdata MUST 仅用于数据解析且不可调用；`UNKNOWN` 解析到 hostdata 时 MUST NOT 被错误替换为 bridge/alternate 代码地址。

#### Scenario: hostdata 被当作函数解析
- **WHEN** guest 对只注册为 hostdata 的名字发起函数符号解析
- **THEN** 加载/解析明确失败并报告 hostdata 不可调用，不回退到其它库或返回数据地址

#### Scenario: resolver 硬错误不被回退掩盖
- **WHEN** resolver 对请求返回种类冲突或内部错误而非未找到
- **THEN** 当前重定位立即失败，`weft_dlerror` 保留原始原因，不尝试其它 scope 后静默成功

#### Scenario: UNKNOWN 数据符号保留数据地址
- **WHEN** `dlsym`/未知种类解析命中一个同时存在 alternate 映射的 hostdata 地址
- **THEN** 返回仍为 hostdata 数据地址，不被改写为 bridge 代码地址

### Requirement: 回调 bridge 使用通用 ABI 分发

hostfunc callback bridge SHALL 通过通用签名 dispatcher 编组参数和返回值；系统 MUST NOT 直接用 NBL/Weft 签名字符串作为 box64 wrapper 名查表并调用不匹配的 wrapper；若保留 fallback，MUST 仅使用经过显式校验、语义完全一致的安全白名单映射，无法匹配时返回 `WEFT_ERR_UNSUPPORTED` 而不是错误调用。

#### Scenario: 无 dispatcher 的桥接请求
- **WHEN** 引擎层创建 callback bridge 时未安装通用 dispatcher 且签名不在安全白名单中
- **THEN** 创建失败并返回明确不支持错误，不会把整数参数错误传给 `FILE*`/XCB 等 box64 特殊 wrapper

#### Scenario: NBL 签名 `iFS` 回调
- **WHEN** 宿主以 Weft 签名 `iFS`（返回 int、参数 uint16_t）注册回调并通过 guest 调用
- **THEN** guest 的整数值按 uint16 正确传给宿主函数，不经过 `io_convert` 或任何 `FILE*` 转换

### Requirement: 注册规则与并发原子性

hostfunc/hostdata 注册 SHALL 在单次原子操作中完成冲突检查、条目创建/复用与必要绑定；重复注册与失败回滚 MUST NOT 注销或覆盖其它并发线程刚成功创建的条目；同一函数/名字不同签名或不同种类组合 MUST 按公开契约返回冲突错误且不产生可见副作用。

#### Scenario: 并发注册同名 hostfunc
- **WHEN** 两个线程同时注册同名同函数的 hostfunc，且其中一个路径后续绑定失败
- **THEN** 失败线程的回滚不会注销另一个线程已经成功发布的条目

#### Scenario: 同指针不同签名冲突
- **WHEN** 宿主已用签名 A 注册函数指针后以签名 B 再次注册同一指针
- **THEN** 返回明确冲突错误，原条目与 bridge 保持不变

### Requirement: 变参策略校验一致

变参 hostfunc 的注册校验与运行时计划 SHALL 使用同一规则；当前 `WEFT_VAARGS_NULL_TERMINATED` 仅支持 `'p'`，其它 `vaargs_type` MUST 在注册阶段返回 `WEFT_ERR_UNSUPPORTED`/`WEFT_ERR_INVALID`，不得注册成功后在首次调用才失败；运行时签名回调返回的签名 MUST 拒绝尾部 `V`/非法形式，并与所有入口保持一致。

#### Scenario: 注册不支持的 NULL 终止元素类型
- **WHEN** 宿主用 `WEFT_VAARGS_NULL_TERMINATED` 且 `vaargs_type='i'` 注册 hostfunc
- **THEN** 注册直接返回明确错误，注册表不新增条目，不创建 bridge

#### Scenario: 运行时签名返回带 V 的字符串
- **WHEN** 运行时签名回调返回 `"iFiiV"`
- **THEN** 调用返回 `WEFT_ERR_SIGNATURE`/明确不支持错误，不按截断后的参数个数读取 guest 栈

### Requirement: Bridge 透明与调用等价

注册并调用 hostfunc 时，guest 经 bridge 观察到的参数、返回值、错误传播、重入与 ABI 行为 SHALL 与按该签名直接调用宿主函数一致；bridge MUST 仅作为 ABI 适配实现细节，不新增不同于普通 Linux 函数指针的永久生命周期、撤销或安全失败语义。除明确的签名不支持、参数非法或注册冲突错误外，不得因经过 bridge 改变调用结果。

#### Scenario: 标量/聚合/浮点经 bridge 调用
- **WHEN** guest 通过 bridge 调用整数、指针、浮点、结构体与 `long double` 签名宿主函数
- **THEN** 参数传递、`inout` 修改与返回值与直接按同签名调用宿主函数一致

#### Scenario: 生命周期与普通函数指针一致
- **WHEN** 宿主函数仍已注册、目标 guest 代码与上下文均有效时调用已获取的 bridge 指针
- **THEN** 调用持续正常成功；注销/上下文卸载后旧指针失效，再次调用为调用方 UB，不承诺额外兜底
