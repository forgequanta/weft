# Spec Delta

## MODIFIED Requirements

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
