# Proposal

## Why

`weft-runtime-hardening` 修复了大量真实崩溃、UAF、死锁和 ABI 问题，但也引入了额外于 Linux 标准的行为承诺：卸载/注销后的旧 stub 和旧 callback 仍须永久安全失败。为支撑这一承诺，实现建立了永久 trampoline/RWX 池、永久 tombstone、活动调用 pin、卸载 BUSY 协商、reservation/commit/rollback/cancel、owner/token 快照与区间失效等复杂状态机，并把这些生命周期协议渗透进 box64 内部。

这些机制使实现绑死在 LoongArch64、产生永久可执行内存与容量上限、扩大 box64 补丁面，并仍在 `dlclose` 失败、4 KiB 页 `madvise`、fork/atfork、信号内部路径等位置留下缺陷。现在需要回归桥接透明与 Linux 生命周期模型，删除过度实现，同时保留既有真实正确性修复并修复剩余 bug。

## What Changes

- **BREAKING** 确立总原则：bridge 透明，加 bridge 的行为与没有 bridge 一致；函数指针、handle、`weft_ctx` 只在目标有效期内有效；卸载/注销后旧指针失效，再次使用属于 UB 可崩溃；只保留合法并发下的内部线程安全。
- 删除“旧 stub/旧 callback 永久安全失败”契约与实现：移除永久 trampoline 池、LoongArch `$r21` 手写 thunk、RWX 池、1024 共享 closure 上限、永久 tombstone/安全零返回；回到普通 libffi closure 与正常释放。
- `weft_unregister_hostfunc` 语义收敛为移除注册/符号解析可见性；旧指针立即失效，再调用属调用方 UB，不再要求继续可调用或安全返回。
- 删除活动调用 pin、在途调用等待、`WEFT_ERR_BUSY` 卸载协商、preflight/reservation/commit/rollback/cancel、owner/token/range 快照、retiring/quiesce 等待、`CALL_FIXUP` 豁免与 `DLCLOSE_RANGES` 等跨线程卸载窗口机制；最后一次 `weft_unload`/`weft_dlclose` 要求调用方已保证无并发使用，否则 UB。
- 保留标准生命周期语义：引用计数、`RTLD_NODELETE`/`RTLD_NOLOAD`/`RTLD_DEEPBIND`、guest fini/TLS/atexit 顺序、GNU_UNIQUE、契约内的合法并发内部线程安全、回调执行不持内部锁。
- 简化私有引擎协议：用共享私有头或版本化内部接口取代 `WEFT_ENGINE_DI_*` 魔数与重复结构体；公开 `libweft.so` 保持 16 导出，内部 `libweft-engine.so` 导出不再强求恰好 13 个；引擎加载改为确定性 `$ORIGIN` 路径。
- 单例化残留设施：`dl_api` 静态节点、错误 TLS 少量固定槽、context 状态简化、fork atfork 快照预分配、默认策略/搜索表单一来源。
- 清理 box64 生命周期补丁：删除卸载 quiesce/snapshot/owner/token/test 延迟与 OOM 注入等逻辑；保留信号宿主共存、guest 内存边界、x87/long double 必要精度修复、线程 TLS 清理和 cleanup 顺序等必要适配。x87 未覆盖的完整指令语义/异常标志/legacy raw 清理不作为本 change 目标。
- 修复剩余缺陷：`dlclose` 失败时不得提前永久失效仍有效 handle 的调用桩；4 KiB 宿主页 `madvise` 与 16 KiB 分支校验一致或 fail-closed；删除生产路径 `WEFT_TEST_*` 环境变量开关；确定化引擎加载；简化 fork/atfork 的堆操作与并发保护边界。
- 更新规格、文档、测试与验收：删除验证 UB 行为的旧断言，增加 bridge 透明性、合法并发、正常卸载/重载、unregister 解析可见性等测试；拆分公开契约与内部设计文档。

## Capabilities

### New Capabilities

无（全部复用现有 capability）。

### Modified Capabilities

- `weft-host-bridge`: 注销后旧指针语义改为失效/UB；移除“注销后仍可调用或安全失败”的要求。
- `weft-host-bridge-safety`: 确立 bridge 透明与 Linux 生命周期；简化 registry/callback 生命周期并发契约；取消永久旧指针安全承诺。
- `weft-context-lifecycle`: 移除活动调用 pin/BUSY 卸载协议与旧桩安全失效承诺；收敛清理顺序、fork、错误存储与生命周期顺序责任。
- `weft-loader-policy`: 简化 `dlclose` 调用桩归属/清理与回滚机制；明确最终关闭失败时仍有效 handle 的桩保持有效；并发顺序由调用方保证。
- `weft-loader`: 同步 wrapped/emulated 策略契约，移除已不存在的公开 `forced_wrapped`/`forced_emulated` 承诺，统一为单一策略路径与文档化默认表。
- `weft-signature-abi`: 宿主调用桩改为普通 libffi closure 正常回收，不再要求自研 LoongArch trampoline 或卸载后旧桩安全返回。
- `weft-runtime`: 上下文卸载场景改为调用方静默/顺序责任，旧句柄与旧调用桩失效属 UB。
- `weft-build-verification`: 调整 E2E/消毒器/打包/文档闭环契约以匹配桥接透明、合法并发测试和内部引擎导出策略。
- `weft-signal-memory-safety`: 调整并发卸载与信号处理边界；新增宿主页大小一致的 `madvise` 校验要求。

## Impact

- 根仓库：`src/api/**`、`src/loader/**`、`src/runtime/**`、`src/bridge/**`、`src/registry/**`、`src/abi/**`、`src/stub/**`、`include/weft_engine.h`、回归测试与文档。
- box64 子模块：`libweft/weft_engine.c`、`wrappedlibdl.c`、`library.c`、`librarian.c`、`threads.c`、`cleanup.c`、`wrappedlibc.c`、`box64context.c` 等生命周期相关补丁收敛；保留信号、内存、x87 必要适配。
- 公开 API 行为变化：卸载/注销后使用旧指针为 UB；内部引擎私有接口/导出可能调整；`libweft.so` 16 个公开导出保持不变。
- 测试与验收：移除旧 UB 行为断言，新增透明性与合法并发覆盖，重跑干净构建、消毒器、真实库 smoke/soak 与打包验收。
