# Weft 实现审查发现记录（最终闭环）

- 原始审查日期：2026-12-17
- 新契约复核回写：2026-12-20（按 `weft-runtime-simplification` 的 bridge 透明/Linux
  生命周期契约与当前实现复核；旧“卸载/注销后永久安全失败”承诺已删除）
- 范围：`src/**`、`include/**`、`third_party/box64/libweft/**`、box64 `weft` 分支补丁、
  测试与构建/打包脚本、文档。
- 来源：架构/实现主线审查；测试与验收审查；API 生命周期并发审查；引擎/加载器/退出/
  内存审查；ABI/签名/桩/桥接审查。
- 说明：全部 74 个编号条目都有明确最终处置（`已修复` / `已移除` / `明确不支持` /
  `延后` 及理由）与代码/测试/文档证据；不存在“待讨论”或“尚未处理”的发布条目，也不再
  保留旧永久安全失败/活动 pin/BUSY 卸载协商结论。`docs/testing.md`/`docs/acceptance.md`
  由任务 7.3/8 维护最终集成验收日志；本文件引用对应代码与回归入口。

## 最终状态统计

| 状态 | 数量 | 条目 |
| --- | --- | --- |
| 已修复 | 69 | 除下列 5 项外的全部发现（含 11 项设计建议中已采纳落地的 10 项） |
| 已移除 | 2 | `LIF-03`（旧活动 pin/BUSY 卸载协议按新契约删除，改为调用方顺序责任/UB）；`LIF-10`（旧永久 trampoline 池/共享 closure 上限方案删除，改为普通 per-stub libffi closure 正常回收） |
| 明确不支持 | 2 | `ABI-02`（host→guest 静态变参/`A` 桩显式 `WEFT_ERR_UNSUPPORTED`）；`DES-11`（不提供安全沙箱，仅防误伤边界并记录共享地址空间/TOCTOU 限制） |
| 延后 | 1 | `LIF-12`（核心 fork/atfork 快照、guest atfork 锁与无堆 atfork 路径已修复；任意非静默点跨模块完整一致快照保留为明确限制，需进程隔离或强制静默点协议） |

当前验证入口包括：`ctest --test-dir build --output-on-failure`、`tests/initial/run_all.sh`
（`--all` 含真实库/extras）、`tests/sanitizer/run_sanitizers.sh`、
`tests/spikes/run_root_build_smoke.sh build`、`packaging/verify_package.sh`；最新全量结果
与消毒器 SKIP 判定以 `docs/testing.md`/`docs/acceptance.md` 为准。

## 一、架构与契约

### ARC-01 全局单例引擎与多 `weft_ctx` 语义不匹配
- 状态：已修复
- 处置：收敛为单进程单例句柄/引用计数模型（不承诺多独立 ctx），配置深比较不一致返回
  冲突错误；统一日志 sink 所有权，resolver/dispatcher 不再跨 ctx 搜索；最后引用在静默
  前提下直接清理，旧指针失效属 UB。
- 代码/证据：`src/runtime/context.c`（`g_singleton_ctx`/`singleton_ctx_reset`/配置冲突）、
  `src/api/callback_api.c`、`src/runtime/log.c`；`unit_runtime_context`、`threads/`、
  `loader/`、`signals/`；`docs/api.md` 3.1、`docs/architecture.md` 7.1。

### ARC-02 公开 ABI 与引擎 ABI 均无版本/尺寸握手
- 状态：已修复
- 处置：`weft_config`/`weft_engine_config`/`weft_engine_memory_ops` 增加
  `struct_size`/`abi_version` 校验；新增共享私有协议头 `include/weft_engine_protocol.h`
  （`WEFT_ENGINE_PROTOCOL_VERSION=2`、类型化请求 header 校验）；引擎导出由显式允许列表
  校验（当前 14 项但不再作为固定数量 ABI），公开 `libweft.so` 保持 16 导出；同版本
  `$ORIGIN` 成对部署，不承诺混合构建兼容。
- 代码/证据：`include/weft_types.h`、`include/weft_engine.h`、
  `include/weft_engine_protocol.h`、`src/api/engine_bridge.c`、`src/runtime/context.c`；
  `unit_runtime_context`、`unit_api_engine_loading`、
  `unit_api_engine_protocol`、
  `tests/spikes/run_root_build_smoke.sh build`、`packaging/verify_package.sh`；
  `docs/api.md` 5、`docs/packaging.md`、`docs/architecture.md` 2.2/2.3。

### ARC-03 引擎符号解析在多个模块重复实现，且部分失败状态永久缓存
- 状态：已修复
- 处置：集中唯一 `src/api/engine_bridge.c`（确定性 `$ORIGIN` 路径、完整函数表校验、错误
  上下文、非成功不发布 resolved）；删除各模块弱符号+普通 `dlopen` 搜索回退与永久失败
  缓存（失败后后续 load 可重试）；已解析表进程期缓存。
- 代码/证据：`src/api/engine_bridge.c`、`src/api/engine_bridge.h`；
  `tests/unit/api/test_engine_loading.c`（含 `LD_LIBRARY_PATH` 污染隔离）、
  `unit_runtime_context`、`unit_api_method_stub`、`unit_loader_dl_api`、`signal_forward`、
  `root_build_smoke.sh build`；`docs/architecture.md` 2.3。

### ARC-04 `policy.c`、`dl_lifecycle.c` 及部分 runtime 策略模块未接入真实路径
- 状态：已修复（删除未接入能力并单源化）
- 处置：生产 `weft_dlopen`→`weft_loader_decide`→`weft_engine_config.library_policy`→
  box64 `NewLibrary` 唯一路径；删除未接入的 `src/loader/dl_lifecycle.*` 与无公开入口的
  强制/optional/fallback 分支；默认策略/搜索表改为根共享头
  `include/weft_default_policy_table.h` 单一来源；`runtime/memory.c`、
  `runtime/thread.c` 真实入口统一接线。
- 代码/证据：`src/loader/policy.c`、`src/api/loader_api.c`、
  `include/weft_default_policy_table.h`、`third_party/box64/src/box64context.c`、
  `src/runtime/memory.c`、`src/runtime/thread.c`；`unit_loader_policy`、
  `loader.direct_engine_policy`、`loader/`、`memory/`、`threads/`；
  `docs/architecture.md` 6.1、3.2。

### ARC-05 `library_paths` 不构成搜索路径隔离
- 状态：已修复
- 处置：显式 `library_paths` 为唯一非 RPATH/RUNPATH 搜索源，不追加默认/宿主目录；默认
  搜索仅在未配置时使用；真实 E2E 污染环境验证。
- 代码/证据：`third_party/box64/libweft/weft_engine.c::setup_library_paths`、
  `src/loader/dl_elf.c`、`src/api/loader_api.c`；`loader.explicit_paths_isolation`、
  `loader.env_not_searched`、`loader.default_env_not_searched`、
  `loader.blank_paths_use_default`；`unit_loader_policy`。

### ARC-06 `prefer_emulated=1` 全局硬编码且与策略默认不一致
- 状态：已修复
- 处置：移除全局 `prefer_emulated`/路径 `precise`/`essential_libs` 启发式，`NewLibrary`
  只调用策略 hook；默认表由共享头生成，75 项（含 `libxcb-render`/`libxcb-render-util`
  归 emulated 修正），无 hook 默认与 root policy 逐项一致。
- 代码/证据：`third_party/box64/src/box64context.c`、
  `third_party/box64/src/librarian/library.c`、`src/loader/policy.c`、
  `include/weft_default_policy_table.h`；`loader.direct_engine_policy`、
  `loader.runtime_category_libstdcxx`/`libgcc`、`unit_loader_policy`；
  `docs/architecture.md` 6.1。

### ARC-07 box64 fork 补丁面过大且嵌入式双语义散落
- 状态：已修复
- 处置：按新契约删除 box64 卸载状态机/预留/快照/魔数请求/生产测试环境变量开关与
  wrapped 生命周期冗余（大幅收敛子模块 diff）；保留信号/内存/x87/TLS/cleanup/atfork
  必要适配并集中在 `libweft/` 或显式 hook；`docs/architecture.md` 3.3 记录当前边界、
  删除机制、上游化候选与升级流程；`docs/architecture.md` 3.5 记录 `addAlternate` 残留。
- 证据：`docs/architecture.md` 3.1–3.5；`third_party/box64/libweft/weft_engine.c`、
  `third_party/box64/src/wrapped/wrappedlibdl.c`、`library.c`、`threads.c`、`cleanup.c`、
  `wrappedlibc.c`、`signals.c`；引擎导出允许列表校验与 root smoke；`loader`/`registry`/
  `signals`/`memory`/`fork`/`threads`/`exit` 套件；`docs/real-browserengine.md`。

### ARC-08 x87 `long double` 返回依赖宿主堆生成的 x86 thunk，且引擎忽略 `x87_ret`
- 状态：已修复
- 处置：删除宿主可执行堆 x86 thunk 与 r14/r15 约定；`weft_engine_call` 在 `DynaCall`
  返回后、恢复外层 emu 前从 x87 状态直接写 `regs->x87_ret`，成功/失败路径统一；调用桩
  使用普通 libffi closure，不含宿主机器码 trampoline。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/api/signature_api.c`、
  `include/weft_engine.h`、`src/stub/ffi_stub.c`；`unit_api_method_stub`、
  `unit_abi_layout`、`unit_bridge_callback`、`unit_bridge_callback_abi_consistency_43`、
  `unit_runtime_thread`；`docs/api.md` 4、`docs/architecture.md` 4.2/4.3。

### ARC-09 x86_64 打包/解包逻辑复制为四份并已产生行为分歧
- 状态：已修复
- 处置：抽取统一 frame/ABI 访问与归一化路径（`src/abi/frame.c`/`x64_pack.c`、
  `src/stub/va_pack.c`、`src/bridge/callback.c`/`vaargs.c` 共用规则），修复子字宽归一化、
  A-tail 边界与栈边界分歧。
- 代码/证据：`src/abi/frame.c`、`src/abi/x64_pack.c`、`src/abi/vaargs.c`、
  `src/stub/va_pack.c`、`src/bridge/callback.c`、`src/bridge/vaargs.c`；
  `unit_bridge_callback_abi_consistency_43`、`unit_abi_classify`、`unit_abi_vaargs`、
  `unit_stub_ffi_stub`、`tests/stress/abi/stress_large_stack_args`。

### ARC-10 每次宿主调用重建 libffi CIF，且创建闭包时持全局锁
- 状态：已修复
- 处置：保留有界 CIF/类型树缓存（64 项 LRU，key ≤16 KiB，锁外构建、锁内复核 generation
  发布、引用计数保护在途 CIF）；调用桩改为 per-stub 普通 libffi closure（不再使用共享
  closure 永久上限池），签名解析/closure 创建仍在 `g_api_lock` 外完成，锁内只做
  查表/状态复核/发布，失效时销毁未发布 closure。
- 代码/证据：`src/stub/ffi_stub.c`、`src/api/signature_api.c`、`src/bridge/vaargs.c`；
  `unit_stub_ffi_stub`、`unit_api_method_stub`、`unit_bridge_vaargs_policy`；
  `docs/architecture.md` 4.2/4.3。

### ARC-11 宿主 `va_list` 构造依赖 LoongArch 平坦 8 字节表示且无边界哨兵
- 状态：已修复（明确平台边界）
- 处置：LoongArch64 8-byte 槽布局由固定哨兵槽与边界校验保护；非 LoongArch64/布局不匹配/
  聚合体/`long double` 明确返回 `WEFT_ERR_UNSUPPORTED` 并写入文档。
- 代码/证据：`src/bridge/vaargs.c`、`src/abi/vaargs.c`；`unit_bridge_vaargs_policy`、
  `unit_abi_vaargs`、`callbacks.vaargs`；`docs/api.md` 3.4/4。

### ARC-12 符号注册/解析层存在多套契约
- 状态：已修复
- 处置：统一 registry/callback 公共注册契约（冲突检查、原子 `created`、别名/token 重定向、
  失败回滚 unregister_if_unbound）；单例模型删除跨 ctx 搜索；注销/clear 立即摘除并由
  读者引用计数保护并发快照（无永久 tombstone 语义）。
- 代码/证据：`src/registry/registry.c`、`src/api/callback_api.c`、`src/bridge/hostfunc.c`；
  `unit_registry_registry`、`unit_bridge_callback_lifecycle`、
  `callbacks.concurrent_registry`、`registry` suite；`docs/api.md` 3.4、
  `docs/architecture.md` 4.4/5。

## 二、生命周期、并发与信号

### LIF-01 callback 注册/注销与引擎符号解析 ABBA 死锁
- 状态：已修复
- 处置：固定锁序（state→engine/loader→module/registry），持有 `g_cb_lock` 时不再调用
  engine hook；resolver 路径读取受引用/状态校验保护的快照，hook 调用在解锁后进行并由
  generation 复核。
- 代码/证据：`src/api/callback_api.c`、`src/api/engine_bridge.c`、
  `third_party/box64/src/librarian/librarian.c`；`threads.callback_loader_lock_sync`、
  `tests/stress/callback/stress_bridge_contract`、`tests/stress/callback/stress_lifecycle`、
  `unit_bridge_callback_lifecycle`。

### LIF-02 callback state 与 registry entry 在卸载/并发分发时 UAF
- 状态：已修复
- 处置：state/entry 使用原子引用计数：注销/clear 立即从可见链表摘除并 drop owner 引用，
  并发读者持有引用时记录存活到其 release；`weft_callback_ctx_destroy` 先阻断新
  resolver/dispatch、等待在途 state 引用退出，再注销 bridge 并销毁 registry/state；回调/
  分发重叠注销属调用方顺序 UB，不再依赖永久 tombstone/延迟安全契约。
- 代码/证据：`src/registry/registry.c`、`src/api/callback_api.c`；
  `tests/stress/bridge/stress_registry_lifecycle`、`tests/stress/callback/stress_lifecycle`、
  `unit_bridge_callback_lifecycle`、`unit_registry_registry`；`docs/architecture.md` 5。

### LIF-03 在途 guest 调用未 pin 住 engine/ctx，最后一次 `weft_unload` 可直接释放运行中的引擎
- 状态：已移除（按 bridge 透明/Linux 生命周期契约删除旧 pin/BUSY 卸载协议）
- 处置：不再维护活动调用 pin、活动计数、在途等待或 `WEFT_ERR_BUSY` 卸载协商；最后一次
  `weft_unload` 以调用方保证静默（无并发 guest 调用/回调/信号处理）为前提直接清理。
  卸载与调用/回调/信号重叠、回调内重入最终 unload 属于调用方顺序错误（UB）；同线程清理
  重入被防御性拒绝为 `WEFT_ERR_BUSY`。内部保留 `UNLOADING` 状态拒绝新公开入口（非
  active pin）与合法并发锁安全；清理成功后旧句柄/旧桩失效 UB。
- 代码/证据：`src/runtime/context.c`（`WEFT_CTX_STATE_LIVE/UNLOADING`、
  `weft_runtime_ctx_pin` 仅 liveness）、`src/api/runtime_api.c`、`src/api/loader_api.c`；
  `unit_runtime_context`、`threads.active_call_then_unload`、
  `threads.slow_worker_quiesced_unload`、`threads.unload_commit_many_threads`；
  `docs/api.md` 0/3.1、`docs/architecture.md` 7.1/7.7。

### LIF-04 多线程/卸载后线程 TLS 残留已释放的 `x64emu_t`，重新 load 即 UAF
- 状态：已修复
- 处置：每个宿主线程 `x64emu_t` 绑定 context/generation，重载后旧 emu 自动销毁重建；
  owner 线程退出/cleanup 执行 `CallThreadCleanup` 并释放 emu/栈，存活线程节点保留并
  detach emu 防 stale ABA；线程注册表跨 unload/reload 与 fork child 裁剪无 UAF/泄漏。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、
  `third_party/box64/src/libtools/threads.c`、`src/runtime/thread.c`；
  `unit_runtime_thread`、`threads.mt_tls_cleanup_race`、
  `threads.dlopen_refcount_nodelete_tls`、`tests/stress/runtime/stress_threadpool_reload`；
  `docs/architecture.md` 7.3。

### LIF-05 信号转发接口非 async-signal-safe，且与卸载竞态/可自死锁
- 状态：已修复（Weft 转发层；box64 内部信号链边界保留）
- 处置：`weft_load` 预解析并缓存成功/失败（新 load 刷新），信号快路径只读原子缓存状态/
  函数表/TLS 错误槽，不取普通锁/不格式化/不分配/不 `dlopen`；错误路径纯 TLS 固定文本
  复制。按新契约删除活动 pin 与卸载等待：并发卸载与信号处理重叠属调用方 UB，上下文
  失效返回 `WEFT_SIGNAL_INVALID`。box64 内部 `thread_get_emu()` 锁/配置生命周期与
  TSan 边界继续记录，不宣称完整 async-signal-safe。
- 代码/证据：`src/signal/forward.c`、`src/runtime/error.c`、`src/loader/dl_api.c`；
  `signals` suite、`unit_signal_forward`、`tests/stress/signal/stress_signal_fastpath`、
  `stress_signal_lock_deadlock`、`stress_signal_unload_race`；`docs/api.md` 3.6、
  `docs/architecture.md` 3.4/7.4。

### LIF-06 `weft_unload` 持全局状态锁执行 guest fini/引擎清理，可重入死锁
- 状态：已修复
- 处置：状态锁内只做状态转移（置 `UNLOADING`）与所有权摘除；loader 关闭/guest fini/
  callback 清理/engine cleanup 在锁外执行；清理期间新公开入口按类型拒绝；回调内重入
  `weft_load` 被拒绝并写错误而不持锁自死锁。
- 代码/证据：`src/runtime/context.c`、`src/api/runtime_api.c`、`src/api/loader_api.c`；
  `threads.unload_fini_callback_reload`、`exit.reentrant`、
  `exit.multithread_cleanup_race`、`unit_runtime_context`。

### LIF-07 `weft_dlclose` 无条件使该上下文全部 method stub 失效
- 状态：已修复
- 处置：stub 记录 owner handle/三类 lookup 隔离；显式 handle 桩与伪句柄桩仅在对应 handle
  最终关闭**成功后**失效；`RTLD_DEFAULT` 全局桩在最终关闭成功时经 `FIND_OWNER` 迁移到
  新 owner/按保留标志保留/仅对真实卸载目标失效；非最终关闭、关闭无关库/共享依赖仍被
  引用不误伤其它有效桩；关闭失败保留既有桩。旧桩成功后失效 UB，不承诺安全返回。
- 代码/证据：`src/api/signature_api.c`、`src/api/loader_api.c`、`src/loader/dl_api.c`、
  `third_party/box64/src/wrapped/wrappedlibdl.c`；`loader.global_stub_shared_dependency`、
  `loader.global_hostfunc_pseudo`、`loader.unload_stub_lifetime`、
  `threads.target_unloading_isolation`、`threads.global_stub_unload_lifetime`、
  `unit_loader_dlclose`、`unit_api_method_stub`；`docs/api.md` 3.2/3.3。

### LIF-08 signature API 缺少 `weft_ctx_is_live` 校验
- 状态：已修复
- 处置：公开 `weft_method_stub`/`weft_dlsym_with_signature` 与内部 signature 入口统一
  校验 live/UNLOADING 状态；非 live/旧句柄返回错误且不解引用、不创建永久 state 节点；
  注销/卸载后的旧桩调用按新契约属调用方 UB。
- 代码/证据：`src/api/signature_api.c`、`src/api/loader_api.c`；
  `unit_api_method_stub`、`loader.unload_stub_lifetime`、`unit_runtime_context`。

### LIF-09 错误存储为任意/已卸载指针创建永久全局节点
- 状态：已修复
- 处置：错误槽改为每线程两个固定槽（全局/上下文），按 `ctx == NULL` 选择，不按任意指针
  建表或创建全局/任意节点；删除 32×512 LRU 与全局指针链表；伪造/已卸载指针只写 TLS 槽，
  内存不随调用增长；信号错误路径固定文本入口纯 TLS 有界复制。
- 代码/证据：`src/runtime/error.c`、`src/loader/dl_api.c`、`src/api/engine_bridge.c`；
  `unit_loader_dl_api.test_tls_error_semantics`、`unit_runtime_context`、`loader/`；
  `docs/architecture.md` 7.1。

### LIF-10 退役 signature stub 永久隔离导致内存/可执行页泄漏
- 状态：已移除（旧永久 trampoline 池/共享 closure 上限方案按新契约删除）
- 处置：不再保留 16384 槽永久 trampoline 池、RWX `mmap`、`$r21` 手写 thunk、1024 共享
  signature closure 上限或永久零返回槽。每个 stub 使用普通 per-stub libffi closure；
  失效/最终关闭后直接释放 closure、签名解析/类型树引用和记录；CIF/类型树有界缓存
  （64 项 LRU、key ≤16 KiB）按内容指纹共享并引用计数回收，不随 load/unload 累积。
  旧桩关闭成功后失效 UB，不承诺安全返回/不崩溃。
- 代码/证据：`src/api/signature_api.c`、`src/stub/ffi_stub.c`、`src/stub/weft_stub.h`；
  `unit_api_method_stub`、`unit_stub_ffi_stub`、`loader.unload_stub_lifetime`、
  `loader.wrapped_resource_cycle`、`unit_bridge_callback_abi_consistency_43`；
  `docs/api.md` 3.2/5、`docs/architecture.md` 4.3。

### LIF-11 live-slot 表会累积耗尽，retired ctx 永久泄漏
- 状态：已修复
- 处置：采用静态单例持久 handle（`g_singleton_ctx`）+ 原子状态/live 位；删除 4096
  live-slot 表与 retired ctx 链，重载复用地址并明确不提供永久 ABA token。
- 代码/证据：`src/runtime/context.c`；`unit_runtime_context`、
  `threads.mt_tls_cleanup_race`、`loader` reload 用例；`docs/api.md` 3.1。

### LIF-12 fork/atfork 子进程锁、回调和半更新状态问题
- 状态：延后（核心修复完成；任意非静默点跨模块完整一致快照保留为明确文档限制）
- 处置：root Weft fork registry 使用锁 + 不可变引用计数 snapshot，prepare/parent/child
  不 `malloc/free`（retired 引用延迟到后续 mutation 释放）；用户回调在无内部锁时执行，
  child 先复位全部内部锁/cleanup gate/atfork 状态再执行用户 child 回调；context/engine
  atfork 单次注册动态读取 active engine；guest `atfork` 表由 `mutex_tls` 锁保护
  `weft_atfork_add`/`remove_owner`/`detach_elf`，fork 遍历快照复制并在锁外执行 guest
  回调，child 安装独立可变表副本并直接丢弃可能撕裂/悬垂的继承旧表（不检查不释放）。
  保留限制：非静默多点 fork 不会自动静默全部 loader/callback/registry/engine 模块锁与
  guest 原生状态；其它线程正在 mutation/执行 guest 代码时 fork 仍可能得到不一致快照。
  彻底保证一致快照需要进程隔离或强制静默点协议，不在 API 内提供。
- 代码/证据：`src/runtime/fork.c`、`src/runtime/context.c`、
  `third_party/box64/src/tools/cleanup.c`、
  `third_party/box64/src/wrapped/wrappedlibc.c`（`weft_atfork_*`）、
  `third_party/box64/src/emu/x64int3.c`、`third_party/box64/src/librarian/library.c`；
  `unit_runtime_fork`（含 `test_preallocated_atfork_no_heap`、
  `test_concurrent_fork_atfork_registration`）、`fork.atfork_concurrent_register_unload_fork`、
  `fork.atfork_single_registration`、`tests/stress/exit/stress_fork_atexit_core.c`；
  `docs/architecture.md` 7.5。

### LIF-13 卸载顺序导致“库已关闭但旧 stub 仍 alive”窗口，ops user 过早释放
- 状态：已修复
- 处置：采用新关闭语义：最终关闭开始只关闭目标新解析/加载入口并设置 closing，不提前
  失效调用桩；engine `dlclose` 成功后才迁移/释放相关全局桩并失效显式 handle 桩，失败则
  恢复可见性并保留有效桩（同时避免“库已关闭但旧 stub 仍可用”窗口）。loader teardown 中
  `weft_dlapi_clear_ops` 先 quiesce 在途 ops hook 后释放/替换 ops；`loader_ctx_state`
  保持到 engine dlclose/guest fini 完成，签名 hook 不悬空。
- 代码/证据：`src/api/runtime_api.c`、`src/api/loader_api.c`、`src/api/signature_api.c`、
  `src/loader/dl_api.c`；`loader.unload_stub_lifetime`、`unit_loader_dlclose`
  （关闭失败保留有效桩/共享依赖不误清理）、`threads.target_unloading_isolation`、
  `tests/stress/loader/stress_old_stub`（合法 reload/资源释放，不测旧桩安全返回）；
  `docs/exit.md` 3.7。

### LIF-14 引擎 cleanup 释放 callback 记录时 bridge 仍可能可达
- 状态：已修复（按透明生命周期契约清理）
- 处置：teardown 顺序为 loader/guest fini（callback resolver/dispatcher 仍有效）→
  `weft_callback_ctx_destroy` 阻断新 resolver/dispatch、等待在途 state 引用退出、注销
  bridge 并销毁 registry/state/hooks → signature 清理；`weft_engine_cleanup` 在完成当前
  线程 cleanup/`closeAllDLOpened` 后 `free_callback_entries` 释放剩余 callback 记录。
  合法调用方在清理前静默；旧 bridge 指针清理后失效 UB，不再承诺安全失败或永久可达记录；
  `addAlternate` 映射由后续 FUP-04 稳定 callback 记录与 COW 快照修复解决（见第七节与
  `docs/architecture.md` 3.5），旧 bridge 指针直接调用仍属 UB 但不再悬垂。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/api/callback_api.c`、
  `src/api/runtime_api.c`；`threads.fini_tls_host_cb`、`threads.unload_fini_callback_reload`、
  `loader.unload_stub_lifetime`、`tests/stress/callback/stress_lifecycle`、
  `unit_bridge_callback_lifecycle`。

### LIF-15 `host_dispatch_signal=1` 绕过宿主 handler 且向 `SA_SIGINFO` 传 NULL ucontext
- 状态：已修复
- 处置：host_dispatch 模式同样保存/查询当前宿主 disposition；`EmitSignal`/chain_host
  统一传递合法 `siginfo_t`/`ucontext_t`（合成 host/guest ucontext 或在无 ucontext 场景
  安全处理），不直接 raise 绕开宿主 handler；公开 `weft_handle_signal` 未处理返回
  `WEFT_SIGNAL_UNHANDLED` 由调用方转发。
- 代码/证据：`third_party/box64/src/libtools/signals.c`、
  `third_party/box64/src/os/emit_signals_linux.c`、`src/signal/forward.c`；
  `signals.host_dispatch_live_handler`、`signals.host_sigsegv_chain`、
  `signals.emit_signal_siginfo_uc_{default,host_dispatch}`、
  `signals.host_dispatch_guest_crash_forward`、`unit_sig_sig`。

### LIF-16 guest 修改的异步信号 handler 在 unload 后被重置为 `SIG_DFL`
- 状态：已修复
- 处置：保存/恢复表扩展到 `MAX_SIGNAL+1` 原 disposition/最后写入，覆盖所有 guest 修改
  信号；卸载仅在当前内核 disposition 与 Weft 最后写入完全匹配时恢复宿主原 handler（条件
  恢复），不覆盖为 `SIG_DFL`；host_dispatch/嵌入模式边界由 seqlock 记录；fork child 复位
  `weft_embed_lock`。
- 代码/证据：`third_party/box64/src/libtools/signals.c`、
  `third_party/box64/src/box64context.c`；`signals.host_sigusr1_sigterm_preserved`、
  `signals.guest_async_handler_restored`、`signals.host_sigsegv_after_unload`、
  `signals.guest_siginfo_null_restored`、`unit_signal_forward`；
  `docs/architecture.md` 3.3/7.4。

### LIF-17 dl_api ops 拷贝后无生命周期 pin
- 状态：已修复
- 处置：单例固定 `g_default_node`/`g_singleton_node` + `active_ops` 计数/condvar quiesce：
  `set_ops/clear_ops/error_destroy` 阻断新 hook 拷贝并等待已拷贝 hook 退出后更新/清理；
  调用方可在返回后释放 `ops.user`；hook 不持全局 registry 锁执行；fork child 复位继承
  active/clearing 计数。该 quiesce 仅内部 hook 生命周期，不是上下文/库卸载协议。
- 代码/证据：`src/loader/dl_api.c`、`src/api/loader_api.c`、`src/api/signature_api.c`；
  `tests/stress/callback/stress_bridge_contract`、`unit_loader_dl_api`、
  `unit_api_method_stub`、`unit_runtime_fork`；`docs/architecture.md` 7.1。

### LIF-18 exit/atexit 清理并发、清理顺序与退出入口语义
- 状态：已修复
- 处置：per-ELF/context-wide/quick/每线程 cleanup 表统一 `cleanup_mutex`，锁内弹出、
  锁外回调；`CallAllCleanup` 进程级 gate 防重复/截断，同线程重入直接返回；回调前释放
  递归 lib-loader 锁；`_exit`/`_Exit` 三策略直接终止无清理；PARK/RETURN_ERROR 语义明确；
  atfork child 复位 cleanup 锁/gate；最终关闭前执行目标 ELF 的当前线程 TLS 析构并延迟
  unmap 处理 fini 中新注册析构。
- 代码/证据：`third_party/box64/src/tools/cleanup.c`、
  `third_party/box64/src/wrapped/wrappedlibc.c`、
  `third_party/box64/src/librarian/library.c`、
  `third_party/box64/libweft/weft_engine.c`；`exit/` 21 用例、
  `tests/stress/exit/stress_cleanup.c`、`stress_fork_atexit_core.c`、
  `stress_exit_cleanup`；`docs/exit.md`。

### LIF-19 callback 失败路径未清理 x87 返回状态
- 状态：已修复
- 处置：callback 内部失败/无 dispatcher 路径按签名返回类型区分 x87 返回类，压入零
  `ST(0)` 并维护 x87 栈；成功路径使用 `fpu_st_set_raw` 等精确设置；非 x87 MEMORY 聚合不
  误推 x87 栈。注销后旧 bridge 记录已释放，调用旧指针属 UB（不再提供旧桩安全失败保证）。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/bridge/callback.c`、
  `src/api/callback_api.c`、`include/weft_engine.h`；`unit_bridge_callback`、
  `unit_bridge_callback_lifecycle`、`unit_abi_layout`；`docs/api.md` 3.4。

### LIF-20 变参策略注册校验与运行时校验不一致
- 状态：已修复
- 处置：注册阶段按实际 dispatch 能力收紧 `WEFT_VAARGS_NULL_TERMINATED` 仅支持
  `vaargs_type='p'` 与 V 尾签名，其它类型/非法参数在注册阶段返回错误；运行时签名回调
  严格拒绝尾部 `V`；错误信息明确且负向测试覆盖。
- 代码/证据：`src/registry/registry.c`、`src/bridge/vaargs.c`、`src/abi/vaargs.c`；
  `callbacks.vaargs`、`unit_bridge_vaargs_policy`、`unit_registry_registry`；
  `docs/api.md` 2.3/3.4。

### LIF-21 fork 拥有者/worker 计数与错误归属在跨 ctx 分发时不一致
- 状态：已修复
- 处置：单例模型只允许当前唯一 ctx/dispatcher 归属，删除跨 ctx 搜索；fork worker 计数、
  generation 与错误槽按当前线程/当前 generation 归属；旧活动 pin 删除后仅保留简单
  liveness/worker 统计与 fork child 复位。
- 代码/证据：`src/runtime/context.c`、`src/runtime/fork.c`、
  `src/api/callback_api.c`、`src/runtime/error.c`；`unit_runtime_context`、
  `unit_runtime_fork`、`threads.callback_loader_lock_sync`、
  `tests/stress/exit/stress_fork_atexit_core.c`。

## 三、加载器、策略与内存

### LDR-01 guest `madvise`/`posix_madvise` 可绕过内存边界直接作用于宿主映射
- 状态：已修复（4 KiB 与 16 KiB 宿主页统一逐 guest 页校验，不支持页大小 fail-closed）
- 处置：`weft_guest_madvise` 对所有 advice/支持宿主页大小执行同一套逐 guest 4 KiB 页
  两阶段校验（owned/逻辑保护、非 ELF/file、私有匿名可写或共享 guest）；宿主私有/共享/
  堆栈/libc/ELF/`MEM_*` 拒绝且不修改；私有页清零、共享页保留内容、非 DONTNEED 校验后
  调用 host `madvise`；非法/非 power-of-two/非 guest 页倍数宿主页明确 `EINVAL`，删除
  4 KiB 直接 host `madvise` 的弱路径；参数边界明确。
- 代码/证据：`third_party/box64/src/wrapped/wrappedlibc.c`（`weft_guest_madvise`）、
  `src/runtime/memory.c`；`memory.madvise_host_*`、`memory.madvise_guest_allowed`、
  `memory.madvise_guest_edges`、`unit_runtime_memory`（`test_madvise_4k_branch`）；
  `docs/api.md` 6、`docs/architecture.md` 7.6。

### LDR-02 `brk` 1 GiB arena 一次映射为 RW，无 guard/按 brk 调整保护
- 状态：已修复
- 处置：brk arena 以 `PROT_NONE` 预留并按宿主页随增长/收缩增量 RW/PROT_NONE；保护变更
  两阶段失败回滚，跳过重映射/栈/ELF 页；越界访问触发受控 SIGSEGV。
- 代码/证据：`third_party/box64/src/custommem.c`、`src/runtime/memory.c`；
  `memory.brk_oob_*`、`memory.brk_shrink_guard_*`、`memory.brk_fixed_remap_shrink`、
  `unit_runtime_memory`；`docs/architecture.md` 7.6。

### LDR-03 IFUNC eager fixup 多处正确性问题
- 状态：已修复
- 处置：相对 soname 走搜索路径解析；IFUNC 图按 `(base,name/resolver)` 去重、支持跨 DSO
  同名与动态容量（上限 `link_map=4096`/IFUNC `65536`）；跨页 GOT 写经受控 `memory_ops`；
  resolver 在 loader 锁外执行并支持登记/回调重入；失败走普通 engine dlclose 回滚；超限
  报错不静默截断。
- 代码/证据：`src/api/loader_api.c`、`src/loader/dl_elf.c`、
  `third_party/box64/src/custommem.c`；`loader.ifunc_relative_soname_*`、
  `loader.ifunc_same_name`、`loader.ifunc_many_over_64`、`loader.ifunc_chain_over_32`、
  `loader.ifunc_cross_page`、`loader.ifunc_resolver_reentry`、
  `loader.ifunc_rollback_failure`、`unit_loader_policy`。

### LDR-04 resolver 硬错误被吞、UNKNOWN+hostdata 可能误套 bridge
- 状态：已修复
- 处置：resolver lookup 区分 `WEFT_ERR_NOT_FOUND` 与硬错误，硬错误立即终止重定位并保留
  symbol/requester/reason；仅明确 FUNC/确认 bridge 应用宿主函数 bridge，UNKNOWN/DATA
  返回原始地址；hostdata 当函数解析返回冲突；请求方缺失诊断完整。
- 代码/证据：`third_party/box64/src/librarian/librarian.c`、
  `third_party/box64/src/elfs/elfloader.c`、`libweft/weft_engine.c`；
  `registry.hard_resolver_error.{interp,dynarec}`、`loader.env_not_searched`、
  `unit_loader_policy`；`docs/architecture.md` 5/6.1。

### LDR-05 ELF 元数据解析依赖节头，sstrip 后静默失效
- 状态：已修复
- 处置：bind-now/IFUNC/版本/依赖图分析以 ELF64 program header + `PT_DYNAMIC` 为主路径，
  无节头 sstrip 库仍可解析；畸形/越界/循环/超限返回负错误不静默成功。
- 代码/证据：`src/loader/dl_elf.c`；`loader.elf_sstrip`、`loader.elf_graph`、
  `loader.ifunc_default_search`；`docs/architecture.md` 6.1。

### LDR-06 `find_library` 版本 token 与 `$ORIGIN` 匹配边界
- 状态：已修复
- 处置：版本 token 严格匹配 `.so(\.digits)*`，拒绝 `.bad`/`.x`/bare name；
  `$ORIGIN`/`${ORIGIN}` 仅 origin 非空时展开，相对/绝对/symlink/soname 搜索边界测试覆盖。
- 代码/证据：`src/loader/policy.c`、`src/loader/dl_elf.c`；
  `loader.explicit_paths_origin_rpath`、`loader.explicit_paths_overlong*`、
  `loader.direct_engine_policy`、`unit_loader_policy`。

### LDR-07 `HAVE_LD80BITS` 路径丢失 x87 精度控制（PC=24/53）
- 状态：已修复
- 处置：`HAVE_LD80BITS` 分支按 `C87_PC` 24/53/64 位 significand 等价值舍入/编码，与非
  LD80 分支一致；文档边界明确（完整 x87 异常/transcendental 等属已知非目标）。
- 代码/证据：`third_party/box64/src/emu/x87emu_private.c`、`src/abi/layout.c`；
  `unit_abi_layout`、`unit_abi_classify`；`docs/api.md` 4、`docs/architecture.md` 3.5/4.1。

### LDR-08 x87 非 LD80 路径 NaN/异常细节不完整
- 状态：已修复
- 处置：`fpu_ld80_encode`/`fpu_st_set_ld_exact`/binary128↔x87 对称保留
  quiet/signaling/payload 位并折叠 sticky payload；NaN/Inf/-0/舍入测试覆盖；平台缺失
  ld80 与 `HAVE_LD80BITS` 规范化边界保留文档。
- 代码/证据：`third_party/box64/src/emu/x87emu_private.c`、`src/abi/layout.c`；
  `unit_abi_layout`、`unit_abi_classify`、`unit_bridge_callback`；`docs/api.md` 4。

### LDR-09 `my_pthread_create` 对超大 guest 栈属性截断
- 状态：已修复（32 位 guest 运行时仅编译级边界）
- 处置：guest 线程栈统一上限 1 GiB，`pthread_attr_setstacksize/setstack`、
  `my_pthread_create`、`my_prepare_thread` 等转换前校验，超限 `EINVAL` 不创建/不残留
  记录；失败创建回滚释放自有栈并保留异常回滚测试；`BOX32=ON` 32 位路径同步校验但仓库
  无 32 位 guest fixture/suite 运行时机制，仅编译级+代码路径校验。
- 代码/证据：`third_party/box64/src/libtools/threads.c`、`threads32.c`、
  `src/runtime/thread.c`；`threads.failed_create_rollback`、
  `threads.failed_create_guarded_rollback`、`threads.stack_attr_boundary`、
  `threads.huge_stack_attr`、`unit_runtime_thread`；`docs/api.md` 7、
  `docs/architecture.md` 7.3。

## 四、ABI、签名、桩与桥接

### ABI-01 NBL 签名直接作为 box64 wrapper 名 fallback，字母语义完全不同
- 状态：已修复
- 处置：删除 NBL 签名直接查 box64 wrapper 表的不安全 fallback；公共 bridge 要求统一
  dispatcher，未知/不支持签名显式失败，不静默套用不同文法 wrapper；引擎无 dispatcher
  时仅显式白名单 `iFi`/`iFii`/`dFd`/`dFdd` 直接调用。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/api/signature_api.c`、
  `src/bridge/callback.c`、`src/api/callback_api.c`；`unit_api_method_stub`、
  `unit_bridge_callback`、`abi/`、`callbacks/`；`docs/architecture.md` 4.1/4.4。

### ABI-02 host→guest 桩的 `A`（va_list）未做布局转换，仅按裸指针传递
- 状态：明确不支持
- 处置/理由：host→guest `A` 布局转换与静态变参 `V` 不在公开 stub 能力内；
  `weft_method_stub`/`weft_dlsym_with_signature` 创建阶段明确拒绝静态 `V` 与任何 `A`
  参数并返回 `NULL`/`WEFT_ERR_UNSUPPORTED`，不再静默误传宿主 `va_list` 指针。结构化变参
  通过 `weft_register_hostfunc_with_vaargs_policy`/callback 方向支持。
- 代码/证据：`src/api/signature_api.c`、`src/abi/x64_pack.c`；
  `unit_api_method_stub`、`unit_stub_ffi_stub`；`docs/api.md` 3.2/3.4/4/7。

### ABI-03 A-tail 解码直接解引用 guest `va_list` 指针，绕过 `mem_ops` 与边界
- 状态：已修复
- 处置：A-tail 解码经 guest memory reader/`mem_ops` 与显式栈窗口边界校验，先复制并校验
  24 字节 `va_list` 结构及 `gp_offset/fp_offset`，所有槽读取受 guest 栈/overflow 区域
  边界约束；异常地址/越界返回错误不裸读宿主内存。
- 代码/证据：`src/abi/vaargs.c`、`src/bridge/vaargs.c`、`src/abi/frame.c`；
  `unit_abi_vaargs`、`unit_bridge_vaargs_policy`、`unit_bridge_callback_abi_consistency_43`、
  `stress.abi.large_stack_args`、`abi.seccomp_large_frame_8m`。

### ABI-04 宿主→guest 桩每次分配/清零 64 KiB 堆栈并持全局锁
- 状态：已修复
- 处置：新桩通过 `regs->stack_args/stack_args_len` 精确准备栈参数负载，由引擎校验并
  拷贝到 guarded per-thread guest 栈，不再每次 calloc/清零/free 64 KiB 宿主堆栈；ops
  获取使用 quiesce/原子引用而非持全局锁执行调用。
- 代码/证据：`include/weft_engine.h`、`src/api/signature_api.c`、
  `third_party/box64/libweft/weft_engine.c`；`unit_api_method_stub`、
  `tests/stress/abi/stress_large_stack_args`、`stress_abi_engine_reentrant`；
  `docs/architecture.md` 4.2/4.3。

### ABI-05 外部栈重定位固定复制 4096 字节，可越界读取/截断参数且 seccomp 回退不安全
- 状态：已修复
- 处置：调用方提供精确 `stack_args_len`，引擎校验 guest 栈范围并按实际长度复制，不再
  固定 4 KiB；外部 `rsp` 不在 guest 栈且无 `stack_args` 时拒绝，不在宿主栈执行；seccomp
  禁止 `process_vm_readv` 场景仍可完成大帧调用。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、`src/api/signature_api.c`；
  `abi.large_stack_args_9k`、`abi.large_stack_args_16k`、
  `abi.large_stack_frame_160k`、`abi.seccomp_large_frame_8m`、
  `stress.abi.large_stack_args`；`docs/architecture.md` 4.2。

### ABI-06 `bridge/vaargs.c` 的 `prepare_x64_frame` 固定要求/读取 4096 字节栈窗口
- 状态：已修复
- 处置：取消固定 4096 预读；frame/va_reader 使用 guest 栈 lo/hi 与 `mem_ops` 惰性按实际
  槽读取并做地址/长度溢出校验，页边界/保护页/所有参数在寄存器时仍成功。
- 代码/证据：`src/bridge/vaargs.c`、`src/abi/frame.c`、`src/abi/vaargs.c`；
  `unit_abi_vaargs`、`unit_bridge_vaargs_policy`、
  `tests/stress/stack/stress_engine_stack_bounds`、`abi.va_many`/`abi.va_mix`。

### ABI-07 `weft_abi_layout_desc` 对 union 零宽位域布局错误
- 状态：已修复
- 处置：零宽位域判断先于 union/struct size/align 更新，union 中零宽位域不贡献 size/align；
  补 union 位域布局/分类一致性测试。
- 代码/证据：`src/abi/layout.c`；`unit_abi_layout`、`unit_abi_classify`、
  `unit_bridge_callback_abi_consistency_43`。

### ABI-08 运行时签名解析接受尾部 `V`，与 4.4 路径不一致
- 状态：已修复
- 处置：统一使用严格运行时签名解析，callback/vaargs 路径拒绝尾部 `V` 静态变参签名并
  返回 `WEFT_ERR_SIGNATURE`，不再静默截断参数。
- 代码/证据：`src/bridge/callback.c`、`src/abi/vaargs.c`、`src/bridge/vaargs.c`；
  `unit_bridge_vaargs_policy`、`unit_bridge_callback`、`unit_abi_vaargs`。

### ABI-09 `weft_hostfunc_register*` 的 existed 检查与回滚 TOCTOU
- 状态：已修复
- 处置：registry 注册接口在同一写锁内原子返回 `created`；绑定失败只回滚本次真正创建且
  未发布的条目（`weft_registry_unregister_if_unbound`），不注销并发线程成功发布的同名
  条目。
- 代码/证据：`src/registry/registry.c`、`src/bridge/hostfunc.c`、
  `src/api/callback_api.c`；`tests/stress/callback/stress_bridge_contract`、
  `stress_callback_hostfunc_concurrent`、`callbacks.concurrent_registry`、
  `unit_registry_registry`。

### ABI-10 小整数高位归一化在不同解包路径不一致
- 状态：已修复
- 处置：统一 `WEFT_ABI_VALUE_INT` 子字宽整数归一化/符号扩展规则，经共享
  normalize/frame 路径在 callback、va_pack、x64_pack、stub 返回路径一致；跨路径一致性
  测试覆盖。
- 代码/证据：`src/abi/frame.c`、`src/abi/x64_pack.c`、`src/stub/va_pack.c`、
  `src/bridge/callback.c`；`unit_bridge_callback_abi_consistency_43`、
  `unit_abi_classify`、`unit_stub_ffi_stub`。

### ABI-11 `weft_engine_call` 重入保存/恢复不完整
- 状态：已修复
- 处置：扩展 saved emu 保存/恢复普通寄存器、x87/MMX/MXCSR、segs/segs_offs/segldt/seggdt、
  `tlsdata`（resize 安全处理与外部段基址迁移）、deferred_signal 状态/pending 队列、
  critical_section 与 context/generation 校验；嵌套调用返回外层状态一致。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`；
  `tests/stress/abi/stress_engine_reentrant`、`unit_runtime_thread`、`abi/`、
  `unit_bridge_callback`。

### ABI-12 引擎 callback wrapper 的 x87 返回值直接 `memcpy`，依赖宿主 `long double` 布局
- 状态：已修复
- 处置：callback x87 返回按 `HAVE_LD80BITS` 分支使用 `LD2localLD`/`fpu_st_set_raw` 等
  转换路径，不裸 `memcpy` 10 字节；成功/失败返回路径一致。
- 代码/证据：`third_party/box64/libweft/weft_engine.c`、
  `third_party/box64/src/emu/x87emu_private.c`；`unit_bridge_callback`、
  `unit_abi_layout`、`unit_runtime_thread`。

### ABI-13 公共 hostfunc 注册与 registry 的注销/回收语义不一致（别名/并发）
- 状态：已修复（按新契约删除旧永久占位/延迟安全语义）
- 处置：统一公共 API 与 registry 注册/别名/冲突/回滚语义，公共接口与 registry 共用
  校验；注销/clear 立即摘除并由 entry 原子引用保护并发读者，无永久占位表；别名共享
  bridge/token 重定向最小状态保留；删除跨 ctx 隐式 fallback。
- 代码/证据：`src/registry/registry.c`、`src/api/callback_api.c`、`src/bridge/hostfunc.c`；
  `unit_registry_registry`、`unit_bridge_callback_lifecycle`、
  `stress.bridge.registry_lifecycle`、`callbacks.concurrent_registry`；
  `docs/api.md` 3.4、`docs/architecture.md` 5。

## 五、构建、测试与验收

### TST-01 根 CMake 不会生成 `libweft-engine.so`
- 状态：已修复
- 处置：根 `CMakeLists.txt` 经 `cmake/WeftEngine.cmake` 的 ExternalProject 自动配置/构建
  box64 `weft-engine` 并输出 `build/libweft-engine.so`；`weft` 与 unit tests 显式依赖
  `weft-engine`；支持 `WEFT_PREBUILT_ENGINE`/`WEFT_SKIP_ENGINE_BUILD` 复用预编译产物；
  缺失子模块/编译失败非零失败并诊断。
- 代码/证据：`CMakeLists.txt`、`cmake/WeftEngine.cmake`、`cmake/WeftTests.cmake`、
  `tests/spikes/run_root_build_smoke.sh`；root smoke 校验公开 16 导出与内部允许列表；
  `docs/testing.md` 3.1、`docs/packaging.md`。

### TST-02 CTest 无超时，环境缺失时单元测试静默通过
- 状态：已修复（TSan 平台 SKIP 有独立说明）
- 处置：CTest 每测试设置 `TIMEOUT`/`SKIP_RETURN_CODE=77`；缺引擎/zig 打印可审计
  `[SKIP]` 并单列 skipped，不计 PASS；完整环境必须真实执行且 skipped=0；TSan 未插桩
  box64 引擎夹具改用 mock engine/纯 Weft 路径覆盖，平台冲突豁免显式 SKIP 不计 PASS。
- 代码/证据：`cmake/WeftTests.cmake`、`tests/sanitizer/run_sanitizers.sh`、
  `tests/sanitizer/**` mock harness；`docs/testing.md` 3.2/3.5/8。

### TST-03 多处弱断言/可能虚假通过
- 状态：已修复
- 处置：lazy unresolved、vfork/clone 崩溃、exit legacy 红证、memory 诊断、signals 重复
  断言等改为强断言/精确匹配；仅明确环境/工具链限制允许 `[SKIP]`；负向自检与 `--tamper`
  覆盖真实 suite；删除旧断言“卸载/注销后旧指针安全失败/零值/不崩溃”的用例。
- 代码/证据：`tests/initial/suites/registry/registry_runner.c`、
  `tests/initial/suites/fork/fork_runner.c`、
  `tests/initial/suites/exit_legacy/repro.sh`、`tests/initial/suites/memory/host_memory.c`、
  `tests/initial/suites/signals/host_runner.c`、`tests/initial/run_all.sh --self-check`；
  `registry.hard_resolver_error`、`fork`、`memory`、`signals` 等用例。

### TST-04 临时目录/文件硬编码与失败清理残留
- 状态：已修复
- 处置：unit/initial 测试统一遵循 `TMPDIR`/`mkdtemp` 受控临时根，并注册
  `atexit`/signal trap 清理；run_all 为每 suite 提供独立 TMPDIR 并在退出/失败/超时清理
  （legacy exit 红证日志例外明确）。
- 代码/证据：`tests/unit/runtime/test_context.c`、`test_memory.c`、
  `tests/unit/bridge/test_callback.c`、`tests/initial/run_all.sh`；`ctest`、
  `run_all.sh --all`；`docs/testing.md`。

### TST-05 测试运行器超时/进程组清理不一致
- 状态：已修复
- 处置：initial runner 增加 per-case `waitpid` 超时与进程组清理；`run_all.sh` 使用
  `setsid` + 进程组 kill、per-suite timeout、受控 TMPDIR，超时无孤儿进程。
- 代码/证据：`tests/initial/common.h`、各 `suites/*/run.sh`/runner、
  `tests/initial/run_all.sh`；`run_all.sh --self-check`/`--all`。

### TST-06 打包/符号验收脚本与文档契约不一致
- 状态：已修复
- 处置：`packaging/verify_package.sh` 精确校验公开 `libweft.so` 16 个逐项导出；内部
  `libweft-engine.so` 按显式允许列表校验必需符号/拒绝未授权导出（不按固定数量检查，
  当前列表含 14 接口 + 4 LOCAL glue）、拒绝其它 LOCAL/`my_*`/`my32_*`、检查
  `libbox64`/`libbox64-shared`/`libnbl`/`libpython3` 依赖与 RPATH/RUNPATH；负向 selftest
  覆盖；`weft.map` 公开 16 逐项白名单 + `local: *;`。
- 代码/证据：`packaging/verify_package.sh`、`weft.map`、
  `tests/packaging/verify_package_selftest.sh`；`docs/packaging.md`。

### TST-07 测试覆盖缺口（规格承诺但缺少真实端到端证据）
- 状态：已修复（按新透明性/合法性契约更新矩阵）
- 处置：新增/强化真实 E2E：bridge 透明性/ABI 一致性
  （`unit_bridge_callback_abi_consistency_43` 等）、`callbacks.vaargs`、
  `callbacks.concurrent_registry`、loader 关闭失败保留调用桩/共享依赖/无关库不误清理、
  `unregister` 解析可见性、hostile env（`LD_LIBRARY_PATH`/`LD_PRELOAD`/`BOX64_*`/
  `SDL_VIDEO_GL_DRIVER`）、真实 `libbrowserengine` smoke/soak dynarec=0/1、policy 75 项
  与 `libxcb-render*` emulated、dynarec=1 registry、4 KiB madvise 分支、并发 guest
  atfork 注册/卸载/fork、`--self-check`/`--tamper`；测试不再断言旧 UB 行为。
- 代码/证据：`tests/initial/suites/{callbacks,loader,registry,memory,fork,threads,exit,signals}/`、
  `tests/unit/{api,loader,bridge,registry,runtime}/`、`tests/real/`、
  `tests/initial/run_all.sh`；`docs/testing.md`、`docs/real-browserengine.md`。

### TST-08 文档/标准构建与实际产物不一致
- 状态：已修复
- 处置：文档同步根 CMake 自动构建引擎、16 公开导出 + 内部允许列表（非固定 13 契约）、
  `weft_engine_protocol.h` v2/成对部署/`$ORIGIN`、CTest timeout/SKIP77、共享默认策略表
  75 项与 `libxcb-render*` emulated、`ERROR_LEN` 512 边界、bridge 透明/Linux 生命周期/
  无永久安全失败/无 active pin/BUSY、`addAlternate` 残留、x87 已知限制与信号异步安全
  内部边界；删除过时强制策略承诺与旧状态机描述。
- 代码/证据：`docs/api.md`、`docs/architecture.md`、`docs/testing.md`、`docs/exit.md`、
  `docs/packaging.md`、`docs/real-browserengine.md`、`docs/review-findings.md`；
  `openspec validate --all --strict`、`git diff --check`（最终闭环由任务 8.3 复核）。

## 六、设计改进建议

### DES-01 用“小型不朽 handle + 可回收 payload”替代整块 ctx 保留占用
- 状态：已修复（采纳静态单例持久 handle + 简单 liveness 方案）
- 对应/证据：`ARC-01`/`LIF-03`/`LIF-08`/`LIF-09`/`LIF-11`；
  `src/runtime/context.c::g_singleton_ctx` 原子 LIVE/UNLOADING 状态，无 retired 链、
  无活动 pin/BUSY 协商；`docs/api.md` 3.1、`unit_runtime_context`、
  `threads.mt_tls_cleanup_race`。

### DES-02 错误存储改为纯 TLS 固定槽，去掉全局 registry 节点
- 状态：已修复
- 对应/证据：`LIF-09`/`LIF-05`；`src/runtime/error.c` + `src/loader/dl_api.c` 每线程
  全局/上下文两个固定槽，固定文本入口纯 TLS 有界复制，不再为任意指针建全局节点；
  `docs/api.md` 1/3.6、`unit_loader_dl_api`、`stress_signal_fastpath`。

### DES-03 registry entry 使用引用计数保护读者并统一注销/clear 回收语义
- 状态：已修复（按新透明契约立即回收，无永久占位）
- 对应/证据：`LIF-02`/`LIF-10`/`ABI-13`；`src/registry/registry.c` entry 原子引用与
  立即摘除/drop owner、并发读者 release 时回收、`weft_registry_foreach` 安全遍历、
  `prune` 兼容 no-op；`tests/stress/bridge/stress_registry_lifecycle`、
  `stress_callback_lifecycle`、`unit_registry_registry`、`unit_bridge_callback_lifecycle`。

### DES-04 统一 guest frame 访问器与归一化规则
- 状态：已修复
- 对应/证据：`ARC-09`/`ABI-02`～`ABI-06`/`ABI-10`；`src/abi/frame.c`/`x64_pack.c`/
  `vaargs.c`/`src/stub/va_pack.c`/`src/bridge/vaargs.c` 共享归一化/边界规则
  （host→guest A 按 ABI-02 明确不支持）；`unit_bridge_callback_abi_consistency_43`、
  `unit_abi_classify`、`unit_abi_vaargs`、`stress_large_stack_args`。

### DES-05 引擎直接导出 x87 返回值，删除宿主堆机器码 thunk
- 状态：已修复
- 对应/证据：`ARC-08`/`ABI-12`/`LIF-19`；`third_party/box64/libweft/weft_engine.c`
  从 x87 状态写 `x87_ret`，`src/api/signature_api.c` 使用普通 libffi closure、不再生成
  宿主 x86 thunk；`unit_api_method_stub`、`unit_abi_layout`、`unit_bridge_callback`。

### DES-06 策略只保留一条真实执行路径
- 状态：已修复
- 对应/证据：`ARC-04`/`ARC-05`/`ARC-06`/`LDR-06`；`src/loader/policy.c` +
  `include/weft_default_policy_table.h` 共享默认表/搜索集 +
  `weft_engine_config.library_policy` hook + box64 `weft_default_library_policy` 引用
  同一共享头；`dl_lifecycle.*` 与强制/optional/unused fallback 已删除；
  `loader.explicit_paths_*`、`loader.default_env_not_searched`、
  `loader.direct_engine_policy`、`unit_loader_policy`。

### DES-07 明确单例引擎下的调用生命周期协议
- 状态：已修复（按 bridge 透明/Linux 生命周期重新定义，删除旧 pin/BUSY 协议）
- 对应/证据：`ARC-01`/`LIF-03`/`LIF-06`/`LIF-12`/`LIF-13`；`docs/api.md` 0/3.1、
  `docs/exit.md` 3.7、`docs/architecture.md` 7.1/7.7；单例引用计数 + 简单 liveness/
  UNLOADING 拒绝新入口、调用方静默/顺序责任、合法并发内部锁安全、锁外 teardown；
  `unit_runtime_context`、`threads.active_call_then_unload`、
  `threads.slow_worker_quiesced_unload`、`threads.unload_commit_many_threads`。

### DES-08 统一锁顺序并禁止持锁调用外部/guest 代码
- 状态：已修复
- 对应/证据：`LIF-01`/`LIF-06`/`LIF-12`/`LDR-03`/`ABI-09`；`src/runtime/context.c` 与
  `src/api/runtime_api.c` 调试锁序检查、`src/api/engine_bridge.c`、
  `src/api/loader_api.c`、`third_party/box64/libweft/weft_engine.c` 回调前释放
  op_lock/lib-loader 锁、`third_party/box64/src/tools/cleanup.c` 与
  `wrapped/wrappedlibc.c` guest atfork 表锁外回调；`threads.callback_loader_lock_sync`、
  `loader.ifunc_resolver_reentry`、`stress_bridge_contract`、
  `stress_callback_lifecycle`、`unit_signal_forward`。

### DES-09 box64 补丁按接口层收敛并建立升级回归
- 状态：已修复
- 对应/证据：`ARC-07`/`LDR-05`/`LDR-07`/`LDR-08`；`docs/architecture.md` 3.1–3.5
  记录当前补丁主题边界、保留适配、删除机制、上游化候选、`addAlternate` 残留与升级流程；
  `libweft/weft_engine.c` 配置/策略/内存/信号 hook、`include/weft_default_policy_table.h`、
  `tests/spikes/run_root_build_smoke.sh`、`loader`/`registry`/`signals`/`memory`/`fork`/
  `threads`/`exit` 套件。

### DES-10 公共与引擎 API 加 ABI 版本/能力协商
- 状态：已修复（公开 16 导出固定；内部引擎允许列表可演进）
- 对应/证据：`ARC-02`/`ARC-03`；`weft_config`/`weft_engine_config`/`weft_engine_memory_ops`
  `struct_size`+`abi_version` 校验，`include/weft_engine_protocol.h` v2 类型化 header，
  `src/api/engine_bridge.c` `$ORIGIN` 确定性加载，公开 `weft.map` 精确 16 导出，内部
  `libweft-engine.so` 由 `packaging/verify_package.sh` 显式允许列表校验；
  `tests/unit/api/test_engine_protocol.c`、`tests/unit/api/test_engine_loading.c`、
  `unit_runtime_context`、
  `tests/spikes/run_root_build_smoke.sh build`、`packaging/verify_package.sh`。

### DES-11 明确内存边界是“防误伤”而非安全沙箱
- 状态：明确不支持（安全沙箱/隔离为设计 Non-Goal；已按建议修复防误伤边界并明确
  共享地址空间/TOCTOU/宿主页大小限制）
- 对应/证据：`LDR-01`/`LDR-02`/`ARC-05`/`ARC-06`；`docs/api.md` 6/7、
  `docs/architecture.md` 7.6 明确共享地址空间/TOCTOU 与 madvise 4K/16K 统一校验/
  不支持页大小 fail-closed；恶意 guest 隔离需独立进程/容器；`memory` suite 与
  `unit_runtime_memory` 覆盖防误伤边界与 4K 分支。

## 七、后续修复（weft-runtime-followup-fixes）

### FUP-01 guest `pthread_once` 异常退出与 fork 活性
- 状态：已修复
- 处置：`threads.c`/`threads32.c` 改为 guest glibc 兼容 `0/1/2` 状态机 + futex 等待，
  每线程回调帧链支持嵌套；`pthread_exit`/取消 cleanup、guest `longjmp` 标记/恢复
  in-progress once、fork child atfork 复位已消失线程控制块；内部保存恢复 errno。
- 证据：`tests/initial/suites/pthread_once/`（并发慢回调、`pthread_exit`/cancel、
  guest `longjmp`（回调内及跨 `pthread_once` 调用帧）、嵌套、完成态、fork 中回调、
  fork 子进程已完成 once 不重跑、竞争 errno、errno）。

### FUP-02 宿主/guest errno 边界污染
- 状态：已修复
- 处置：每线程 guest errno 值 + host errno 边界帧栈 + callback guest errno 帧栈；
  stub/loader/engine call 保存恢复宿主 errno，callback dispatcher 切回宿主边界 errno
  并在返回时恢复外层 guest errno（回调宿主 errno 不污染外层宿主快照）；嵌套
  host→guest 从当前 guest errno 起步；`pthread_once` 等内部路径自行保存恢复 errno。
- 证据：`tests/initial/suites/errno/`（host roundtrip、guest callback、wrapper、
  `nested_host_guest_host_errno`、`nested_guest_errno_preserved`）与 `pthread_once`
  的 `errno`/`contention_errno` 用例。

### FUP-03 LA64 LBT/spill 信号帧不一致
- 状态：已修复
- 处置：`la64_mapping.h` 共享 spill/EFLAGS 合并宏；`la64_next`/`la64_next_invalid` 先写
  RSP/RIP/EFLAGS 并提供 spill 起止标签，`signals.c` 对窗口 PC 从宿主 `ucontext` 重建
  完整 guest 状态；`LinkNext` 返回后同步 RIP；`call_c`/`call_n` 完整 spill；C 侧偏移
  `static_assert`。
- 证据：`tests/spikes/check_la64_offsets.sh`（含真实头文件偏移编译校验与篡改偏移负向
  编译失败）、`dynarec_signal` suite（同步 EFLAGS/GPR 信号帧断言、异步 host-call 窗口
  哨兵寄存器与 DF 一致性压力）及构建期断言。

### FUP-04 callback 注销后重新注册 UAF 与 alternate 并发
- 状态：已修复
- 处置：callback record/bridge 稳定保留到 engine cleanup，invalidate 标记 inactive，
  同 host_entry+signature 重新注册复用稳定桥，不同签名冲突；`alternate.c` 使用写入
  串行化 + 原子不可变快照，读路径无锁，cleanAlternate 回收旧快照。
- 证据：`tests/unit/bridge/test_callback_lifecycle.c`、
  `tests/initial/suites/callback_reregister/` 与
  `tests/stress/bridge/stress_alternate_concurrent.c`。

### FUP-05 embedded guest exec 失败语义、环境隔离与 helper 部署
- 状态：已修复
- 处置：统一目标解析/预检（权限/ELF 架构/setuid 拒绝/多级 shebang 参数与环路/缺失/
  `/proc/self/exe`/PATH/直接依赖）；`posix_spawn*` 配置/状态握手同步错误并回收失败
  子进程；私有 memfd 协议传递配置与 guest argv/envp/argv0，helper 最小环境启动且
  guest environ 精确；`weft_exec_helper_path` 绝对路径 fail-closed；`weft-exec` 仅
  `$ORIGIN` `DT_RPATH`（拒绝 RUNPATH）；`weft_engine_exec_main` 使用真实内核 auxv、
  显式 guest envp、一次性原子入口、失败释放 emu/context/guest allocator/env files 并
  回滚全局状态、传递信号/栈配置、跳过嵌入式 `atexit(endBox64)`；嵌入式跳过 tcmalloc
  重执行分支；打包验收 `weft-exec` ELF/NEEDED/DT_RPATH/payload 与缺失产物拒绝。
- 证据：`tests/initial/suites/guest_exec/`（精确 environ、helper 缺失/symlink 失效、
  LD_LIBRARY_PATH 劫持、退出码/cleanup、加载失败 126/127、多级/环路/缺失 shebang、
  E2BIG、FD_CLOEXEC、/proc/self/exe in helper、exec_main 回滚与双初始化拒绝）、
  `packaging/verify_package.sh` 与 `tests/packaging/verify_package_selftest.sh`。

### FUP-06 文档/打包计数漂移
- 状态：已修复
- 处置：文档与脚本同步为 14 个引擎显式接口、12 个 payload 文件、`weft-exec` 部署与
  guest exec 语义；移除旧“宿主 re-exec 返回 126/无 x86 CLI”描述。
- 证据：`openspec validate --all --strict`、`docs/packaging.md`/`api.md`/`architecture.md`、
  `packaging/Weft-NOTICE.txt`。
