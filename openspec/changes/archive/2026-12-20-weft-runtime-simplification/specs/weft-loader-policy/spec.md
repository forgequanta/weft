# Spec Delta

## MODIFIED Requirements

### Requirement: dlclose 引用、清理与调用桩归属

`dlclose` SHALL 按真实库引用计数与 `RTLD_NODELETE`/`RTLD_NOLOAD` 语义决定是否卸载依赖/目标库；真正卸载前 MUST 运行 guest `__cxa_atexit`/`.fini_array`/`.fini`、移除 atfork 项、清理关联 JIT/dynablock；最后一次成功关闭后属于该目标/上下文的调用桩 MUST 被清理，之后旧指针失效，再次调用属于调用方 UB。非最终关闭或关闭无关库 MUST 保持其它仍加载库的调用桩有效；最终关闭若失败且 handle/库保持有效，既有调用桩 MUST 继续保持有效，不得因尝试关闭提前永久失效。调用方 MUST 保证最终 `dlclose` 时无其它线程使用目标库或调用桩，不保证顺序时的行为属于 UB。

#### Scenario: 重复引用与依赖保留
- **WHEN** guest 库 A 依赖 B，宿主对 A/B 存在多个引用并逐个 `dlclose`
- **THEN** 在仍有引用时 A/B 保持映射且符号可查；最后一个引用关闭后才按顺序执行清理并解除映射

#### Scenario: 关闭库 B 不影响库 A 的 stub
- **WHEN** 宿主持有库 A 的调用桩并随后关闭库 B 或 A 的一个非最后引用
- **THEN** 库 A 仍在加载且其调用桩继续正常调用

#### Scenario: NODELETE 库符号仍可解析
- **WHEN** 以 `RTLD_NODELETE` 加载的库被 `dlclose` 到零引用
- **THEN** 映射与符号仍保留可解析，字节码/JIT 缓存安全保留，后续可正常调用

#### Scenario: 关闭失败保留既有调用桩
- **WHEN** 最后一次 `dlclose` 过程中 engine 返回失败且 handle/库仍保持有效
- **THEN** 调用方此前获取的该库调用桩继续可用，不被提前 tombstone 或释放

#### Scenario: 最终关闭与并发使用重叠属 UB
- **WHEN** 其它线程仍执行目标库代码或调用其调用桩时另一线程执行最终 `dlclose`
- **THEN** 行为为调用方顺序错误（UB），不承诺 `WEFT_ERR_BUSY`、等待或安全失败

#### Scenario: 最终关闭成功后旧调用桩失效
- **WHEN** 最后引用关闭成功且调用方随后使用保存的旧调用桩
- **THEN** 旧指针已失效，行为属于 UB 并可能崩溃，不作为安全返回契约验证
