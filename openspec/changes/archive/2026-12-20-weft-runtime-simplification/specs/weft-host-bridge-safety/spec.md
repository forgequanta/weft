# Spec Delta

## ADDED Requirements

### Requirement: Bridge 透明与调用等价

注册并调用 hostfunc 时，guest 经 bridge 观察到的参数、返回值、错误传播、重入与 ABI 行为 SHALL 与按该签名直接调用宿主函数一致；bridge MUST 仅作为 ABI 适配实现细节，不新增不同于普通 Linux 函数指针的永久生命周期、撤销或安全失败语义。除明确的签名不支持、参数非法或注册冲突错误外，不得因经过 bridge 改变调用结果。

#### Scenario: 标量/聚合/浮点经 bridge 调用
- **WHEN** guest 通过 bridge 调用整数、指针、浮点、结构体与 `long double` 签名宿主函数
- **THEN** 参数传递、`inout` 修改与返回值与直接按同签名调用宿主函数一致

#### Scenario: 生命周期与普通函数指针一致
- **WHEN** 宿主函数仍已注册、目标 guest 代码与上下文均有效时调用已获取的 bridge 指针
- **THEN** 调用持续正常成功；注销/上下文卸载后旧指针失效，再次调用为调用方 UB，不承诺额外兜底

## MODIFIED Requirements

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
