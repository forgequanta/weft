# Spec Delta

## ADDED Requirements

### Requirement: dynarec 链接与宿主调用窗口的信号帧完整性

当同步或异步信号交付在 LA64 dynarec 的块链接入口（`la64_next`/未链接目标路径）或 dynarec 主动调用宿主 C 代码的窗口中时，引擎构造的 guest 信号帧 MUST 包含与进入该窗口前一致的完整 guest GPR、RSP、RIP 与 EFLAGS；LBT 启用时 MUST 合并 LBT 维护的标志位后再写回 guest EFLAGS；信号若落在寄存器溢出指令序列中间，不得向 guest handler 暴露半新半旧的寄存器/栈状态。链接器修改返回 RIP 后，后续窗口的信号帧 MUST 反映新的 RIP。

#### Scenario: LBT 模式下信号落在 LinkNext

- **WHEN** 主机启用 LBT，guest 执行一条修改 EFLAGS 的算术/逻辑指令后跳转到未链接块，信号在块链接 C 代码执行期间到达
- **THEN** guest 信号处理器/ucontext 观察到的新 EFLAGS 包含正确的 CF/PF/AF/ZF/SF/OF，不是旧值或 0

#### Scenario: 信号落在寄存器溢出指令中间

- **WHEN** 测试夹具使信号精确落在 dynarec 保存 guest 寄存器到模拟器状态的指令序列中间
- **THEN** guest 信号帧中所有 GPR/RSP/RIP/EFLAGS 来自同一时刻的一致状态，guest handler 返回后原 guest 执行正确恢复

#### Scenario: LinkNext 改写返回 RIP

- **WHEN** 块链接路径通过返回地址槽改写下一 guest RIP 后信号到达
- **THEN** 信号帧与后续恢复使用的 guest RIP 与改写后的目标一致，不使用入口旧 RIP

#### Scenario: 其它宿主 C 调用入口状态完整

- **WHEN** 信号在 dynarec 调用外部 C/helper 的路径中到达且无对应 dynablock
- **THEN** 信号帧仍包含调用点前完整 guest GPR/EFLAGS/RSP/RIP，而不只是部分保存的寄存器

### Requirement: guest 寄存器布局偏移可验证

汇编信号/链接路径对模拟器寄存器、EFLAGS 与 RIP 字段的偏移访问 MUST 与 C 结构体布局由构建期断言或共享生成定义绑定；结构体布局变化时构建 MUST 失败或偏移同步更新，不得静默使用错误偏移。

#### Scenario: 布局不匹配被编译期拦截

- **WHEN** 修改模拟器状态结构体导致 `regs`/`eflags`/`ip` 偏移变化而未同步汇编宏
- **THEN** 构建因静态断言/布局校验失败而中止，不产出信号帧损坏的引擎库
