# Design

## Context

参见 `proposal.md` 的 Why 与 `docs/review-findings.md` 的 74 项发现。当前实现的主要结构性问题：

- 公开层呈现多 `weft_ctx` 引用计数，但底层是全局单例 box64 引擎；配置 first-wins、callback resolver 跨 ctx 搜索、live-slot/tombstone 与 retired 链造成复杂生命周期和漏洞。
- 同一 ABI/帧逻辑存在四份实现（`src/abi/x64_pack.c`、`src/stub/va_pack.c`、`src/bridge/callback.c`、`src/bridge/vaargs.c`），已产生整数归一化、va_list、栈边界分歧；宿主调用使用 64KiB 伪造堆栈和固定 4096 栈复制。
- callback registry、引擎 `op_lock`、loader 锁、错误存储锁之间存在 ABBA/重入死锁与解锁后裸 entry 指针 UAF。
- `policy.c`/`dl_lifecycle.c` 及部分 runtime 策略未被生产路径调用；真实加载使用 box64 的 `prefer_emulated` 启发式和隐式主机搜索目录。
- 信号/内存嵌入适配在 `madvise`、`brk`、`host_dispatch_signal` 与异步 handler 恢复上存在绕过；box64 补丁面大，升级/回归成本高。
- 测试与构建在缺少引擎/`zig` 时可静默通过，部分断言会放过真实缺陷。

约束：目标平台 LoongArch64/Loongnix 25/glibc 2.43；box64 以 MIT 子模块固定在 fork，不依赖 `libbox64.so`/NBL 二进制；NBL 风格公开签名兼容现有 `nbl-bridge`/`gen_shim.py` 迁移目标；共享地址空间不是安全沙箱。

## Goals / Non-Goals

**Goals:**

- 把所有 74 项发现归入可落地的单一 hardening change，并在实现/验证后给出逐项处置结论。
- 建立只有一条真实路径的上下文生命周期、callback/注册表、ABI 帧、loader 策略、信号/内存和测试验收模型。
- 所有 P0 级崩溃/堆破坏/UAF/死锁/静默 ABI 错误都有可复现失败测试与修复后回归。
- 保持公开 NBL 风格签名与核心 NBL 迁移兼容能力；保留 box64 in-process 翻译主线。

**Non-Goals:**

- 不支持恶意 guest 的强安全隔离/沙箱；仍共享地址空间，必要时使用进程级隔离。
- 不实现真正多租户 per-context 引擎（多个独立 box64 全局状态实例）；不承诺多 `weft_ctx` 独立配置/命名空间。
- 不引入新的外部翻译器/ABI 库替代 box64 或 libffi；不重写整个 box64。
- 不实现 host→guest 静态变参/`va_list` 布局转换、`_Complex`、x86_64 可执行入口或 NBL 私有二进制接口。
- 不把 box64 wrapper 签名作为公开 ABI，也不承诺跨旧预发布版本的二进制兼容。

## Decisions

### D1. 上下文模型收敛为进程级单例引用计数

- **决策**：`weft_load` 返回进程唯一活动 `weft_ctx *`；重复成功 load 增加引用并返回同一指针，仅允许配置完全一致，否则返回 `NULL` 并设置全局错误。最后一个引用 unload 时销毁引擎；`weft_ctx` 采用小型持久 handle（含原子 live/refcount/generation 与轻量错误槽）或等价的不朽槽，重型资源全部随引擎回收。删除 `g_live_slots[4096]`、`g_retired_ctxs`、每 ctx `g_ctx_list` 与跨 ctx resolver/dispatcher 搜索。
- **为什么**：box64 的 `my_context`、`box64env`、信号、allocator、resolver/dispatcher 都是进程全局，真正多实例成本极高且当前实现只是表面隔离。单例语义与底层能力一致，可同时消除 `ARC-01`、`ARC-12`、`LIF-08`、`LIF-11`、`LIF-21` 及大量 teardown 切换问题。
- **备选**：保留多 ctx 并实现独立引擎实例——需要重写 box64 全局状态/信号/allocator 作用域，收益不足；保留多句柄共享引擎但全局命名空间——语义仍易误导，不如单例清晰。
- **代价**：公开 API 行为与文档改变，标记 **BREAKING**；`weft_config` 重复 load 必须深比较所有字段。

### D2. 配置/引擎 ABI 版本握手与线程局部错误存储

- **决策**：`weft_config` 与 `weft_engine_config` 增加 `struct_size` 与 `abi_version`（或等价能力位）；引擎导出 `weft_engine_abi_version()`；`libweft` 统一由 `src/api/engine_bridge.c` 加载、校验、缓存函数表，失败不永久缓存（可按显式重试）。错误存储直接用 `uintptr_t ctx`/全局默认 key 的 TLS 固定槽，不再为错误创建全局 dl_api 节点；非法/已卸载句柄只写临时 TLS 槽。
- **为什么**：修复 `ARC-02`、`ARC-03`、`LIF-09`，避免多次独立 dlopen 导致的版本/失败状态不一致和节点泄漏；TLS 错误路径接近无锁，为信号路径提供基础。
- **备选**：维持逐符号弱符号解析并在各模块单独 dlopen——代码重复、无法版本校验；全局 registry 节点——泄漏与普通锁。

### D3. 统一生命周期引用、锁序与卸载协议

- **决策**：
  - 引擎维护原子活动调用计数（guest call、callback dispatch、signal inflight）与 closing 状态；最终 `weft_unload` 在仍有活动引用时返回 `WEFT_ERR_BUSY`（不阻塞等待，避免与回调重入死锁），设置 closing 阻止新调用；归零后按“阻止新调用 → 安全失效旧桩 → 清理 guest/回调 → 释放引擎”顺序在状态锁外执行。
  - 定义锁层次并在 debug 构建加断言：`g_state_lock`（仅生命周期状态转移）→ engine load/registry 状态锁 → 模块短临界区；禁止持任何模块锁调用引擎 hook、guest 代码、用户回调或可能重入 Weft API 的代码。需要时锁内取对象引用/状态，解锁执行，再按 generation 复核。
  - `weft_unload` 锁内只摘除状态/转移所有权，guest fini/engine cleanup 在锁外；`weft_load` 引擎初始化不在长持状态锁内阻塞其它无关操作。
  - per-thread `x64emu_t` 增加/校验 `engine_generation`（或 `emu->context == my_context`）；`ensure_emu` 不匹配即销毁重建；引擎记录线程 emu 或要求卸载时 quiesce 且强制 detach；`fini_pthread_helper` 复位/删除 key。`weft_engine_call` 重入保存恢复段寄存器、TLS 基址、critical section 与延迟信号队列。
- **为什么**：修复 `LIF-03`、`LIF-04`、`LIF-06`、`ABI-11` 及部分 `LIF-12`；把文档中的“调用方必须静默”变成可检测 BUSY。
- **备选**：卸载阻塞等待活动调用归零——回调中重入卸载会死锁；全局 rwlock——信号路径不可用且容易与 guest 阻塞调用互相等待，不采用。

### D4. Callback registry/bridge 使用引用计数/epoch 延迟回收

- **决策**：
  - `callback_ctx_state` 与 `weft_reg_entry` 增加原子引用/epoch；`find_by_name/token`、`foreach`、callback dispatch 在解锁后持有引用直到操作完成；`prune/destroy` 仅标记不可见，等最后一个引用释放后回收。state 销毁先阻断新分发并等待/延迟在途分发再释放 registry。
  - 消除 `g_cb_lock ↔ e->op_lock` 反转：持 `g_cb_lock` 时不调用引擎 hook；先锁内创建/取对象引用，释放后调用引擎，失败时按创建归属回滚；resolver 快路径用稳定快照/RCU 数据，不在引擎 `op_lock` 内获取 `g_cb_lock`。
  - `unregister` 只失效匹配条目；`dlclose` 仅失效所属库/该 handle 最后引用对应的 stub；`weft_api_signature` 记录 stub 所属 handle/entry。
  - bridge 记录与 box64 alternate 的生命周期分离：失效后保留安全 tombstone，但记录本身在确保无在途调用/无可达 wrapper 后回收；卸载前遍历并隔离仍可达记录。
  - `weft_hostfunc_register*` 在 registry 单锁内原子完成“查找/创建/冲突检查”，返回 `created` 标志，失败回滚只注销本次创建项。
- **为什么**：修复 `LIF-01`、`LIF-02`、`LIF-07`、`LIF-10`、`LIF-13`、`LIF-14`、`ABI-09`、`ABI-13`、`LIF-17`；比永久 quarantine 整条记录更可控。
- **备选**：全量永久保留 state/stub 防 UAF——泄漏无界；全局大锁串行所有回调——性能与死锁风险。

### D5. 公开 NBL 风格签名 + 单一结构化帧/ABI 路径

- **决策**：
  - 保留 NBL 风格语法作为公开输入；解析一次得到 `weft_sig_parsed`/结构化 IR，所有布局/分类/编组/缓存/libffi CIF 都基于 IR。删除“NBL 字符串直接查 box64 wrapper 表”的 fallback；hostfunc bridge 强制通用 dispatcher，若无 dispatcher 且无显式安全白名单映射则返回 `WEFT_ERR_UNSUPPORTED`。
  - 新建统一 guest frame reader/writer（`src/abi/frame.c` 或等价模块）：统一寄存器游标、栈溢出、sret、返回值、`mem_ops`、地址/长度溢出与 guest 栈 lo/hi 边界；`x64_pack.c`、`va_pack.c`、`bridge/callback.c`、`bridge/vaargs.c` 改为共享该实现，删除重复逻辑。
  - 不支持的公开能力明确失败：host→guest `A` 在 stub 创建时拒绝；host→guest 静态 `V` 拒绝；运行时回调返回尾部 `V` 拒绝；`NULL_TERMINATED` 仅支持 `'p'`，注册阶段即校验，与运行时共享校验函数。
  - 统一子字宽整数归一化（统一 64 位符号/零扩展规则）、va_list 读取通过 `mem_ops` + 边界，A-tail 不再裸解引用 guest 指针；统一 NaN 约定。
  - 修复 union 零宽位域布局顺序、CIF/签名缓存（entry 生命周期内复用，线程安全）、宿主 `va_list` 构造增加平台断言/哨兵与安全失败。
- **为什么**：修复 `ABI-01`～`ABI-10`、`ABI-12`、`ABI-13` 及 `ARC-09`、`ARC-10`、`ARC-11`、`LIF-19`、`LIF-20`；让“同一 ABI 规则只有一处实现”。
- **备选**：改用 box64 签名——缺少结构体/位域/数组通用表达能力、绑死 box64 内部生成表且破坏 NBL 迁移；保留四份 reader/writer 逐点修——持续产生分歧。

### D6. 引擎拥有调用栈与 x87 返回，删除堆上机器码 thunk

- **决策**：
  - 引擎暴露“在 per-thread guest 栈上构造调用帧并传入 stack-arg 缓冲/长度”的调用接口；stub 只准备寄存器与精确栈参数缓冲区（栈上小缓冲或线程缓存），不再分配/清零 64KiB 伪栈。引擎负责切换栈、复制实际长度参数、维护 guard 页与 `guest_stack_size`。
  - 删除 `weft_relocate_external_stack` 的固定 4096 `process_vm_readv` 与失败回退；若仍需跨栈复制，必须由调用方提供精确长度并校验范围，禁止在无 guard 宿主堆栈上执行 guest。
  - `weft_engine_call` 返回后直接读取 x87 状态导出 `x87_ret`；删除 `build_x87_thunk`、栈返回地址改写和 r14/r15 约定；`loader_sig_engine_call` 真正填充并返回 x87 结果。失败/注销回调统一经带 flags 的零值返回路径清 x87/通用/SSE 返回寄存器。
  - 修复 `HAVE_LD80BITS` 下 `C87_PC` 24/53-bit 舍入；x87→binary128 与 binary128→x87 的 NaN quiet/signaling 约定明确并测试；非 LA 平台不再裸 `memcpy` x87 10 字节。
- **为什么**：修复 `ABI-04`～`ABI-06`、`ARC-08`、`ABI-12`、`LIF-19`、`LDR-07`、`LDR-08`，同时大幅降低每次调用开销和 seccomp 兼容风险。
- **备选**：继续用宿主堆伪栈 + 引擎复制——无法可靠支持大栈参数/guard/seccomp；保留 thunk——依赖可执行堆和脆弱寄存器约定。

### D7. Loader 策略成为唯一真实路径

- **决策**：
  - `weft_dlopen` 入口使用显式策略决定 wrapped/emulated 并通过引擎 hook/配置传入 box64；不再全局设 `prefer_emulated=1`，不再让带 `/` 的 explicit path 触发 `precise` 绕过 wrapped。默认策略：基础系统运行时/必需的 libc/libm/pthread 等 wrapped，应用自带 x86 库 emulated；实际类别与文档一致，`libstdc++/libgcc_s` 等基础运行时的类别按实测纳入策略。
  - `library_paths` 显式配置时作为唯一非 RPATH/RUNPATH 搜索源；主机默认目录只在未显式配置时使用；不读取 `LD_LIBRARY_PATH`/`BOX64_*` 环境。新增真实 E2E 污染测试。
  - **删除**死代码 `dl_lifecycle.c` 以及 `policy.c` 中没有公开入口、未参与真实加载决策的 forced/optional 分支；本 change 不新增公开 `forced_wrapped`/`forced_emulated` 配置。仅保留实际被真实 `weft_dlopen`/引擎加载使用的单一策略决策函数，并由 box64 `NewLibrary` hook/显式参数消费；同步删除文档中未实现的策略承诺，不允许保留“单测覆盖但生产未调用”的模块。
  - IFUNC eager fixup 复用实际 loader 搜索路径/已加载 link_map；按 `(base,name)`/`(base,resolver)` 建键；动态容量、超限报错；跨页写入按覆盖页更新保护并同步 box64 `memprot`；不持 loader 锁调用 guest resolver。
  - ELF 元数据解析支持无节头（program header/动态段）或对 sstrip 明确安全降级；版本 token 严格 `.digits` 匹配；`dlclose` 引用/NODELETE/NOLOAD/JIT 清理与 stub 归属精确。
  - resolver 硬错误与 not-found 分流，硬错误立即失败且保留诊断；仅明确 FUNC/确认 bridge 使用 `getAlternate`，UNKNOWN+hostdata 不改写。
- **为什么**：修复 `ARC-04`～`ARC-06`、`LDR-03`～`LDR-06`、`LIF-07`、`LIF-13` 及 `TST-07` 中策略/隔离覆盖缺口。
- **备选**：保留 `prefer_emulated` 加速真实库——破坏通用运行时语义且掩盖策略；同时保留 policy.c 并宣称支持——虚假契约。

### D8. 信号所有权与转发统一

- **决策**：
  - 初始化保存所有可能被引擎/guest 覆盖的宿主信号原处理器（至少同步异常四个；guest 首次覆盖异步信号前保存其余信号）；卸载仅恢复当前仍由 Weft 安装/修改的 handler，绝不把未涉及的宿主信号改成 `SIG_DFL`。
  - `host_dispatch_signal=1` 不安装自身 handler，但 `EmitSignal`/链式回退路径必须读取/调用宿主当前 handler 并传递合法 `siginfo_t` 与 `ucontext_t`；不得走“无 saved 就 SIG_DFL + raise”。`SA_SIGINFO` 处理器不接收 NULL ucontext。
  - `weft_handle_signal` 快路径无锁、无分配、不 `dlopen`；`weft_load` 预解析并缓存成功/失败；错误/诊断写纯 TLS 槽或返回状态，不获取普通全局锁。并发卸载通过 D3 活动引用/状态保护。
  - 更新 `docs/architecture.md`/`docs/api.md` 明确 async-signal-safe 边界与需要宿主自行撤销 handler 的场景。
- **为什么**：修复 `LIF-05`、`LIF-15`、`LIF-16`，避免破坏 host/crashpad/宿主异步信号处理。
- **备选**：完全禁止 guest 安装信号 handler——损伤兼容性；继续只保存 4 个信号——无法满足“不破坏宿主原有 handler”的规格。

### D9. 内存边界补齐 `madvise`/`brk` 并明确非沙箱

- **决策**：
  - `my_madvise`/`my_posix_madvise` 与 mmap/mprotect/munmap/mremap 共用 guest 允许区/保护检查；对非 guest 区域返回 `EPERM`/`EINVAL`；非 4K 宿主的 DONTNEED 不直接 `memset` 任意 MEM_* 区。
  - `brk` arena 按当前 brk 页边界 `mprotect`：未分配部分 `PROT_NONE`，增长置 RW，收缩回收；越界访问触发可控故障。guest 线程栈属性 > 支持上限返回错误，不截断为 int。
  - 文档统一声明共享地址空间不是安全沙箱、检查存在 TOCTOU，需要隔离用独立进程。
- **为什么**：修复 `LDR-01`、`LDR-02`、`LDR-09` 及 `DES-11`，收口内存边界承诺。
- **备选**：只靠文档声明放弃 madvise/brk——与规格和用户预期不符；实现全地址空间沙箱——超出范围且 box64 不提供。

### D10. 清理、exit 与 fork 统一

- **决策**：
  - per-ELF cleanup 列表使用独立锁/原子状态，`CallCleanup` 逐项弹出时持锁、回调外执行；全局 `CallAllCleanup` 用进程级原子 gate 保证同一时刻一个线程执行；`_exit`/`_Exit` 文档明确直接终止不受 PARK/RETURN_ERROR 影响，或统一策略并测试（实现/文档二选一并锁定）。
  - cleanup 顺序：先完成当前线程 TLS cleanup，再关闭 DSO；多线程退出按明确协议（quiesce 或集中退出线程）执行。
  - atfork 只注册一次（通过全局 active engine 动态处理），prepare 按固定锁序获取/静默所有模块锁，child 先重置全部内部锁（含 `cleanup_mutex`、loader/registry/bridge/signal/dl_api/fork/engine op lock）再执行用户 child 回调；用户回调不在持有内部锁时被调用；若无法支持非静默 fork，检测并返回 BUSY/明确失败。
- **为什么**：修复 `LIF-12`、`LIF-18`、部分 `ARC-01` 日志/配置问题。
- **备选**：依赖 fork 调用方自觉——已有 zygote 场景不可靠；只锁 fork 模块——半更新其他模块链表。

### D11. 构建、测试与验收真实性优先

- **决策**：根 `CMakeLists.txt` 通过 `add_subdirectory`/外部构建 target 构建 `third_party/box64` 的 `weft-engine`，产出并让 `weft`/测试/打包依赖；CTest 设置 timeout，缺引擎/`zig` 输出可审计 SKIP 并不计入 pass；修复所有弱断言；suite 自包含 per-case timeout/进程组清理；临时目录遵循 `TMPDIR`；加入 ASan+UBSan 与 TSan（或平台等价）目标覆盖 P0 压力；`verify_package.sh` 精确校验 16/13 导出、禁止 `my_*`/未授权 local、检查 `libpython3`；`weft.map`/文档核验命令同步。
- **为什么**：修复 `TST-01`～`TST-08`；防止“修完仍全绿但真实引擎未测”。所有修复遵循 mock/纯函数不能替代真实路径证据。
- **备选**：仅手动脚本记录 engine 构建——新环境易失败；保留宽松断言追求绿灯——失去验收意义。

### D12. 实施顺序与验证门（TDD + 分工）

- **阶段 0（契约/测试底座）**：先落地单例/不支持能力/ABI 版本等契约决定与文档；根构建、CTest 超时/跳过、弱断言修复；为 P0 发现写失败测试/复现脚本（允许暂时红）。
- **阶段 1（生命周期/并发/栈/信号/内存 P0）**：按 D1/D3/D4/D6/D8/D9 修复；每项由独立 verifier 复跑失败测试 + 压力/消毒器；禁止多个写者同时修改重叠核心文件。
- **阶段 2（ABI/loader/策略）**：完成 D5/D7 统一 frame/IR、删除 box64 wrapper fallback、ifunc/策略接入/死代码删除；补 E2E 覆盖。
- **阶段 3（边缘/清理/验收）**：D10 剩余 fork/exit 细节、x87/位域/元数据边界、打包/文档/74 项闭环表；全量 `run_all`、真实库 smoke/soak、消毒器结果归档。
- **阶段 4（收尾）**：将本 change 的发现状态回写 `docs/review-findings.md`，运行 `openspec validate`，评审后再考虑归档。
- 实现内部按文件所有权拆分可并行子任务：`engine/box64`、`api/runtime`、`abi/bridge/stub`、`loader/registry`、`tests/build/packaging`；共享头文件与 `weft_engine.c` 单写者串行。subagent 先做只读反证/复现测试，再实现，最后由独立 subagent 验证。

## Finding Traceability

下表将 `docs/review-findings.md` 的全部编号条目映射到本设计的决策、spec 与任务组；分组任务见 `tasks.md`。

| 任务组/主题 | 覆盖发现 |
| --- | --- |
| 1 构建、测试与验收 | `TST-01`、`TST-02`、`TST-03`、`TST-04`、`TST-05`、`TST-06`、`TST-07`、`TST-08` |
| 2 上下文生命周期/锁 | `ARC-01`、`ARC-02`、`ARC-03`、`LIF-03`、`LIF-04`、`LIF-06`、`LIF-08`、`LIF-09`、`LIF-11`、`LIF-12`、`LIF-21` |
| 3 Callback 注册表/bridge | `ARC-12`、`LIF-01`、`LIF-02`、`LIF-07`、`LIF-10`、`LIF-13`、`LIF-14`、`LIF-17`、`LIF-19`、`LIF-20`、`ABI-09`、`ABI-13` |
| 4 ABI/签名/帧/x87 | `ARC-08`、`ARC-09`、`ARC-10`、`ARC-11`、`ABI-01`、`ABI-02`、`ABI-03`、`ABI-04`、`ABI-05`、`ABI-06`、`ABI-07`、`ABI-08`、`ABI-10`、`ABI-11`、`ABI-12`、`LDR-07`、`LDR-08` |
| 5 Loader/策略/IFUNC | `ARC-04`、`ARC-05`、`ARC-06`、`ARC-07`、`LDR-03`、`LDR-04`、`LDR-05`、`LDR-06` |
| 6 信号/内存/exit | `LIF-05`、`LIF-15`、`LIF-16`、`LIF-18`、`LDR-01`、`LDR-02`、`LDR-09` |
| 7 E2E/消毒器/闭环 | 无独立 bug 编号；验证上述各组的真实路径证据并完成 `docs/review-findings.md` 状态闭环 |
| 设计建议 | `DES-01`→D1/D3/2.2；`DES-02`→D2/2.1-2.2；`DES-03`→D4/3.1/3.3；`DES-04`→D5/4.1-4.2；`DES-05`→D6/4.4；`DES-06`→D7/5.1-5.2；`DES-07`→D3/2.3/2.6；`DES-08`→D3/2.4/3.2；`DES-09`→D7/D12/5.7；`DES-10`→D2/2.1；`DES-11`→D9/6.7 |

## Risks / Trade-offs

- [单例/拒绝多 ctx 是 **BREAKING**] → 当前为预发布内部 API，无稳定外部用户；在 `docs/api.md` 明确迁移说明，更新测试/兼容层（`compat/`）后一次性切换。
- [活动调用引用/BUSY 可能使已有调用模式出现新错误] → 文档明确卸载需静默；回调重入 unload 返回 BUSY；提供测试验证正常路径与旧 stub 安全失败。
- [引用计数/epoch 延迟回收增加复杂度] → 仅在 registry/callback 关键路径实现统一辅助；用 TSan/ASan 压力测试和明确所有权注释约束，避免再次引入四份实现。
- [删除未接入 policy/dl_lifecycle 分支可能减少内部可配置性] → 当前公开 `weft_config` 并无 forced_wrapped/forced_emulated 入口；本 change 明确删除未实现的强制配置承诺，只保留真实加载决策所需的单一策略函数。未来若需要强制策略，应作为独立 feature change 连同公开配置、引擎 hook 和 E2E 一起设计。
- [box64 补丁面大且升级困难] → 本 change 先收敛嵌入式 hook/配置接口，将改动集中到 `libweft/` 与少量 hook；记录 patch series，不以重写 box64 为目标。
- [ASan/TSan 在 LoongArch64/box64 JIT 环境可能不稳定] → 优先覆盖纯 Weft 生命周期/回调/ABI/测试模块；guest JIT 路径若无法在消毒器下稳定运行，提供等价压力/guard 测试并在文档记录限制。
- [IFUNC/信号/内存修复可能影响真实库 smoke] → 每阶段保留 `libbrowserengine` smoke/soak（缺库时明确 SKIP 不算通过），优先跑 `dynarec=0/1` 回归。
- [测试平台/`zig`/引擎真实执行耗时增加] → 超时、进程组清理、按能力标记 SKIP；CI 将真实引擎用例与纯单测分段，关键 SKIP 单列。

## Migration Plan

1. 先更新项目文档与接口契约（单例上下文、配置冲突、ABI 版本、不支持 host→guest `A`/静态变参、信号/内存边界），同步 `docs/review-findings.md` 决策列。
2. 阶段 0 落地构建/测试真相与失败测试；确认基线红测可复现（脚本/日志存入测试或文档）。
3. 阶段 1～2 按“一个根因一个提交块”修复，每块包含失败测试→实现→回归→独立验证；不引入未接入的新平行模块。
4. 阶段 3 全量验收：`cmake` 干净构建、`ctest`、`tests/initial/run_all.sh --all`、消毒器目标、打包脚本、真实库 smoke/soak（若环境可用）及文档一致性检查。
5. 回滚策略：以阶段/根因提交为单位回退；box64 submodule 固定在验证过的 commit；若真实库 smoke 因某项修复回归，可临时禁用对应非核心扩展（如高级信号模式）而不是回退整个生命周期/内存修复，并记录豁免项。
