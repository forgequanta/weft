# Spec Delta

## Purpose

定义嵌入式 Weft 中 guest 进程执行 x86_64 ELF/helper 的目标解析、Linux 兼容失败语义、私有配置传递、环境隔离以及 `weft-exec` 部署契约。

## ADDED Requirements

### Requirement: guest exec 目标解析与语义分流

guest 调用 `execve`/`execv`/`execvp`/`execvpe`/`posix_spawn`/`posix_spawnp` 时，系统 MUST 先解析目标文件类型与执行语义：x86_64 ELF 通过嵌入式 guest 执行通道运行；宿主原生 ELF 与由宿主解释器处理的脚本按宿主 `execve` 语义直接执行；shebang 解释器为 guest x86 ELF 时 MUST 递归解析并将解释器与脚本参数传入 guest 通道；非法/循环 shebang 或不可支持架构 MUST 返回明确 `ENOEXEC`/`ELOOP` 错误而不是把宿主二进制误当 guest ELF。

#### Scenario: x86_64 ELF fork+exec 由 guest helper 运行

- **WHEN** 嵌入式 guest 对有效 x86_64 ELF helper 调用 `fork` 后 `execve`，传入自定义 argv 与 envp
- **THEN** 子进程通过 `weft-exec` 运行该 guest ELF，观察到原始 argv[0]、其余参数与精确的 envp，父进程不被替换

#### Scenario: 宿主原生 ELF 直接执行

- **WHEN** guest 调用 `execve` 指向一个 LoongArch 原生 ELF 或 shebang 指向宿主原生解释器
- **THEN** 直接走宿主 `execve` 语义执行该程序，不尝试用 Weft 把宿主 ELF 当作 x86_64 ELF 加载

#### Scenario: x86 shebang 解释器

- **WHEN** guest 执行 shebang 指向 x86_64 ELF 解释器的脚本
- **THEN** 引擎按 Linux 规则构造解释器与脚本参数并通过 guest 通道运行，解释器与脚本路径正确

#### Scenario: 嵌入式 `/proc/self/exe`

- **WHEN** 嵌入式共享库宿主进程中的 guest 尝试 `execve("/proc/self/exe", ...)`
- **THEN** 若引擎没有 guest 主可执行文件则返回明确失败而不会把宿主 Electron 路径当 guest ELF 交给 `weft-exec`；若运行在 `weft-exec` guest 进程内则解析为当前 guest ELF

#### Scenario: 前导短横线与 argv0

- **WHEN** guest 执行路径以 `-` 开头或 argv[0] 与目标路径不同
- **THEN** helper 不把目标路径当启动选项解析，guest 观察到原始 argv[0] 与目标路径分离

### Requirement: execve 与 posix_spawn 失败语义

对可在替换进程前检测的失败（目标不存在、无执行权限、坏 ELF、错误架构、shebang/解释器缺失、递归循环、缺失直接依赖、参数/环境超限等），`execve` 系列 MUST 在当前调用进程返回 `-1` 并设置对应 Linux `errno`，不得先替换为 helper 再以子进程退出码掩盖错误；`posix_spawn`/`posix_spawnp` MUST 通过同步握手把 helper 加载失败作为返回值上报并回收失败子进程，不留下存活进程。

#### Scenario: 不可执行目标返回 errno

- **WHEN** guest 对不存在、无执行权限、损坏 ELF 或非 x86_64 架构目标调用 `execve`
- **THEN** 调用返回 `-1` 并设置 `ENOENT`/`EACCES`/`ENOEXEC` 中对应错误，原 guest 进程继续执行后续代码

#### Scenario: posix_spawn 加载失败同步上报

- **WHEN** guest 调用 `posix_spawn` 启动一个依赖缺失的 x86_64 helper
- **THEN** 调用返回非零 `errno`（如 `ENOENT`），失败子进程被回收，不产生孤儿进程

#### Scenario: execvp/execvpe PATH 搜索

- **WHEN** guest 以相对命令名调用 `execvp`/`execvpe`，`PATH` 中前一项无权限而后续项可执行
- **THEN** 搜索跳过无权限项并执行后续项；全部失败时返回最后可观察的 `EACCES`/`ENOENT` 语义

#### Scenario: 超限参数或环境

- **WHEN** guest 传入超过支持上限的 argv/envp 总量
- **THEN** 执行失败返回 `E2BIG`，不截断参数、不启动 helper

### Requirement: weft-exec 私有配置与环境隔离

guest 执行通道 MUST 通过私有结构化通道（如带长度上限的配置 fd/管道）向 `weft-exec` 传递启动配置与 guest argv/envp，而 MUST NOT 依赖会进入 guest 可见环境的 `WEFT_EXEC_*`/`BOX64_ARG0` 等内部变量；`weft-exec` MUST 以最小环境启动，读取配置后为 guest 构造与调用者完全一致的 `environ`，且不得让宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD`/`PATH`/`BOX64_*` 影响 guest 的库解析或提前触发 `BOX64_VERSION` 退出路径。

#### Scenario: 自定义 envp 精确继承

- **WHEN** guest 以自定义 envp（例如仅 `FOO=bar`）执行 x86_64 helper
- **THEN** helper 内 `environ` 精确等于该 envp，不出现 `WEFT_EXEC_*`、`BOX64_ARG0` 或宿主注入变量

#### Scenario: 宿主环境污染不影响 helper

- **WHEN** 宿主进程环境包含恶意 `LD_LIBRARY_PATH`、`LD_PRELOAD`、`BOX64_VERSION` 与伪造库
- **THEN** helper 启动、引擎库加载与 guest 依赖解析不读取这些宿主值，guest 仍按配置运行

#### Scenario: 私有配置通道版本与长度校验

- **WHEN** helper 收到截断、未知版本或超限的私有配置
- **THEN** helper 以明确内部错误退出并输出诊断，不执行未校验的 guest 目标

### Requirement: weft-exec 路径解析与部署安全

嵌入式引擎 MUST 通过可信的自身引擎库位置解析同目录 `weft-exec` 的绝对路径并线程安全缓存，校验存在且可执行；解析失败 MUST 以明确错误失败，不得回退到裸 `"weft-exec"` 或依赖 `PATH`。`weft-exec` MUST 只从 `$ORIGIN` 解析 `libweft-engine.so`（不包含构建目录路径，且不被 `LD_LIBRARY_PATH` 劫持），并与引擎库成对部署。

#### Scenario: sibling helper 缺失或被移动

- **WHEN** 引擎库旁不存在可执行的 `weft-exec`，或引擎库被 symlink 到其它目录
- **THEN** guest exec 返回明确失败（如 `ENOENT`）并记录 Weft 诊断，不搜索 `PATH` 或工作目录中的同名程序

#### Scenario: LD_LIBRARY_PATH 无法劫持 helper 引擎

- **WHEN** 环境中设置 `LD_LIBRARY_PATH` 指向伪造 `libweft-engine.so` 后启动 `weft-exec`
- **THEN** `weft-exec` 加载 `$ORIGIN` 的真实 `libweft-engine.so`，运行结果不受伪造库影响

#### Scenario: 打包产物 RPATH 干净

- **WHEN** 检查打包后的 `weft-exec` 动态段
- **THEN** 其 `DT_NEEDED` 仅为 `libc` 与 `libweft-engine.so`，RPATH/RUNPATH 仅含 `$ORIGIN` 且不含构建机绝对目录

### Requirement: weft_engine_exec_main 生命周期与退出语义

`weft_engine_exec_main` MUST 作为新进程一次性入口原子地拒绝重复初始化，校验配置中的未支持字段并失败关闭；初始化失败时 MUST 回滚已修改的全局引擎环境/退出策略/信号状态并释放半初始化资源；成功路径 MUST 按配置安装信号协作模式，且默认 Linux 退出策略下 MUST NOT 通过 `atexit` 再次执行 `endBox64` 全局清理。helper 必须把 guest 正常退出码原样返回，并把目标/加载失败映射为可区分的非零退出码并输出可读诊断。

#### Scenario: 初始化为一次性且失败可回滚

- **WHEN** 同一进程并发或重复调用 `weft_engine_exec_main`，或使用非法/未支持配置字段调用
- **THEN** 第二次调用或非法配置返回明确错误，进程全局环境与退出策略保持未破坏，不发生全局状态泄漏

#### Scenario: guest 正常退出码

- **WHEN** guest helper 调用 `exit(42)` 或 `_exit(43)`
- **THEN** helper 进程分别以 42/43 退出，`exit` 执行 guest 清理且不重复运行 `endBox64`，`_exit` 跳过清理

#### Scenario: helper 加载失败退出码与诊断

- **WHEN** `weft-exec` 无法加载目标 ELF 或其依赖
- **THEN** 进程以约定的非零错误码退出并在 stderr 输出包含目标/缺失依赖的可读诊断

### Requirement: guest exec 辅助资源与权限边界

guest exec 实现 MUST 将引擎内部文件描述符标记为 `FD_CLOEXEC`，同时按 POSIX 规则保留/关闭 guest 自身的非 `CLOEXEC`/`CLOEXEC` fd；对 guest x86 ELF 的 setuid/setgid 位 MUST 显式拒绝或实现等价语义，不得静默以降权后的普通执行伪装成功。

#### Scenario: 引擎内部 fd 不泄漏给 guest helper

- **WHEN** 引擎打开日志/跟踪文件后 guest 执行 helper
- **THEN** helper 的 `/proc/self/fd` 不继承引擎内部文件描述符，而 guest 显式打开的非 `CLOEXEC` fd 按规则保留

#### Scenario: setuid 目标不被静默降权

- **WHEN** guest 尝试执行带 setuid/setgid 位的 x86_64 ELF
- **THEN** 调用返回明确错误（如 `EPERM`/`EACCES`）并说明不支持该权限语义，不静默以普通权限运行
