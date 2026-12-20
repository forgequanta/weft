# Weft 实现审查发现记录（最终闭环）

- 原始审查日期：2026-12-17
- 最终回写：2026-12-20（任务 7.4 跨日完成；依据 7.1/7.2/7.3 实现与复跑结果）
- 范围：`src/**`、`include/**`、`third_party/box64/libweft/**`、box64 `weft` 分支补丁、测试与构建/打包脚本、全部文档。
- 来源：架构/实现主线审查；测试与验收审查；API 生命周期并发审查；引擎/加载器/退出/内存审查；ABI/签名/桩/桥接审查。
- 说明：全部 74 个编号条目已写入最终处置与证据；不再存在未讨论的发布条目。状态口径：`已修复`（含已删除未接入路径/已明确边界的能力）、`明确不支持`（按设计 Non-Goal 或显式返回不支持并记录理由）、`延后`（残留边界明确记录、不冒充已修复）。

## 最终状态统计

| 状态 | 数量 | 条目 |
| --- | --- | --- |
| 已修复 | 71 | 除下列 3 项外的全部发现（含 11 项设计建议中已采纳落地的 10 项） |
| 明确不支持 | 2 | `ABI-02`（host→guest `A`/静态变参桩，显式 `WEFT_ERR_UNSUPPORTED`）；`DES-11`（不提供安全沙箱，仅防误伤边界并记录 TOCTOU/4K 限制） |
| 延后 | 1 | `LIF-12`（非静默点任意 fork 的跨模块完整锁快照保护；已修复回调锁序/child 重置/atfork 单次注册/cleanup gate，其余按明确文档限制保留） |

验证基线（7.4 回写时；box64 HEAD `f30ab73a36acf200900a676b50aa9ab640cf48ef`）：`ctest --test-dir build --output-on-failure` **20/20 passed**；`tests/initial/run_all.sh --all` **14/14 suites passed**，extras **5/5 PASS**（含真实 `libbrowserengine-x86_64.so` smoke/soak dynarec=0/1）；`unit_runtime_thread` 134/0；各 suite：loader 53 PASS+2 工具链 SKIP、registry 31/31、callbacks 13/13、threads 34/34、exit 21/21、memory 19/19、signals 15/15、fork 13/13、abi 41/0；ASan+UBSan stress 15/15 PASS，TSan stress 11 PASS/4 平台 SKIP/0 FAIL，plain 15/15 PASS；root smoke 16/13；`openspec validate weft-runtime-hardening --strict` valid。

## 一、架构与契约

### ARC-01 全局单例引擎与多 `weft_ctx` 语义不匹配
- 状态：已修复
- 处置：收敛为单进程单例句柄/引用计数模型（不再承诺多独立 ctx），配置深比较不一致返回冲突错误；统一日志 sink 所有权，resolver/dispatcher 不再跨 ctx 搜索。
- 代码/证据：`src/runtime/context.c`（`g_singleton_ctx`/`singleton_ctx_reset`/配置冲突）、`src/api/callback_api.c`、`src/runtime/log.c`；`unit_runtime_context`、`threads/`、`loader/`、`signals/`；文档 `docs/api.md` 3.1、`docs/architecture.md` 7.1。

### ARC-02 公开 ABI 与引擎 ABI 均无版本/尺寸握手
- 状态：已修复
- 处置：`weft_config`/`weft_engine_config`/`weft_engine_memory_ops` 增加 `struct_size`/`abi_version` 校验；集中 `engine_bridge` 严格校验 13 个引擎符号完整后发布，不新增公开导出（保持 16/13）。
- 代码/证据：`include/weft_types.h`、`include/weft_engine.h`、`src/api/engine_bridge.c`、`src/runtime/context.c`；`unit_runtime_context`、`root_build_smoke.sh build`；`docs/api.md` 3.1、`docs/packaging.md` 6。

### ARC-03 引擎符号解析在多个模块重复实现，且部分失败状态永久缓存
- 状态：已修复
- 处置：集中唯一 `src/api/engine_bridge.c`（统一加载、完整表校验、错误上下文、非成功不发布 resolved）；删除各模块重复 `dlopen/dlsym` 与永久失败缓存。
- 代码/证据：`src/api/engine_bridge.c`；`unit_runtime_context`、`unit_api_method_stub`、`unit_loader_dl_api`、`signal_forward`、`root_build_smoke.sh build`。

### ARC-04 `policy.c`、`dl_lifecycle.c` 及部分 runtime 策略模块未接入真实路径
- 状态：已修复（删除未接入能力）
- 处置：生产 `weft_dlopen`→`weft_loader_decide`→`weft_engine_config.library_policy`→box64 `NewLibrary` 唯一路径；删除未接入的 `src/loader/dl_lifecycle.*` 与无公开入口的 forced/optional/fallback 分支；`runtime/memory.c`、`runtime/thread.c` 真实入口统一接线。
- 代码/证据：`src/loader/policy.c`、`src/api/loader_api.c`、`src/api/engine_bridge.c`、`src/runtime/memory.c`、`src/runtime/thread.c`；`unit_loader_deadcode`、`unit_loader_policy`、`loader/`、`memory/`、`threads/`；`docs/architecture.md` 6.1/3.3。

### ARC-05 `library_paths` 不构成搜索路径隔离
- 状态：已修复
- 处置：显式 `library_paths` 为唯一非 RPATH/RUNPATH 搜索源，不追加默认/宿主目录；默认搜索仅在未配置时使用；真实 E2E 污染环境验证。
- 代码/证据：`third_party/box64/libweft/weft_engine.c::setup_library_paths`、`src/loader/dl_elf.c`、`src/api/loader_api.c`；`loader.explicit_paths_isolation`、`loader.env_not_searched`、`loader.default_env_not_searched`、`loader.blank_paths_use_default`（hostile env 含 `SDL_VIDEO_GL_DRIVER`）；`unit_loader_policy`。

### ARC-06 `prefer_emulated=1` 全局硬编码且与策略默认不一致
- 状态：已修复
- 处置：移除全局 `prefer_emulated`/路径 `precise`/`essential_libs` 启发式，`NewLibrary` 只调用策略 hook；默认表与 `policy.c` 同构（7.3 后 75 项，含 `libxcb-render.so`/`libxcb-render-util.so` emulated 修正）。
- 代码/证据：`third_party/box64/src/box64context.c`、`third_party/box64/src/librarian/library.c`、`third_party/box64/libweft/weft_engine.c`、`src/loader/policy.c`；`loader.direct_engine_policy`、`loader.runtime_category_libstdcxx`/`libgcc`、`registry` 策略用例；`docs/architecture.md` 6.1。

### ARC-07 box64 fork 补丁面过大且嵌入式双语义散落
- 状态：已修复
- 处置：在 `docs/architecture.md` 3.3 固化 5.7 历史 patch series/边界审查（33 提交快照原样保留）；后续 6.2–7.3 线性提交链（至 `f30ab73a3`）继续记录在 3.1；嵌入式差异收敛到配置 hook、`libweft/` 与列明内部 helper。
- 证据：`docs/architecture.md` 3.1/3.3/7.3；`libweft/gen_my_symbol_table.sh`；导出保持 16/13；`docs/real-browserengine.md`。

### ARC-08 x87 `long double` 返回依赖宿主堆生成的 x86 thunk，且引擎忽略 `x87_ret`
- 状态：已修复
- 处置：删除宿主可执行堆 x86 thunk 与 r14/r15 约定；`weft_engine_call` 在 `DynaCall` 返回后从 x87 状态直接写 `regs->x87_ret`，成功/失败路径统一。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/api/signature_api.c`、`include/weft_engine.h`；`unit_api_method_stub`、`unit_abi_layout`、`unit_bridge_callback`、`unit_runtime_thread`；`docs/api.md` 3.4/4。

### ARC-09 x86_64 打包/解包逻辑复制为四份并已产生行为分歧
- 状态：已修复
- 处置：抽取统一 frame/ABI 访问与归一化路径（`src/abi/frame.c`/`x64_pack.c`、`src/stub/va_pack.c`、`src/bridge/callback.c`/`vaargs.c` 共用规则），修复子字宽归一化、A-tail 边界与栈边界分歧。
- 代码/证据：`src/abi/frame.c`、`src/abi/x64_pack.c`、`src/abi/vaargs.c`、`src/stub/va_pack.c`、`src/bridge/callback.c`、`src/bridge/vaargs.c`；`unit_bridge_callback_abi_consistency_43`、`unit_abi_classify`、`unit_abi_vaargs`、`unit_stub_ffi_stub`、`tests/stress/abi/stress_large_stack_args`。

### ARC-10 每次宿主调用重建 libffi CIF，且创建闭包时持全局锁
- 状态：已修复
- 处置：增加有界 CIF/类型树缓存（64 项 LRU，key ≤16 KiB）与共享签名 closure 缓存；签名解析/closure 创建移出 `g_api_lock`，锁内只查表/复核 generation 并发布。
- 代码/证据：`src/stub/ffi_stub.c`、`src/api/signature_api.c`、`src/bridge/vaargs.c`；`unit_stub_ffi_stub`、`unit_api_method_stub`、`unit_bridge_vaargs_policy`；`docs/api.md` 3.3/4.3、`docs/architecture.md` 4.2/4.3。

### ARC-11 宿主 `va_list` 构造依赖 LoongArch 平坦 8 字节表示且无边界哨兵
- 状态：已修复（明确平台边界）
- 处置：LoongArch64 8-byte 槽布局由固定哨兵槽与边界校验保护；非 LoongArch64/布局不匹配/聚合体/`long double` 明确返回 `WEFT_ERR_UNSUPPORTED` 并写入文档。
- 代码/证据：`src/bridge/vaargs.c`、`src/abi/vaargs.c`；`unit_bridge_vaargs_policy`、`unit_abi_vaargs`、`callbacks.vaargs`；`docs/api.md` 4 节。

### ARC-12 符号注册/解析层存在多套契约
- 状态：已修复
- 处置：统一 registry/callback 公共注册契约（冲突检查、原子 `created`、别名/token 重定向、回滚 unregister_if_unbound）；单例模型删除跨 ctx 搜索。
- 代码/证据：`src/registry/registry.c`、`src/api/callback_api.c`、`src/bridge/hostfunc.c`；`unit_registry_registry`、`unit_bridge_callback_lifecycle`、`callbacks.concurrent_registry`、`registry` suite；`docs/api.md` 3.3、`docs/architecture.md` 4.3。

## 二、生命周期、并发与信号

### LIF-01 callback 注册/注销与引擎符号解析 ABBA 死锁
- 状态：已修复
- 处置：固定锁序（state→engine/loader→module），持有 `g_cb_lock` 时不再调用 engine hook；resolver 路径读取无锁/原子状态快照，hook 调用在解锁后进行并由 generation 复核。
- 代码/证据：`src/api/callback_api.c`、`src/api/engine_bridge.c`、`src/librarian/librarian.c`；`threads.callback_loader_lock_sync`、`tests/stress/callback/stress_bridge_contract`、`tests/stress/callback/stress_lifecycle`、`unit_bridge_callback_lifecycle`。

### LIF-02 callback state 与 registry entry 在卸载/并发分发时 UAF
- 状态：已修复
- 处置：state/entry 原子引用计数与延迟回收；`weft_callback_ctx_destroy` 先阻断新 resolver/dispatch、等待在途 state 引用 drain，再销毁 registry/state；find/dispatch 持引用，prune 只标记不可见，bridge 安全 tombstone。
- 代码/证据：`src/registry/registry.c`、`src/api/callback_api.c`；`tests/stress/bridge/stress_registry_lifecycle`、`tests/stress/callback/stress_lifecycle`、`unit_bridge_callback_lifecycle`、`unit_registry_registry`；`docs/architecture.md` 4.3。

### LIF-03 在途 guest 调用未 pin 住 engine/ctx，最后一次 `weft_unload` 可直接释放运行中的引擎
- 状态：已修复
- 处置：guest 调用/调用桩/callback/信号/loader 公共 API 入口活动 pin；reservation/cleanup 阻断新 root 调用并等待 active frames 归零，超时/活动冲突返回 `WEFT_ERR_BUSY` 不释放；当前线程在 active 帧内发起最终 unload/cleanup 直接 BUSY。
- 代码/证据：`src/runtime/context.c`、`src/api/runtime_api.c`、`third_party/box64/libweft/weft_engine.c`、`src/signal/forward.c`；`threads.active_call_busy_dlclose`、`threads.active_call_busy_unload`、`threads.unload_commit_no_late_busy`、`unit_runtime_context`。

### LIF-04 多线程/卸载后线程 TLS 残留已释放的 `x64emu_t`，重新 load 即 UAF
- 状态：已修复
- 处置：每个宿主线程 `x64emu_t` 绑定 context/generation，重载后旧 emu 自动销毁重建；线程退出/cleanup 由 owner 线程执行 `CallThreadCleanup` 并释放/保留节点防 stale ABA；线程注册表 across unload/reload 验证无 UAF/泄漏。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/libtools/threads.c`、`src/runtime/thread.c`；`unit_runtime_thread`、`threads.mt_tls_cleanup_race`、`threads.dlopen_refcount_nodelete_tls`、`tests/stress/runtime/stress_threadpool_reload`；`docs/architecture.md` 7.3。

### LIF-05 信号转发接口非 async-signal-safe，且与卸载竞态/可自死锁
- 状态：已修复（Weft 转发层；box64 内部信号链边界保留）
- 处置：`weft_load` 预解析并缓存成功/失败（新 load 刷新），信号快路径无锁 CAS pin/缓存转发，错误路径纯 TLS 固定槽不取全局锁/不格式化/不分配；外部 handler 通过 `weft_handle_signal` 转发。box64 内部 `thread_get_emu()` 锁/生命周期与 TSan 边界仍记录在 `docs/api.md` 3.6/已知限制。
- 代码/证据：`src/signal/forward.c`、`src/runtime/error.c`；`signals` suite、`unit_signal_forward`、`tests/stress/signal/stress_signal_fastpath`、`stress_signal_lock_deadlock`、`stress_signal_unload_race`；`docs/api.md` 3.6、`docs/architecture.md` 7.4。

### LIF-06 `weft_unload` 持全局状态锁执行 guest fini/引擎清理，可重入死锁
- 状态：已修复
- 处置：状态锁内只做状态转移所有权摘除；loader 关闭/guest fini/engine cleanup 在锁外执行，CLOSING 状态拒绝新调用；回调和重入 API 安全失败而非自死锁。
- 代码/证据：`src/runtime/context.c`、`src/api/runtime_api.c`、`src/api/loader_api.c`；`threads.committing_nonfinal_busy_retry`、`threads.unload_commit_many_threads`、`exit.reentrant`、`unit_runtime_context`。

### LIF-07 `weft_dlclose` 无条件使该上下文全部 method stub 失效
- 状态：已修复
- 处置：stub 记录 owner handle/三态 lookup 隔离；显式 handle/伪句柄 stub 随对应 handle last_ref 失效，`RTLD_DEFAULT` global stub 按实际卸载范围精确失效，无关库/共享依赖未卸载不失效。
- 代码/证据：`src/api/signature_api.c`、`src/api/loader_api.c`、`src/loader/dl_api.c`；`loader.global_stub_shared_dependency`、`loader.global_hostfunc_pseudo`、`loader.unload_stub_lifetime`、`threads.target_unloading_isolation`、`unit_api_method_stub`；`docs/api.md` 3.2。

### LIF-08 signature API 缺少 `weft_ctx_is_live` 校验
- 状态：已修复
- 处置：公开 `weft_method_stub`/`weft_dlsym_with_signature` 等入口统一校验 live/有效句柄；非 live/旧句柄安全失败，不创建永久 state 节点。
- 代码/证据：`src/api/signature_api.c`、`src/api/loader_api.c`；`unit_api_method_stub`、`loader.unload_stub_lifetime`、`unit_runtime_context`。

### LIF-09 错误存储为任意/已卸载指针创建永久全局节点
- 状态：已修复
- 处置：错误槽改为当前线程固定 32 槽 TLS LRU 文本存储；不在全局错误节点表为伪造/已卸载指针创建节点；删除全局指针链表增长。
- 代码/证据：`src/runtime/error.c`、`src/loader/dl_api.c`、`src/api/engine_bridge.c`；`unit_loader_dl_api`、`unit_runtime_context`、`loader/`；`docs/architecture.md` 7.1/7.7。

### LIF-10 退役 signature stub 永久隔离导致内存/可执行页泄漏
- 状态：已修复
- 处置：固定永久 trampoline 槽池（16384×32B）永不复用，失效时原子清槽并安全零返回；heavyweight 记录/签名在最后在途引用后回收；共享签名 closure 缓存上限 1024，资源有界且不随 load/unload 增长。
- 代码/证据：`src/api/signature_api.c`、`src/stub/ffi_stub.c`；`unit_api_method_stub`、`loader.unload_stub_lifetime`、`loader.wrapped_resource_cycle`、`tests/stress/loader/stress_old_stub`；`docs/api.md` 3.2/已知限制。

### LIF-11 live-slot 表会累积耗尽，retired ctx 永久泄漏
- 状态：已修复
- 处置：采用静态单例持久 handle（`g_singleton_ctx`）+ 原子 state/live 标志；删除 4096 live-slot 表与 `g_retired_ctxs` 永久链，重载复用地址并明确不提供永久 ABA token。
- 代码/证据：`src/runtime/context.c`；`unit_runtime_context`、`threads.mt_tls_cleanup_race`、`loader` reload 用例；`docs/api.md` 3.1。

### LIF-12 fork/atfork 子进程锁、回调和半更新状态问题
- 状态：延后（已修复主要锁序/child/回调路径，任意非静默点跨模块完整快照保留为明确限制）
- 处置：用户 prepare/parent/child 回调在释放内部锁后执行；child 先重置全部内部锁/cleanup gate/atfork 状态再执行用户 child 回调；`context_atfork`/engine atfork 单次注册动态读取 active engine；`cleanup_mutex` 在 atfork child 复位。残留：非静默点 fork 不静默全部 loader/callback/registry/engine op_lock，仍可能看到其它线程部分 mutation；风险由 `docs/architecture.md` 7.5 与 `unit_runtime_fork`/`fork`/`stress_exit_fork_atexit_core` 回归锁定，彻底方案需进程隔离或强制 quiesce API。
- 代码/证据：`src/runtime/fork.c`、`src/runtime/context.c`、`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/tools/cleanup.c`；`fork/` 13/13、`unit_runtime_fork`、`tests/stress/exit/stress_fork_atexit_core`。

### LIF-13 卸载顺序导致“库已关闭但旧 stub 仍 alive”窗口，ops user 过早释放
- 状态：已修复
- 处置：公开卸载先失效旧 stub/签入 closing，再 engine dlclose/loader destroy；`weft_dlapi_clear_ops` 等待在途 ops 退出后才释放 ops.user；最终卸载目标在 commit 前精确 tombstone。
- 代码/证据：`src/api/runtime_api.c`、`src/api/loader_api.c`、`src/api/signature_api.c`；`loader.unload_stub_lifetime`、`loader.dlclose_ranges_oom`、`threads.target_unloading_isolation`、`tests/stress/loader/stress_old_stub`。

### LIF-14 引擎 cleanup 释放 callback 记录时 bridge 仍可能可达
- 状态：已修复
- 处置：cleanup 先阻断新 root 调用并等待 active calls/callbacks/TLS cleanup 归零，再执行当前线程 cleanup/closeAllDLOpened；callback bridge 先逐项 invalidate（tombstone 安全失败），hostfunc/callback 记录在无在途引用后回收。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/api/callback_api.c`、`src/api/runtime_api.c`；`threads.active_call_host_cb_busy_dlclose`、`threads.fini_tls_host_cb`、`tests/stress/loader/stress_old_stub`、`tests/stress/callback/stress_lifecycle`。

### LIF-15 `host_dispatch_signal=1` 绕过宿主 handler 且向 `SA_SIGINFO` 传 NULL ucontext
- 状态：已修复
- 处置：host_dispatch 模式同样保存/查询当前宿主 disposition；`EmitSignal`/chain_host 统一传递合法 `siginfo_t`/`ucontext_t`（合成 guest ucontext 或在无 ucontext 场景安全处理），不直接 raise 绕开宿主 handler。
- 代码/证据：`third_party/box64/src/libtools/signals.c`、`src/os/emit_signals_linux.c`、`src/signal/forward.c`；`signals.host_dispatch_live_handler`、`signals.host_sigsegv_chain`、`signals.emit_signal_siginfo_uc_*`、`signals.host_dispatch_guest_crash_forward`；`unit_sig_sig`。

### LIF-16 guest 修改的异步信号 handler 在 unload 后被重置为 `SIG_DFL`
- 状态：已修复
- 处置：保存/恢复表扩展到 `MAX_SIGNAL+1` 原 disposition/最后写入，覆盖所有 guest 修改信号；卸载逐一恢复宿主原 handler，不覆盖为 `SIG_DFL`；host_dispatch/嵌入模式边界由 seqlock 记录。
- 代码/证据：`third_party/box64/src/libtools/signals.c`、`third_party/box64/src/box64context.c`；`signals.host_sigusr1_sigterm_preserved`、`signals.host_sigsegv_after_unload`、`unit_signal_forward`；`docs/architecture.md` 3.3/7.4。

### LIF-17 dl_api ops 拷贝后无生命周期 pin
- 状态：已修复
- 处置：`set_ops/clear_ops/ctx_destroy` 以 active_ops 计数/quiesce 等待所有已拷贝 hook 退出后更新/清理；调用方在返回后释放 `ops.user`；hook 调用不再持全局 registry 锁。
- 代码/证据：`src/loader/dl_api.c`、`src/api/loader_api.c`、`src/api/signature_api.c`；`tests/stress/callback/stress_bridge_contract`、`unit_loader_dl_api`、`unit_api_method_stub`；`docs/architecture.md` 4.3/6.2。

### LIF-18 exit/atexit 清理并发、清理顺序与退出入口语义
- 状态：已修复
- 处置：per-ELF/context-wide/quick/每线程 cleanup 表统一 `cleanup_mutex`，锁内弹出、锁外回调；`CallAllCleanup` 进程级 gate 防重复/截断；先执行当前线程 TLS 析构再关闭 DSO并延迟 unmap；`_exit`/`_Exit` 三策略直接终止无清理，PARK/RETURN_ERROR 语义明确。
- 代码/证据：`third_party/box64/src/tools/cleanup.c`、`third_party/box64/src/wrapped/wrappedlibc.c`、`third_party/box64/src/librarian/library.c`、`third_party/box64/libweft/weft_engine.c`；`exit/` 21/21、`tests/stress/exit/stress_cleanup`、`stress_exit_cleanup` RC=0；`docs/exit.md`。

### LIF-19 callback tombstone/失败路径未清理 x87 返回状态
- 状态：已修复
- 处置：callback 失败/过期 bridge/无 dispatcher 路径按签名返回类型区分 x87 返回类，压入零/正确 `long double` 并维护 x87 栈；成功路径使用 `fpu_st_set_raw` 等精确设置。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/bridge/callback.c`、`src/api/callback_api.c`；`unit_bridge_callback`、`unit_bridge_callback_lifecycle`、`unit_abi_layout`；`docs/api.md` 3.4。

### LIF-20 变参策略注册校验与运行时校验不一致
- 状态：已修复
- 处置：注册阶段按实际 dispatch 能力收紧 `WEFT_VAARGS_NULL_TERMINATED` 仅支持 `vaargs_type='p'` 与 V 尾签名，其它类型/非法参数在注册阶段返回错误；错误信息明确且负向测试覆盖。
- 代码/证据：`src/registry/registry.c`、`src/bridge/vaargs.c`、`src/abi/vaargs.c`；`callbacks.vaargs`、`unit_bridge_vaargs_policy`、`unit_registry_registry`；`docs/api.md` 3.5。

### LIF-21 fork 拥有者/worker 计数与错误归属在跨 ctx 分发时不一致
- 状态：已修复
- 处置：单例模型只允许当前唯一 ctx/dispatcher 归属，删除跨 ctx 搜索；fork worker 计数、active pin 与错误槽按当前线程/当前 generation 归属。
- 代码/证据：`src/runtime/context.c`、`src/runtime/fork.c`、`src/api/callback_api.c`、`src/runtime/error.c`；`unit_runtime_context`、`unit_runtime_fork`、`threads.callback_loader_lock_sync`、`tests/stress/exit/stress_fork_atexit_core`。

## 三、加载器、策略与内存

### LDR-01 guest `madvise`/`posix_madvise` 可绕过内存边界直接作用于宿主映射
- 状态：已修复（目标平台 16 KiB 页；4 KiB 跨平台分支边界明确保留）
- 处置：`my_madvise`/`my_posix_madvise` 先校验 guest owned/逻辑保护，拒绝宿主私有/共享/堆栈/libc/ELF/`MEM_*`；16 KiB 宿主页 `DONTNEED` 逐 guest 4 KiB 页两阶段校验与私有页清零，共享页保留内容；对齐/未知 advice/length==0 参数边界明确。4 KiB 宿主页分支直接 host `madvise` 的跨平台限制见 `docs/architecture.md` 7.6。
- 代码/证据：`third_party/box64/src/wrapped/wrappedlibc.c`、`src/runtime/memory.c`；`memory.madvise_host_*`、`memory.madvise_guest_allowed`、`memory.madvise_guest_edges`、`unit_runtime_memory`。

### LDR-02 `brk` 1 GiB arena 一次映射为 RW，无 guard/按 brk 调整保护
- 状态：已修复
- 处置：brk arena 以 `PROT_NONE` 预留并按增长/收缩增量 RW/PROT_NONE；保护变更 `mutex_mmap→mutex_prot` 两阶段失败回滚，跳过重映射/栈/ELF 页；越界访问触发受控 SIGSEGV。
- 代码/证据：`third_party/box64/src/custommem.c`、`src/runtime/memory.c`；`memory.brk_oob_*`、`memory.brk_shrink_guard_*`、`memory.brk_fixed_remap_shrink`、`unit_runtime_memory`；`docs/architecture.md` 7.6。

### LDR-03 IFUNC eager fixup 多处正确性问题
- 状态：已修复
- 处置：相对 soname 走搜索路径解析；IFUNC 图以 `(base,name/resolver)` 去重、支持跨 DSO 同名与 >64/>32 动态容量；GOT 写经受控 `memory_ops` 跨页保护；resolver 在 loader 锁外执行并支持登记/回调重入；超限报错不静默截断。
- 代码/证据：`src/api/loader_api.c`、`src/loader/dl_elf.c`、`src/api/callback_api.c`；`loader.ifunc_relative_soname_*`、`loader.ifunc_same_name`、`loader.ifunc_many_over_64`、`loader.ifunc_chain_over_32`、`loader.ifunc_cross_page`、`loader.ifunc_resolver_reentry`、`unit_loader_policy`。

### LDR-04 resolver 硬错误被吞、UNKNOWN+hostdata 可能误套 bridge
- 状态：已修复
- 处置：resolver lookup 区分 `WEFT_ERR_NOT_FOUND` 与 hard error，hard error 立即终止重定位并保留 symbol/requester/reason；仅明确 FUNC/确认 bridge 应用 `getAlternate`，UNKNOWN+DATA/hostdata 返回原始地址；请求方缺失诊断完整。
- 代码/证据：`third_party/box64/src/librarian/librarian.c`、`third_party/box64/src/elfs/elfloader.c`、`libweft/weft_engine.c`；`registry.hard_resolver_error.{interp,dynarec}`（31/31）、`loader.env_not_searched`、`unit_loader_policy`；`docs/architecture.md` 5/6.1。

### LDR-05 ELF 元数据解析依赖节头，sstrip 后静默失效
- 状态：已修复
- 处置：bind-now/IFUNC/版本/依赖分析以 ELF64 program header + `PT_DYNAMIC` 动态段为主路径，无节头 sstrip 库仍可完整解析；畸形/越界/循环/超限返回负错误不静默成功。
- 代码/证据：`src/loader/dl_elf.c`；`loader.elf_sstrip`、`loader.elf_graph`、`loader.ifunc_default_search`；`docs/architecture.md` 5 节。

### LDR-06 `find_library` 版本 token 与 `$ORIGIN` 匹配边界
- 状态：已修复
- 处置：版本 token 严格匹配 `.so` 后 `.digits` 段，拒绝 `.bad`/`.x`/bare name；`$ORIGIN`/`${ORIGIN}` 仅显式 origin 非空时展开，相对/绝对/symlink/soname 搜索边界测试覆盖。
- 代码/证据：`src/loader/policy.c`、`src/loader/dl_elf.c`；`loader.explicit_paths_origin_rpath`、`loader.explicit_paths_overlong*`、`loader.direct_engine_policy`、`unit_loader_policy`。

### LDR-07 `HAVE_LD80BITS` 路径丢失 x87 精度控制（PC=24/53）
- 状态：已修复
- 处置：`HAVE_LD80BITS` 分支按 `emu->cw.f.C87_PC` 24/53/64 位 significand 等价值舍入/编码，保持与非 LD80 分支一致；文档边界明确。
- 代码/证据：`third_party/box64/src/emu/x87emu_private.c`、`src/abi/layout.c`；`unit_abi_layout`、`unit_abi_classify`；`docs/api.md` 3.4/已知限制。

### LDR-08 x87 非 LD80 路径 NaN/异常细节不完整
- 状态：已修复
- 处置：`fpu_ld80_encode`/`fpu_st_set_ld_exact`/binary128↔x87 对称保留 quiet/signaling/payload 位并折叠 sticky payload；NaN/Inf/-0/舍入测试覆盖；平台缺失 `ld80` 已知边界保留。
- 代码/证据：`third_party/box64/src/emu/x87emu_private.c`、`src/abi/layout.c`；`unit_abi_layout`、`unit_abi_classify`、`unit_bridge_callback`；`docs/api.md` 3.4。

### LDR-09 `my_pthread_create` 对超大 guest 栈属性截断
- 状态：已修复（32 位 guest 运行时仅编译级边界）
- 处置：guest 线程栈统一上限 1 GiB，`pthread_attr_setstacksize/setstack`、`my_pthread_create`、`my_prepare_thread` 等转换前校验，超限 `EINVAL` 不创建/不残留记录；失败创建回滚释放自有栈并保留异常回滚测试。`BOX32=ON` 32 位路径同步校验，但仓库无 32 位 guest fixture/suite 运行时机制，仅编译级+代码路径校验。
- 代码/证据：`third_party/box64/src/libtools/threads.c`、`threads32.c`、`src/runtime/thread.c`；`threads.failed_create_rollback`、`threads.failed_create_guarded_rollback`、`threads.stack_attr_boundary`、`unit_runtime_thread`；`docs/api.md` 2.4/已知限制。

## 四、ABI、签名、桩与桥接

### ABI-01 NBL 签名直接作为 box64 wrapper 名 fallback，字母语义完全不同
- 状态：已修复
- 处置：删除 NBL 签名直接查 box64 wrapper 表的不安全 fallback；公共 bridge 要求统一 signature resolver/dispatcher，未知/不支持签名显式失败，不静默套用不同文法 wrapper。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/api/signature_api.c`、`src/bridge/callback.c`；`unit_api_method_stub`、`unit_bridge_callback`、`abi/` 41/0；`docs/architecture.md` 4.1/4.3。

### ABI-02 host→guest 桩的 `A`（va_list）未做布局转换，仅按裸指针传递
- 状态：明确不支持
- 处置/理由：host→guest `A` 布局转换与静态变参 `V` 不在公开 stub 能力内；`weft_method_stub`/`weft_dlsym_with_signature` 创建阶段明确拒绝静态 `V` 与任何 `A` 参数并返回 `NULL`/`WEFT_ERR_UNSUPPORTED`，不再静默误传宿主 `va_list` 指针。结构化变参通过 `weft_register_hostfunc_with_vaargs_policy`/callback 方向支持。
- 代码/证据：`src/api/signature_api.c`、`src/abi/x64_pack.c`；`unit_api_method_stub`、`unit_stub_ffi_stub`；`docs/api.md` 3.4/3.5/已知限制。

### ABI-03 A-tail 解码直接解引用 guest `va_list` 指针，绕过 `mem_ops` 与边界
- 状态：已修复
- 处置：A-tail 解码经 guest memory reader/`mem_ops` 与显式栈窗口边界校验，先复制并校验 24 字节 `va_list` 结构及 `gp_offset/fp_offset`，所有槽读取受 guest 栈/overflow 区域边界约束；异常地址/越界返回错误不裸读宿主内存。
- 代码/证据：`src/abi/vaargs.c`、`src/bridge/vaargs.c`、`src/abi/frame.c`；`unit_abi_vaargs`、`unit_bridge_vaargs_policy`、`stress.abi.large_stack_args`、`abi.seccomp_large_frame_8m`。

### ABI-04 宿主→guest 桩每次分配/清零 64 KiB 堆栈并持全局锁
- 状态：已修复
- 处置：新 stubs 通过 `regs->stack_args/stack_args_len` 精确准备栈参数负载，由引擎拷贝到 guarded per-thread guest 栈，不再每次 calloc/清零/free 64 KiB 宿主堆栈；ops 获取使用 quiesce/原子引用而非持全局锁执行调用。
- 代码/证据：`include/weft_engine.h`、`src/api/signature_api.c`、`third_party/box64/libweft/weft_engine.c`；`unit_api_method_stub`、`tests/stress/abi/stress_large_stack_args`、`stress_abi_engine_reentrant`；`docs/api.md` 3.2/4。

### ABI-05 外部栈重定位固定复制 4096 字节，可越界读取/截断参数且 seccomp 回退不安全
- 状态：已修复
- 处置：调用方提供精确 `stack_args_len`，引擎校验 guest 栈范围并按实际长度复制，不再固定 4 KiB；外部 `rsp` 不在 guest 栈且无 `stack_args` 时拒绝，不在宿主栈执行；seccomp 禁止 `process_vm_readv` 场景仍可完成大帧调用。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/api/signature_api.c`；`abi.large_stack_args_9k`、`abi.large_stack_args_16k`、`abi.large_stack_frame_160k`、`abi.seccomp_large_frame_8m`、`stress.abi.large_stack_args`；`docs/architecture.md` 4.4。

### ABI-06 `bridge/vaargs.c` 的 `prepare_x64_frame` 固定要求/读取 4096 字节栈窗口
- 状态：已修复
- 处置：取消固定 4096 预读；frame/va_reader 使用 guest 栈 lo/hi 与 `mem_ops` 惰性按实际槽读取并做地址/长度溢出校验，页边界/保护页/所有参数在寄存器时仍成功。
- 代码/证据：`src/bridge/vaargs.c`、`src/abi/frame.c`、`src/abi/vaargs.c`；`unit_abi_vaargs`、`unit_bridge_vaargs_policy`、`tests/stress/stack/stress_engine_stack_bounds`、`abi.va_many`/`abi.va_mix`。

### ABI-07 `weft_abi_layout_desc` 对 union 零宽位域布局错误
- 状态：已修复
- 处置：零宽位域判断先于 union/struct size/align 更新，union 中零宽位域不贡献 size/align；补 union 位域布局/分类一致性测试。
- 代码/证据：`src/abi/layout.c`；`unit_abi_layout`、`unit_abi_classify`、`unit_bridge_callback_abi_consistency_43`。

### ABI-08 运行时签名解析接受尾部 `V`，与 4.4 路径不一致
- 状态：已修复
- 处置：统一使用严格运行时签名解析，callback/vaargs 路径拒绝尾部 `V` 静态变参签名并返回 `WEFT_ERR_SIGNATURE`，不再静默截断参数。
- 代码/证据：`src/bridge/callback.c`、`src/abi/vaargs.c`、`src/bridge/vaargs.c`；`unit_bridge_vaargs_policy`、`unit_bridge_callback`、`unit_abi_vaargs`。

### ABI-09 `weft_hostfunc_register*` 的 existed 检查与回滚 TOCTOU
- 状态：已修复
- 处置：registry 注册接口在同一写锁内原子返回 `created`；绑定失败只回滚本次真正创建且未发布的条目（`weft_registry_unregister_if_unbound`），不注销并发线程成功发布的同名条目。
- 代码/证据：`src/registry/registry.c`、`src/bridge/hostfunc.c`、`src/api/callback_api.c`；`tests/stress/callback/stress_bridge_contract`、`stress_callback_hostfunc_concurrent`、`callbacks.concurrent_registry`、`unit_registry_registry`。

### ABI-10 小整数高位归一化在不同解包路径不一致
- 状态：已修复
- 处置：统一 `WEFT_ABI_VALUE_INT` 子字宽整数归一化/符号扩展规则，经共享 normalize/frame 路径在 callback、va_pack、x64_pack、stub 返回路径一致；跨路径一致性测试覆盖。
- 代码/证据：`src/abi/frame.c`、`src/abi/x64_pack.c`、`src/stub/va_pack.c`、`src/bridge/callback.c`；`unit_bridge_callback_abi_consistency_43`、`unit_abi_classify`、`unit_stub_ffi_stub`。

### ABI-11 `weft_engine_call` 重入保存/恢复不完整
- 状态：已修复
- 处置：扩展 saved emu 保存/恢复普通寄存器、x87/MMX/MXCSR、segs/segs_offs/segldt/seggdt、`tlsdata`（resize 安全处理）、deferred_signal 状态/pending 队列、critical_section 与 context/generation 校验；嵌套调用返回外层状态一致。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`；`tests/stress/abi/stress_engine_reentrant`、`unit_runtime_thread`、`abi/`、`unit_bridge_callback`。

### ABI-12 引擎 callback wrapper 的 x87 返回值直接 `memcpy`，依赖宿主 `long double` 布局
- 状态：已修复
- 处置：callback x87 返回按 `HAVE_LD80BITS` 分支使用 `LD2localLD`/`fpu_st_set_raw` 等转换路径，不再裸 `memcpy` 10 字节；成功/失败返回路径一致。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/emu/x87emu_private.c`；`unit_bridge_callback`、`unit_abi_layout`、`unit_runtime_thread`。

### ABI-13 公共 hostfunc 注册与 registry 的 tombstone/prune 语义不一致（别名/并发）
- 状态：已修复
- 处置：统一公共 API 与 registry 注册/别名/冲突/回滚语义，公共接口与 registry 共用校验；entry 引用计数/延迟回收、tombstone/prune 不破坏在途读者；删除跨 ctx 隐式 fallback。
- 代码/证据：`src/registry/registry.c`、`src/api/callback_api.c`、`src/bridge/hostfunc.c`；`unit_registry_registry`、`unit_bridge_callback_lifecycle`、`stress.bridge.registry_lifecycle`、`callbacks.concurrent_registry`；`docs/api.md` 3.3。

## 五、构建、测试与验收

### TST-01 根 CMake 不会生成 `libweft-engine.so`
- 状态：已修复
- 处置：根 `CMakeLists.txt` 经 `cmake/WeftEngine.cmake` 的 ExternalProject 自动配置/构建 box64 `weft-engine` 并输出 `build/libweft-engine.so`；`weft` 与 unit tests 显式依赖 `weft-engine`；缺失子模块/编译失败非零失败并诊断。
- 代码/证据：`CMakeLists.txt`、`cmake/WeftEngine.cmake`、`cmake/WeftTests.cmake`；`tests/spikes/run_root_build_smoke.sh build` PASS（16/13）；`docs/testing.md` 3.1、`docs/packaging.md` 1。

### TST-02 CTest 无超时，环境缺失时单元测试静默通过
- 状态：已修复（TSan 平台 SKIP 有独立说明）
- 处置：CTest 每测试设置 `TIMEOUT`/`SKIP_RETURN_CODE=77`；缺引擎/zig 打印可审计 `[SKIP]` 并单列 skipped，不计 PASS；完整环境必须真实执行且 skipped=0；TSan 4 个未插桩 box64 引擎夹具因平台冲突显式 SKIP，不计 PASS，另有 ASan+UBSan/plain 与纯 Weft TSan 替代。
- 代码/证据：`cmake/WeftTests.cmake`、`tests/sanitizer/run_sanitizers.sh`、`docs/testing.md` 3.2/3.5/8；`ctest --test-dir build --output-on-failure` 20/20。

### TST-03 多处弱断言/可能虚假通过
- 状态：已修复
- 处置：lazy unresolved、vfork/clone 崩溃、exit legacy 红证、memory 诊断、signals 重复断言等改为强断言/精确匹配；仅明确环境/工具链限制允许 `[SKIP]`；负向自检与 `--tamper` 覆盖真实 suite。
- 代码/证据：`tests/initial/suites/registry/registry_runner.c`、`fork/fork_runner.c`、`exit_legacy/repro.sh`、`memory/host_memory.c`、`signals/host_runner.c`；`tests/initial/run_all.sh --self-check`、`registry.hard_resolver_error` 31/31、`fork` 13/13、`memory` 19/19、`signals` 15/15。

### TST-04 临时目录/文件硬编码与失败清理残留
- 状态：已修复
- 处置：unit/initial 测试统一遵循 `TMPDIR`/`mkdtemp` 受控临时根，并注册 `atexit`/signal trap 清理；run_all 为每 suite 提供独立 TMPDIR 并在退出/失败/超时清理（legacy exit 红证日志例外明确）。
- 代码/证据：`tests/unit/runtime/test_context.c`、`test_memory.c`、`tests/unit/bridge/test_callback.c`、`tests/initial/run_all.sh`；`ctest` 20/20、`run_all.sh --all` 14/14 suites。

### TST-05 测试运行器超时/进程组清理不一致
- 状态：已修复
- 处置：所有 initial runner 增加 per-case `waitpid` 超时与进程组清理；`run_all.sh` 使用 `setsid` + 进程组 kill、per-suite timeout、受控 TMPDIR，超时无孤儿进程；suite 自包含直接执行也安全终止。
- 代码/证据：`tests/initial/common.h`、各 `suites/*/run.sh`/runner、`tests/initial/run_all.sh`；`run_all.sh --self-check`、`run_all.sh --all` 14/14。

### TST-06 打包/符号验收脚本与文档契约不一致
- 状态：已修复
- 处置：`packaging/verify_package.sh` 精确校验 libweft 16 个逐项导出、engine 13 个导出（含 callback dispatcher/invalidate）、拒绝其它 LOCAL/`my_*`/`my32_*`、显式允许 4 个 LOCAL glue；检查 `libbox64`/`libbox64-shared`/`libnbl`/`libpython3` 依赖与 RPATH；负向 selftest 覆盖；`weft.map` 逐项白名单 + `local: *;`。
- 代码/证据：`packaging/verify_package.sh`、`weft.map`、`tests/packaging/verify_package_selftest.sh`；`packaging/verify_package.sh` PASS、`docs/packaging.md` 4。

### TST-07 测试覆盖缺口（规格承诺但缺少真实端到端证据）
- 状态：已修复
- 处置：新增/强化 7.1/7.3 真实 E2E：`callbacks.vaargs` 真实返回值 230/上下文/越界拒绝、`callbacks.concurrent_registry` 6000 分发 + 300 注册注销、`loader.unload_stub_lifetime` 四类旧 stub、hostile env 含 `SDL_VIDEO_GL_DRIVER`、真实 `libbrowserengine` smoke/soak dynarec=0/1、policy 75 项与 xcb-render 两库 emulated、dynarec=1 registry、`--self-check`/`--tamper`、真实旧 stub 压力；`registry.hard_resolver_error` 两模式通过。
- 代码/证据：`tests/initial/suites/{callbacks,loader,registry}/`、`tests/real/`、`tests/initial/run_all.sh`；`run_all.sh --all` 14/14 suites + extras 5/5；`docs/testing.md` 第 7/8 章、`docs/real-browserengine.md`。

### TST-08 文档/标准构建与实际产物不一致
- 状态：已修复
- 处置：文档同步根 CMake 自动构建引擎、16/13 精确导出及 4 个 LOCAL glue、CTest timeout/SKIP77、默认 wrapped 75 项与 `libxcb-render*` emulated、ERROR_LEN 512 边界、7.1/7.2/7.3 验证矩阵、真实库 5/5 extras；删除未实现/已删除能力承诺。
- 代码/证据：`docs/architecture.md`、`docs/api.md`、`docs/testing.md`、`docs/exit.md`、`docs/packaging.md`、`docs/real-browserengine.md`、`docs/review-findings.md`；`openspec validate weft-runtime-hardening --strict` valid；`git diff --check` clean。

## 六、设计改进建议

### DES-01 用“小型不朽 handle + 可回收 payload”替代整块 ctx tombstone
- 状态：已修复（采纳静态单例持久 handle 方案）
- 对应/证据：`ARC-01`/`LIF-03`/`LIF-08`/`LIF-09`/`LIF-11`；`src/runtime/context.c::g_singleton_ctx` 原子 state/live 与可恢复 payload，无 retired 链；`docs/api.md` 3.1、`unit_runtime_context`、`threads.mt_tls_cleanup_race`。

### DES-02 错误存储改为纯 TLS 固定槽，去掉全局 registry 节点
- 状态：已修复
- 对应/证据：`LIF-09`/`LIF-05`；`src/runtime/error.c` 固定 32 槽 TLS LRU 文本存储，`weft_dlapi_error` 不再为任意指针建全局节点；`docs/api.md` 3.1/3.6、`unit_loader_dl_api`、`stress_signal_fastpath`。

### DES-03 registry entry 使用引用计数/RCU 延迟回收，统一 tombstone+prune 语义
- 状态：已修复
- 对应/证据：`LIF-02`/`LIF-10`/`ABI-13`；`src/registry/registry.c` entry 原子引用与延迟回收、prune 后不可见、`weft_registry_foreach` 快照/引用安全；`tests/stress/bridge/stress_registry_lifecycle`、`stress_callback_lifecycle`、`unit_registry_registry`、`unit_bridge_callback_lifecycle`。

### DES-04 统一 guest frame 访问器与归一化规则
- 状态：已修复
- 对应/证据：`ARC-09`/`ABI-02`～`ABI-06`/`ABI-10`；`src/abi/frame.c`/`src/abi/x64_pack.c`/`src/abi/vaargs.c`/`src/stub/va_pack.c`/`src/bridge/vaargs.c` 共享归一化/边界规则（host→guest A 按 ABI-02 明确不支持）；`unit_bridge_callback_abi_consistency_43`、`unit_abi_classify`、`unit_abi_vaargs`、`stress_large_stack_args`。

### DES-05 引擎直接导出 x87 返回值，删除宿主堆机器码 thunk
- 状态：已修复
- 对应/证据：`ARC-08`/`ABI-12`/`LIF-19`；`third_party/box64/libweft/weft_engine.c` 从 x87 状态写 `x87_ret`，`src/api/signature_api.c` 不再生成宿主 x86 thunk；`unit_api_method_stub`、`unit_abi_layout`、`unit_bridge_callback`。

### DES-06 策略只保留一条真实执行路径
- 状态：已修复
- 对应/证据：`ARC-04`/`ARC-05`/`ARC-06`/`LDR-06`；`src/loader/policy.c` + `weft_engine_config.library_policy` hook；`dl_lifecycle.*` 与 forced/optional/unused fallback 已删除；`loader.explicit_paths_*`、`loader.default_env_not_searched`、`loader.direct_engine_policy`、`unit_loader_deadcode`、`unit_loader_policy`。

### DES-07 明确单例引擎下的调用生命周期协议
- 状态：已修复
- 对应/证据：`ARC-01`/`LIF-03`/`LIF-06`/`LIF-12`/`LIF-13`；单例引用计数 + 活动 pin + preflight reservation/等待 active frames/BUSY 语义、锁外 teardown；`docs/api.md` 3.1、`docs/architecture.md` 7.1/7.3、`threads`/`exit`/`unit_runtime_context`。

### DES-08 统一锁顺序并禁止持锁调用外部/guest 代码
- 状态：已修复
- 对应/证据：`LIF-01`/`LIF-06`/`LIF-12`/`LDR-03`/`ABI-09`；`src/runtime/context.c` 锁序检查、`src/api/engine_bridge.c`、`src/api/loader_api.c`、`third_party/box64/libweft/weft_engine.c` 回调前释放 op_lock/lib-loader 锁；`threads.callback_loader_lock_sync`、`loader.ifunc_resolver_reentry`、`stress_bridge_contract`、`stress_callback_lifecycle`。

### DES-09 box64 补丁按接口层收敛并建立升级回归
- 状态：已修复
- 对应/证据：`ARC-07`/`LDR-05`/`LDR-07`/`LDR-08`；`docs/architecture.md` 3.1/3.3 patch series 与 6.2/6.6/6.7/6.9/7.1/7.3 提交链（HEAD `f30ab73a3`）、`libweft/weft_engine.c` 配置/策略/内存/信号 hook、`tests/spikes/run_root_build_smoke.sh`、`loader`/`registry`/`signals`/`memory` suites。

### DES-10 公共与引擎 API 加 ABI 版本/能力协商
- 状态：已修复（保持 16/13 公开导出不增）
- 对应/证据：`ARC-02`/`ARC-03`；`weft_config`/`weft_engine_config`/`weft_engine_memory_ops` `struct_size`+`abi_version` 校验，`src/api/engine_bridge.c` 严格 13 符号完整表校验与 `$ORIGIN` 加载，`weft.map` 精确 16/13 导出；`unit_runtime_context`、`root_build_smoke.sh build`、`packaging/verify_package.sh`。

### DES-11 明确内存边界是“防误伤”而非安全沙箱
- 状态：明确不支持（安全沙箱/隔离为设计 Non-Goal；已按建议修复防误伤边界并明确 TOCTOU/4K 限制）
- 对应/证据：`LDR-01`/`LDR-02`/`ARC-05`/`ARC-06`；`docs/api.md` 已知限制、`docs/architecture.md` 7.6 明确共享地址空间/TOCTOU/4 KiB 宿主页 `madvise` 分支限制，恶意 guest 隔离需独立进程/容器；`memory` suite 19/19 覆盖防误伤边界。
