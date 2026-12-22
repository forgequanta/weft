# Design

## Context

当前 Weft 由根仓 `libweft.so`（16 个公开导出）与 box64 fork 构建的 `libweft-engine.so`（显式允许列表，现含 14 个 `weft_engine_*` 接口）组成；引擎在 LoongArch64 宿主进程内翻译 x86_64 共享库，并通过 callback/alternate 映射、host→guest stub、信号协作与 guest 线程运行时工作。最近修复了 `pthread_once` 提前完成导致的 dynarec 崩溃，并新增 `weft-exec` guest helper 启动器与 `la64_next.S` 寄存器溢出。

现状中存在以下与实现相关的关键点：

- `my_pthread_once()`/`my32_pthread_once()` 直接以自研 `0/2/1` 状态 + 裸 futex 实现，没有回调异常清理、fork 子进程恢复、errno 保存或状态机重试；
- `my_execv*`/`my_posix_spawn*` 在嵌入式模式把 `newargv[0]` 设为 sibling `weft-exec`，并通过 `WEFT_EXEC_*`/`BOX64_ARG0` 环境变量传配置；helper 子进程仍执行正常 box64 `initialize()` 的默认库路径/宿主 env 读取；
- `la64_next.S` 在写 `emu->eflags` 前未合并 LBT 标志，spill 序列非原子，其它 host C 调用入口仅部分保存 guest 状态；
- box64 `addAlternate()` 的进程全局 khash 没有锁且不更新重复 key；`weft_engine_invalidate_callback_bridge()` 立即释放 callback record，导致注销后重新注册同一 `host_entry` 时旧 alternate 映射指向已释放记录；
- guest `__errno_location` 直接映射宿主线程 errno，普通 `weft_engine_call`/callback 边界未保存恢复；
- `weft-exec` 由 CMake 以构建目录绝对库链接，带 `$ORIGIN:/home/.../build` RUNPATH，且打包校验未覆盖其 ELF/依赖/RPATH，文档/注释仍保留旧的 13 导出/11 payload/不支持 x86 exe CLI 描述。

本设计覆盖 `proposal.md` 列出的修复；明确不恢复 unload BUSY/pin 协议，也不引入不可信 guest 进程隔离模式。

## Goals / Non-Goals

**Goals:**

- 让 guest `pthread_once` 在并发、取消/线程退出、guest `longjmp`、fork 子进程、嵌套调用与 errno 场景下具备可恢复活性，并与 guest libc 状态编码兼容。
- 让嵌入式 guest exec 具备清晰的 Linux 兼容目标解析、可预检失败语义、`posix_spawn` 同步错误、私有配置通道、环境/搜索路径隔离、安全部署与正确 helper 生命周期。
- 让 LA64 dynarec 在链接/host-call 窗口交付信号时重建完整一致的 guest 上下文，包括 LBT 标志。
- 让 callback bridge 注销后重新注册不再经过已释放 record，并让 alternate 映射并发读写安全。
- 在宿主/guest 调用边界隔离 errno。
- 用真实回归测试、打包校验与文档同步闭环，保持 16 个公开导出不变。

**Non-Goals:**

- 不恢复活动调用 pin、在途等待或 `WEFT_ERR_BUSY` 卸载协商；最后一次 `weft_unload` 仍以调用方静默为前提。
- 不提供不可信 guest 的进程隔离/沙箱模式；共享地址空间仍不是安全边界。
- 不改写整个 ABI/libffi 架构、不实现 host→guest `va_list` 转换、不增加公开库强制分类配置。
- 不追求 `execve` 替换进程后所有加载期失败都能以原进程 `-1/errno` 返回；不可预检项按 helper 退出码 + 诊断上报，`posix_spawn` 通过握手同步上报。
- 不重构 box64 全部多线程/信号架构，仅修复本次列出的可观察正确性问题。

## Decisions

### 1. Guest `pthread_once`：glibc 兼容状态机 + 每线程回调帧栈 + 活动 once 记录

**选择：**

- `my_pthread_once(emu, once, cb)` 保存 errno，使用 guest glibc 兼容状态编码（`0=未初始化、1=进行中、2=完成`）+ futex 等待/唤醒实现状态机；把 `{emu, cb, once_addr}` 压入每线程回调帧（TLS 指针链，保存并恢复上一层指针以支持嵌套），按现有 `Push64/R_RBP/DynaCall` 方式调用 guest 回调；返回时弹出帧并恢复 errno。选择自研状态机而非宿主 `pthread_once`，是为了在 guest `longjmp` 不展开宿主栈时能准确取消/重试 in-progress 控制块，同时保持状态编码与等待/唤醒语义兼容。
- 64/32 位共用该实现；`my32_pthread_once` 同样把 guest 32 位控制块视为 4 字节宿主 `pthread_once_t`（需校验 guest 指针非空/合理对齐，未对齐/非法地址返回错误或走明确回退，避免 futex/原子硬故障）。`my_call_once` 继续委托。
- 回调执行前把控制块登记到每进程活动表（小链表/数组 + 互斥锁，仅回调慢路径加锁；记录 `once_addr`、宿主线程 tid）；回调正常返回/cleanup 时移除。fork child 复用现有 `weft_engine_atfork_child` 或 box64 atfork 时机，遍历活动表，把属于已消失线程的 once 原子恢复为 0（状态编码沿用宿主/guest glibc 的 `0/1/2`，`0` 表示未初始化）并重置表锁，避免子进程永久等待。
- 异常路径：
  - `pthread_exit`/`pthread_cancel` 经宿主线程展开触发 glibc `pthread_once` 自带 cleanup，把 once 恢复未初始化并唤醒等待者；Weft 包装层用宿主 `pthread_cleanup_push` 弹出回调帧/移除活动表项并恢复 errno，防止帧指针悬垂。
  - guest `longjmp` 不会展开宿主 C 栈（`my_longjmp` 仅改 guest 寄存器并继续 emu 循环），因此 `my_longjmp` 在改变 guest 上下文前调用内部 helper，把当前线程活动表里的 in-progress once 恢复为 0（并按平台可用的 futex wake 唤醒潜在等待者），再清空本线程回调帧链；保守地丢弃被 longjmp 跳过的回调。
- 状态编码直接采用宿主/guest glibc 的 `0=未初始化、1=进行中、2=完成`，不再维护反向编码。

**理由与备选：**

- 备选 A：宿主 `pthread_once` + TLS 回调帧。代码量更少并复用 glibc 等待/取消清理，但 guest `longjmp` 不展开宿主栈，宿主 glibc 在后续返回时仍可能把控制块写成完成态，无法可靠重试被跳过的回调；最终选择自研 glibc 兼容状态机。
- 备选 B：mutex/cond 元数据表。可移植但引入动态表项生命周期/地址 ABA/性能锁开销，作为非 Linux 回退思路而非首选。
- 注意历史 `cfb887941` 的 EA/Wine 10ms workaround：本设计不恢复“超时强制完成”（会破坏副作用可见性），改为通过异常清理/owner 记录解决永久卡住；实施后用并发/取消/longjmp/fork 测试回归验证，若仍有未知死锁需定位根因而非静默强制完成。
- 仍需平台条件：Linux 下若需要 longjmp/fork 恢复时主动 `FUTEX_WAKE_PRIVATE`，用 `#if defined(__linux__)` 封装；非 Linux 回退为仅 reset 状态（无 futex 等待者时足够）。

### 2. Embedded guest exec：结构化私有配置通道 + 统一目标解析 + helper 绝对路径/RPATH

#### 2.1 `weft-exec` 启动协议与配置通道

**选择：**

- 父进程为每次 guest x86_64 exec/spawn 创建私有配置管道（`pipe2(O_CLOEXEC)` 或同等机制），把子端 fd 用 `fcntl(F_DUPFD_CLOEXEC, 100+)` 复制到不会与 guest 低 fd 冲突的编号并清除 `FD_CLOEXEC`；通过内部参数把 fd 编号与协议版本传给 helper（例如 `weft-exec --weft-exec-config-fd=N`，不进入 guest argv）。helper 先解析自身内部参数，再读取配置并关闭 fd。
- 配置内容为带 magic/version + 长度上限的二进制结构：引擎配置值（`dynarec`、`trace`、`exit_policy=LINUX`、`guest_stack_size` 等可结构化字段）、`library_paths`、目标路径、guest `argv[]`、guest `envp[]`（逐项长度前缀字符串，总长度超出上限在父侧返回 `E2BIG`）。`argv[0]` 作为 guest argv[0] 单独保存，不再使用 `BOX64_ARG0` 环境变量。
- helper 以最小环境（空环境或仅必要宿主变量，不含 guest envp）启动，读取配置后在自身进程中构造 `environ`/guest argv/envp，再调用内部 `weft_engine_exec_main`（扩展内部参数承载 guest argv0/envp/配置）；guest `environ` 精确等于传入 envp，不含任何 `WEFT_EXEC_*`/`BOX64_ARG0`/宿主注入变量。
- `weft_engine_exec_main` 不再走普通 box64 `LoadEnvVariables()`/`addLibPaths()`/`LoadLDPath()` 的宿主环境路径：复用 Weft 的 `setup_library_paths` 等显式配置逻辑（显式 `library_paths` 为唯一非 ELF 搜索源；未配置时使用共享默认表），不读宿主 `PATH`/`LD_LIBRARY_PATH`/`LD_PRELOAD`/`BOX64_*`/`BOX64_VERSION`。父引擎若设置了自定义 `library_policy` hook（不可序列化），在启动 helper 前 fail-closed 返回 `ENOTSUP`；默认策略或等价可传递配置正常继续。
- 若实现初期需保留环境传递，只能作为内部过渡且必须在构造 guest environ 前彻底过滤/清除；目标设计以私有 fd 通道为准，避免 guest envp 中的 `LD_PRELOAD`/`LD_LIBRARY_PATH` 被宿主 loader 在加载 helper 时消费。

#### 2.2 目标解析、路径搜索与失败语义

- 抽出统一 helper（如 `weft_exec_resolve_target`）供 `my_execv/execve/execvp/execvpe/execl*/posix_spawn*` 共用：
  1. `stat/access` 检查存在/类型/`X_OK`，映射 Linux `ENOENT`/`ENOTDIR`/`EACCES`（目录按 Linux 语义返回 `EACCES`）；检测 setuid/setgid 位并按规格显式拒绝（`EPERM`）。
  2. 读文件头：ELF 检查 magic/class/machine；x86_64 走 guest 通道；宿主 LoongArch ELF 直接宿主 exec；未知/32 位且无对应后端返回 `ENOEXEC`。
  3. 非 ELF 解析 `#!` 解释器行（处理可选参数与行长度上限），递归解析解释器（深度上限如 4–5，环路 `ELOOP`，缺失 `ENOENT`）；解释器为宿主原生程序则按 Linux 规则直接宿主 `execve` 执行记录的解释器+可选参数+脚本参数；解释器为 x86_64 ELF 则把目标替换为解释器并通过 guest 通道传递脚本参数，保留原始 argv[0] 语义。
  4. `/proc/self/exe`：嵌入式共享库宿主（引擎未持有 guest 主镜像路径）返回 `ENOEXEC`/明确错误，不把宿主 Electron 交给 helper；`weft-exec` 子进程持有 guest ELF 路径时解析为该路径并可递归 exec。
  5. `execvp/execvpe` PATH 搜索按 guest `envp` 中的 `PATH`（缺省用默认）逐项尝试，跳过 `EACCES`/非普通文件并保留最后错误；helper 路径始终为绝对路径，不参与 PATH 搜索。
  6. 预检直接 `DT_NEEDED` 存在性（复用 ELF program-header 解析与 Weft 搜索路径规则，不执行构造函数），缺失依赖在替换前返回 `ENOENT`。
- 失败语义：
  - 上述可预检错误在 `exec*` 调用进程内返回 `-1` 并设对应 errno，进程继续执行。
  - 对 `posix_spawn*`，在配置通道之外再建立状态管道：helper 完成引擎初始化/目标加载后写一字节成功状态（失败写 errno/错误码），父进程等待握手后才返回；失败时父进程 `waitpid` 回收子进程并返回错误（不产生存活子进程）。保留原有 `posix_spawn` attrp/文件动作语义（若 guest 文件动作关闭了内部高编号 fd，返回 `EIO` 诊断）。
  - 对 `execve` 替换后仅能事后发现的加载/重定位/构造失败，helper 映射退出码 125（内部/协议错误）、126（目标不可加载/格式/依赖/重定位失败）、127（目标或解释器不存在），向 stderr 写可读诊断（含目标路径/缺失符号/依赖），不把负 `weft_status` 直接截断成退出码。
- argv0 与选项：helper 自己解析内部参数后，将配置中的目标路径/guest argv 直接交给嵌入式启动路径，不经过 box64 命令行选项解析；确保目标路径以 `-` 开头也按路径处理，保留原始 argv[0]。

#### 2.3 helper 路径解析、链接与部署

- `weft_exec_helper_path()` 用内部 static 函数地址 `dladdr()` 获取引擎库路径，`realpath` 后取同目录 `weft-exec`，用 `access(X_OK)`/`stat` 校验；以 `pthread_once`/引擎初始化期受锁缓存绝对路径。解析失败返回明确 Weft 错误（exec 返回 `ENOENT`），删除裸 `"weft-exec"` 回退与 PATH 搜索。
- `CMakeLists.txt`：链接 `${WEFT_ENGINE_LIBRARY}`（避免直接把构建目录塞入 RPATH），设置 `SKIP_BUILD_RPATH`/仅 `$ORIGIN`，并用 `-Wl,--disable-new-dtags,-rpath,'$ORIGIN'` 生成 `DT_RPATH`（优先于 `LD_LIBRARY_PATH`），或改为 `dlopen("$ORIGIN/libweft-engine.so")` 绝对加载；确保构建产物与打包后的 `weft-exec` 动态段均无构建路径。
- `weft_engine_exec_main` 生命周期：
  - 用原子状态/互斥保护一次性入口，拒绝并发/重复初始化；校验配置字段（未支持的 hook 字段在 helper 模式下显式拒绝）；
  - 保存并恢复 `box64env`/exit policy/`box64_guest_name`/`box64_weft_embedded_exec`/`my_context` 等全局，初始化失败释放 `guest_alloc`/signal helper/emu/context；
  - 初始化前配置信号协作模式（用与独立 helper 匹配的配置，不脏宿主 handler）；默认 `WEFT_EXIT_LINUX` 下不为 helper 注册会重复清理的 `atexit(endBox64)`；
  - helper 的 guest `exit` 保留退出码，`_exit` 跳过清理；guest envp/argv 通过配置注入，不依赖环境变量。
- fd/权限：引擎日志/跟踪等内部 fd 统一 `O_CLOEXEC`；父进程创建的 config/status fd 在 helper 读取后立即关闭，不泄漏给 guest；guest 自身 fd 沿用直接宿主 exec 的 `FD_CLOEXEC` 语义。setuid/setgid 目标显式拒绝（`EPERM`）。

### 3. LA64 信号帧：共享 spill 宏 + LBT 合并 + spill 窗口恢复 + 偏移断言

**选择：**

- 在 LA64 汇编头抽出共享宏（如 `SPILL_GUEST_TO_EMU`/`LOAD_GUEST_FROM_STACK`），供 `la64_epilog.S` 与 `la64_next.S` 共用；写 `emu->eflags` 前按 `la64_epilog.S` 逻辑在 LBT 开启时 `x86mfflag` 合并 CF/PF/AF/ZF/SF/OF，使用 scratch 寄存器（如 `$r19/$r20`），不破坏 guest 寄存器映射。
- `la64_next`/`la64_next_invalid` 中先保存 `RSP`/`RIP`/`Flags` 再保存其余 GPR；在 spill 指令序列起止放置导出标签（如 `la64_next_spill_start/end`）。在 `signals.c` 的构帧路径：若信号 PC 位于 spill 指令窗口内（此前 guest 寄存器仍在宿主寄存器中），按 `la64_mapping.h` 从宿主 `ucontext` 恢复 guest GPR/RSP/RIP/合并后的 EFLAGS，而不是读取半更新的 `emu`；PC 位于 spill 完成后的 C 代码时直接读取完整 `emu`。
- `bl LinkNext` 返回后，从栈槽 `$sp+80` 读回可能被 LinkNext 改写的 RIP 并同步到 `emu->ip`（或让 LinkNext 修改返回槽时同步），保证后续窗口信号帧 RIP 一致。
- 将 `call_c`/`call_n` 等 dynarec 主动调用宿主 C 的入口也改为使用同一完整 spill 宏/窗口识别，使无 dynablock 的信号帧都包含完整 guest 状态；性能敏感路径先保证正确性，之后用真实库基准测量额外 store 开销，必要时再优化保存策略。
- C 侧增加 `static_assert`/编译期检查 `offsetof(x64emu_t, regs)==0`、`eflags` 与 `ip` 偏移和汇编常量一致（共享常量或生成头）。

**备选：** 在 `la64_next` 入口屏蔽信号（`sigprocmask`）覆盖 spill 序列——需要系统调用/宿主状态操作，且信号屏蔽语义可能影响 guest/宿主，不采用；懒恢复仅能处理 `move $a0` 之前的窗口，无法解决 C 调用内部/恢复窗口，因此选择明确窗口识别 + 共享完整 spill。

### 4. Callback bridge / alternate：稳定记录生命周期 + 不可变快照映射

**选择：**

- 保留 callback record/bridge 到 engine cleanup：`invalidate_callback_bridge` 不再释放 record，而是把记录从活动可见表移除并标记 inactive（保存 signature/host_entry/bridge 关联）；wrapper 对 inactive 记录安全返回/零返回（旧桥直接调用仍属调用方 UB，但不得解引用已释放内存）。
- 同一 `host_entry + signature` 重新注册时查找 engine 内的 retired/stable 记录并复用同一 bridge/record，重新激活并更新 token/host_entry/dispatcher 关系；不同 signature 明确返回冲突。engine cleanup 统一释放所有稳定记录并清 alternate 映射。
- `alternate.c`：把 `my_alternates` 改为写入串行化 + 读取无锁发布的不可变快照（COW）：write mutex 下复制 khash/结构，新增/更新条目，原子交换指针；旧快照在 `cleanAlternate()`（引擎清理静默前提）统一回收，或采用 rwlock 读锁作为更简单实现。热路径 `getAlternate`/`hasAlternate`/`getAlternateJump`/`getAlternateData` 读取原子快照指针，避免与 rehash 竞态。若采用 rwlock，需测量对热路径影响后决定；COW 优先。
- 为 Weft 提供受控的 alternate 更新入口或保证稳定 bridge 复用使 `addAlternate` 忽略重复 key 不再造成悬垂。

### 5. 宿主/guest errno 边界隔离

**选择：**

- 在 host→guest 入口（`weft_engine_call`/stub closure/loader call）保存宿主 errno，并在返回/错误路径恢复；guest 执行期间宿主 TLS errno 作为 guest errno 使用。
- 在 guest→host callback 分发入口保存 guest errno，并恢复该线程当前宿主调用帧保存的宿主 errno 供宿主函数使用；回调返回后恢复 guest errno，持久化宿主函数对宿主侧 errno 的更新到宿主调用帧，最外层返回时恢复宿主原始 errno。
- 用每线程边界帧栈保存 host/guest errno 快照，支持嵌套 host→guest→host；内部同步/wrapper（`my_pthread_once`、futex 唤醒 helper 等）自行保存恢复 errno。仅 guest 显式 libc/syscall 调用失败按 Linux 语义修改 guest errno。

### 6. 测试、打包与文档闭环

- 新增测试分层：
  - guest `pthread_once` C/guest fixture：多线程竞争慢回调、`pthread_exit`/取消、guest `longjmp`、fork child 恢复、嵌套 once、errno 哨兵、控制块完成值；对每个用例设超时防挂死。
  - guest exec 测试（真实引擎/端到端）：可预检失败 `errno`、`posix_spawn` 同步错误并回收、自定义 envp 精确继承、宿主 `LD_LIBRARY_PATH`/`BOX64_VERSION` 污染隔离、显式 `library_paths` 隔离、shebang（宿主/x86 解释器）、原生 ELF、`/proc/self/exe`、前导 `-`/argv0、setuid 拒绝、`weft-exec` sibling 缺失、`LD_LIBRARY_PATH` 劫持、RPATH 检查。
  - callback/alternate：注销后同签名重新注册经 raw host_entry 调用命中新回调、不同签名冲突、并发 guest 执行 + hostfunc 注册压力（TSan/ASan 与普通压力）。
  - LA64 信号：LBT 开启下 flags 正确性、spill 窗口信号一致性（可通过测试 hook/断点或受控信号注入覆盖）、LinkNext 改 RIP、`call_c/call_n` host-call 窗口、编译期偏移断言负向构建验证。
  - errno 边界：host→guest→host 嵌套哨兵测试。
- `packaging/verify_package.sh` 增加 `weft-exec` ELF executable/NEEDED 白名单（libc、libweft-engine.so）/RPATH 仅 `$ORIGIN`/字节一致检查；拒绝构建路径、禁止依赖与缺失文件；`packaging/build_package.sh`/`Weft-NOTICE.txt` 同步。
- 文档统一为 14 个 `weft_engine_*` 接口、12 个 payload 文件、`weft-exec` 部署/限制、guest exec 语义、本次运行时修补；更新 `docs/real-browserengine.md`、`tests/real/runner_browser_engine.c` 等旧“宿主 re-exec 返回 126/不支持 exe CLI”描述，以及 `docs/perf.md` 过时结论；在 `docs/review-findings.md` 或设计文档记录本次问题项处置。

## Risks / Trade-offs

- **[自研 `pthread_once` 复现历史 EA/Wine 死锁]** → 不恢复 10ms 强制完成；用每线程回调帧栈解决嵌套覆盖，用 cleanup/fork/longjmp 活动表解决活性，并增加并发/异常回归；若真实应用出现未知死锁，保留诊断定位根因。
- **[guest longjmp 不展开宿主栈]** → 在 `my_longjmp` 主动中止当前线程活动 once（重置控制块/唤醒）并清理帧栈；回调返回后若标记 aborted 则不覆盖控制块，保守行为可能让被跳过的 once 之后重新执行，符合异常恢复语义。
- **[posix_spawn 文件动作关闭内部配置/状态 fd]** → 使用高编号 fd 并用 `F_DUPFD_CLOEXEC` 避免与 guest 低 fd 冲突；若被 guest 动作显式关闭，返回 `EIO` 并写诊断；后续可按需实现动作重放规避。
- **[`execve` 后加载期失败无法返回原进程 errno]** → 预检所有常见/直接依赖错误；`posix_spawn` 用握手同步上报；文档明确剩余限制，helper 使用约定退出码和诊断。
- **[COW alternate 旧快照内存增长]** → 写入只发生在 hostfunc 注册/注销慢路径，旧快照在 `cleanAlternate`/引擎清理统一释放；若长生命周期内注册极多，可后续加 epoch 回收。
- **[完整 spill 增加 dynarec 热路径开销]** → 先确保信号正确性，基准测量 `la64_next`/host-call 路径；若开销显著，优化为窗口标签 + 仅关键路径或减少重复 spill，但不移除 LBT/一致保证。
- **[保持记录到 engine cleanup 增加少量内存]** → 仅按不同 host_entry/signature 数量增长，引擎清理统一回收；换来重新注册安全并避免 UAF，符合透明生命周期契约。
- **[errno 边界帧栈增加嵌套开销]** → 每线程小固定栈/指针链，仅进入/退出边界操作，无堆分配；嵌套深度已有上限保护。

## Migration Plan

1. 先落地独立且可测试的 `pthread_once` 与 `la64_next.S` LBT/spill 修复，补充超时回归与构建期偏移断言；构建并运行现有测试与 sanitizer/stress 目标。
2. 修复 callback bridge 稳定记录与 alternate 并发安全，补注销后重注册和并发压力测试。
3. 实现 errno 边界帧栈与 stub/callback/engine call 接线，补嵌套 errno 测试。
4. 重构 guest exec：先加私有配置通道与 helper 生命周期/隔离，再统一目标解析/失败语义/posix_spawn 握手，最后修 CMake RPATH 与打包校验；同步跑打包 verify 与 smoke/端到端真实库回归。
5. 更新全部文档/测试注释与 `docs/review-findings.md`，运行 `openspec validate --all --strict`、ctest/初始 suite/压力与打包验证。
6. 回滚策略：各提交按主题拆分（pthread_once、la64 signal、alternate、errno、guest exec、docs/packaging），可按主题回退；若 `weft-exec` 协议变更导致问题，保留旧 helper 不可行时整体回退该主题提交，不影响其它修复。
