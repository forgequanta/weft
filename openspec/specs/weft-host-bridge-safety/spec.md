# weft-host-bridge-safety Specification

## Purpose

定义 hostfunc/hostdata 注册表、callback bridge、符号解析与注销/卸载的安全并发契约，确保回调在注册、查询、分发、失效与卸载交错时保持内存安全和 ABI 正确。

## Requirements

### Requirement: 注册表与 callback 生命周期安全

callback state 与 registry entry SHALL 使用引用计数或等价 epoch/RCU 机制保护；查询、`foreach`、resolver 与 callback dispatch 在释放 registry 锁后 MUST 持有有效引用或使用不可变快照，不得在并发 prune/destroy 时访问已释放 entry；销毁 state 前 MUST 先阻止新分发并等待或延迟在途分发退出。

#### Scenario: 分发与注销并发
- **WHEN** 线程 A 通过 callback bridge 调用已注册宿主函数，同时线程 B 注销该 hostfunc
- **THEN** 至少一方获得安全的已注销/失败结果，不发生 UAF、死锁或访问已释放 signature/entry

#### Scenario: foreach 回调触发 prune
- **WHEN** 宿主在 registry `foreach` 回调中注销或触发内部 prune
- **THEN** 遍历保持内存安全，不因 entry 被释放而崩溃

### Requirement: 注册/注销与引擎操作无 ABBA 死锁

系统 MUST 禁止在持有 callback registry 锁时调用引擎 hook/loader 操作；符号解析路径 MUST 不在持有引擎操作锁时反向获取 registry 锁而形成死锁；所有跨模块调用 SHALL 遵守统一锁序或使用无锁快照。

#### Scenario: 并发加载与 hostfunc 注册
- **WHEN** 线程 A 加载需要符号解析的 guest 库，线程 B 同时注册/注销 hostfunc
- **THEN** 两个操作在有限时间内完成，不出现相互持锁等待

### Requirement: 精确失效与旧指针安全

`weft_unregister_hostfunc`、目标库最后一次 `dlclose` 与 `weft_unload` SHALL 只失效对应注册条目/所属库的 bridge 与调用桩；同一上下文中其它仍有效库的调用桩 MUST 继续可用；已注销或失效的旧 guest 回调指针调用 MUST 返回安全失败/可诊断错误或约定默认值，不得跳转到已释放宿主函数或 bridge 记录。

#### Scenario: 注销一个 hostfunc 不影响其它回调
- **WHEN** 宿主注册两个 hostfunc，注销其中一个后调用另一个
- **THEN** 被注销指针调用安全失败，另一个 hostfunc 仍按原签名正常执行

#### Scenario: 关闭无关库不使其它库 stub 失效
- **WHEN** 宿主持有库 A 的调用桩，同时关闭库 B 或减少 A 的一个非最后引用
- **THEN** 仍有效的库 A 调用桩继续工作，不被无关 `dlclose` 全局失效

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
