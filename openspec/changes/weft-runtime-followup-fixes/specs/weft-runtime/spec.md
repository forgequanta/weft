# Spec Delta

## ADDED Requirements

### Requirement: guest pthread_once 完成、取消与 fork 活性

guest 的 `pthread_once`/`__pthread_once`/`call_once` MUST 保证回调副作用完成后才向其它线程发布完成状态；等待者 MUST 在回调正常完成后看到副作用；回调因 `pthread_exit`、`pthread_cancel`、guest `longjmp` 或其它异常路径未正常返回时，控制块 MUST 被恢复为可重试状态并唤醒/解除等待者，不得永久停在 in-progress。fork 时若另一线程正在执行回调，孤儿子进程后续调用同一控制块 MUST NOT 永久阻塞，应能重新执行或得到明确可恢复状态。

#### Scenario: 多线程并发只执行一次且可见副作用

- **WHEN** 多个 guest 线程同时对同一 `PTHREAD_ONCE_INIT` 控制块调用 `pthread_once`，回调写入共享标志并延迟返回
- **THEN** 回调恰好执行一次，所有线程返回时都能观察到回调写入的副作用

#### Scenario: 回调中 pthread_exit 或取消

- **WHEN** 执行 `pthread_once` 回调的线程在回调内调用 `pthread_exit` 或被取消，另一线程同时等待该控制块
- **THEN** 等待线程被解除阻塞，控制块不永久停在 in-progress，后续调用可重新执行回调

#### Scenario: 回调中 guest longjmp

- **WHEN** 回调内 guest `longjmp` 跳过回调正常返回路径
- **THEN** 后续其它线程或同线程再次调用同一控制块不会永久挂死，控制块可恢复并重新执行初始化

#### Scenario: fork 时另一线程正在执行回调

- **WHEN** 线程 A 正在执行某 once 回调时线程 B `fork`，子进程随后调用同一控制块
- **THEN** 子进程不会永久等待已不存在的线程 A，能在超时内完成或重新执行初始化

### Requirement: 嵌套 pthread_once 与 guest 状态编码兼容

`pthread_once` 实现 MUST 支持同一线程在回调内嵌套调用另一个（以及同一实现路径下的）`pthread_once` 而不覆盖外层回调上下文；控制块状态编码 SHALL 采用 guest glibc 兼容的 `0=未初始化、1=进行中、2=完成` 约定，避免与 guest 直接读取或混合路径冲突。

#### Scenario: 嵌套 once 回调

- **WHEN** guest once 回调 A 内调用 once B，B 的回调成功完成后 A 继续执行
- **THEN** A、B 回调都使用各自正确回调执行一次，外层上下文不被内层覆盖，最终两者都处于完成状态

#### Scenario: 控制块终态兼容 guest 约定

- **WHEN** guest 在 `pthread_once` 完成后直接检查控制块整数值
- **THEN** 其值符合 guest glibc 语义的完成状态（2），不会把完成状态误读为进行中

### Requirement: 宿主与 guest errno 调用边界隔离

宿主调用 guest 前 MUST 保存宿主线程 errno 并在返回后恢复；guest 调用宿主回调前 MUST 保存 guest errno 并在回调返回后恢复，避免宿主回调或内部 wrapper/syscall 的 errno 修改泄漏到另一侧；内部辅助操作（如 once 等待/唤醒、引擎同步）MUST 保存并恢复 errno，仅 guest 显式 libc/syscall 调用的失败按 Linux 语义更新 guest errno。

#### Scenario: 宿主 errno 跨 guest 调用保持

- **WHEN** 宿主设置 errno 为哨兵值后通过 Weft 调用 guest 函数，guest 执行会设置 errno 的失败 libc 调用并返回
- **THEN** 返回到宿主后 errno 仍为调用前的哨兵值，guest 期间自己的 errno 语义仍正常

#### Scenario: guest errno 跨 hostfunc 回调保持

- **WHEN** guest 设置 errno 为哨兵值后经 callback bridge 调用会失败并修改 errno 的宿主函数
- **THEN** 回调返回 guest 后 guest 观察到的 errno 仍为调用前的哨兵值

#### Scenario: pthread_once 竞争不污染 errno

- **WHEN** 多线程竞争 `pthread_once` 并在调用前设置不同 errno，等待者经历竞争唤醒后返回
- **THEN** 各线程返回后 errno 与调用前一致，不因内部等待/唤醒变成 `EAGAIN`/`EINTR`
