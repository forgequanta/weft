# Spec Delta

## ADDED Requirements

### Requirement: callback bridge 注销后重新注册与记录稳定

宿主注销某 `host_entry` 的 callback bridge 后，以同一 `host_entry + signature` 重新注册 MUST 成功并让 guest 之后对该 `host_entry` 的解析或调用到达新注册的目标，不得因底层 alternate 映射仍指向旧 bridge 而访问已释放记录；旧 bridge 指针在注销后的直接调用仍属调用方 UB，但引擎内部 MUST 保持映射到稳定且不悬垂的记录/桥接，直到引擎清理。同一 `host_entry` 以不同签名重新注册 MUST 返回冲突错误且不破坏已有映射。

#### Scenario: 注销后同签名重新注册

- **WHEN** 宿主注册回调 A、注销 A、再以相同 host_entry 与签名注册回调 B，随后 guest 解析并调用该 host_entry
- **THEN** guest 调用进入回调 B，不访问已释放的 A 记录，不发生崩溃或错误分发

#### Scenario: 注销后不同签名注册被拒绝

- **WHEN** 宿主注销某 host_entry 的签名 A bridge 后尝试以签名 B 为该 host_entry 创建 bridge
- **THEN** 注册返回明确冲突错误，旧 alternate 映射不被破坏，已注册的其它回调不受影响

#### Scenario: 引擎清理回收稳定记录

- **WHEN** 引擎最终清理时仍存在已注销但为映射稳定而保留的 callback 记录/bridge
- **THEN** 这些记录被统一回收，不留下跨引擎代际可达的悬垂状态，后续新引擎重新注册同 host_entry 正常工作

### Requirement: alternate 映射并发读写安全

进程全局 alternate 地址映射 MUST 在 guest 并发执行（解释器/动态翻译热路径查询映射）与宿主并发注册/注销 hostfunc（写入/更新映射）同时发生时保持数据竞争安全，不出现哈希表损坏、越界、UAF 或崩溃；写入路径 SHALL 串行化或使用不可变快照/RCU 风格发布，读取快路径 MUST NOT 与写入发生 rehash 竞争。

#### Scenario: 并发 guest 执行与 hostfunc 注册

- **WHEN** 线程 A 在 guest 中高频经 bridge 调用已注册 hostfunc，线程 B 同时注册与注销新的 hostfunc 改变 alternate 映射
- **THEN** 线程 A/B 在有限时间内完成，无数据竞争、崩溃或读取到损坏的 alternate 记录

#### Scenario: 并发注销后重新注册映射一致

- **WHEN** 一个线程反复注销并重新注册同一 host_entry 的 callback bridge，同时其它线程执行会查询 alternate 的 guest 代码
- **THEN** 查询结果始终是完整有效记录或合法不回退状态，不出现半更新指针或 UAF

### Requirement: callback 记录生命周期与透明调用边界

保留到引擎清理的 callback 记录 MUST 在已注销状态下拒绝或安全忽略不合法旧桥调用而不解引用已释放内存；重新注册后稳定桥接必须使用当前活记录的宿主入口、签名、token 与 dispatcher 配置，保证 guest 经 bridge 调用新回调的结果与直接调用一致。

#### Scenario: 注销期间旧 alternate 映射不再悬垂

- **WHEN** 回调注销后 guest 因缓存/解析仍持有旧 host_entry 的 alternate 映射并意外触发分发
- **THEN** 引擎不读取已释放内存，按未激活状态拒绝分发（该直接调用仍属调用方 UB，不作为安全返回契约）；重新注册后同一映射分发到新回调并返回正确结果
