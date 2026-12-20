# Design

## Context

参见 `proposal.md` 的 Why 与现有 `docs/review-findings.md`、`docs/architecture.md`、`docs/api.md`。当前 `weft-runtime-hardening`（根 commit `a34d35c`，box64 子模块 HEAD `f30ab73a3`）已修复大量真实缺陷，但为了满足自设的“卸载/注销后旧 stub、旧 callback 永久安全失败”承诺，实现包含：

- `src/api/signature_api.c` 的 16384 槽永久 thunk 池、RWX `mmap`、LoongArch `$r21` 手写机器码、`#error`、1024 个共享 signature closure 上限；
- `src/runtime/context.c` / `src/api/runtime_api.c` / `src/api/loader_api.c` 的 active pin/CAS、`WEFT_ERR_BUSY` 卸载协商、preflight reservation、commit/rollback/cancel、owner/token 快照、range 失效；
- box64 `libweft/weft_engine.c`、`wrappedlibdl.c`、`library.c`、`threads.c` 内的 9 个魔数 `WEFT_ENGINE_DI_*` 请求、retiring/quiesce 等待、卸载快照、测试延迟/OOM 注入；
- 两份手工同步的默认 wrapped 表/搜索目录、生产 `WEFT_TEST_*` 环境变量开关、32×512 字节 TLS 错误槽；
- 重复的私有请求结构体和弱符号+搜索 `dlopen("libweft-engine.so")` 回退。

约束：目标主平台 LoongArch64 + 16 KiB 宿主页；box64 以 MIT 子模块 fork 维护，不依赖 `libbox64.so`/NBL；公开 `libweft.so` 16 导出保持稳定；共享地址空间不是安全沙箱；x87 未覆盖的完整指令语义不作为本 change 目标。

## Goals / Non-Goals

**Goals:**

- 以“bridge 透明 + Linux 生命周期”为统一契约：合法使用下行为与无 bridge/标准动态加载一致；卸载/注销后旧指针失效属 UB；调用方负责生命周期顺序；合法并发下内部线程安全。
- 删除永久安全失败相关机制：trampoline 池、RWX、架构汇编、共享 closure 上限、永久 tombstone、旧指针安全零返回。
- 删除跨线程卸载窗口状态机：active pin/BUSY、reservation/commit/rollback/cancel、owner/token/range 快照、retiring/quiesce 等待、CALL_FIXUP 豁免。
- 保留真实必要修复：引用计数/`RTLD_NODELETE`/fini/TLS/atexit、符号解析、IFUNC、信号宿主共存、guest 内存边界、x87/long double 必要精度、线程 TLS 清理、cleanup 顺序。
- 修复确认缺陷：`dlclose` 失败不得提前永久失效有效调用桩；4 KiB 宿主页 `madvise` 校验与 16 KiB 等价或 fail-closed；移除生产 `WEFT_TEST_*`；引擎加载确定化；fork atfork 路径不依赖新堆分配。
- 减少 box64 补丁面积与私有协议复杂度，同步文档与测试契约。

**Non-Goals:**

- 不追求完整 x87 指令集语义/异常标志/transcendental/legacy raw 拷贝清理。
- 不实现恶意 guest 安全沙箱；不改变共享地址空间/TOCTOU 边界。
- 不把 box64 信号分发内部 `thread_get_emu` 锁等已知异步信号安全边界扩大为完全 async-signal-safe 保证；本 change 仅移除跨线程卸载 pin 并保持宿主 handler 透明，已知内部边界继续文档化。
- 不提供多上下文独立引擎；不承诺跨 unload/reload 的旧 `weft_ctx *` ABA token。
- 不要求任意并发 `dlopen`/`dlclose`/`weft_unload` 与调用重叠时仍安全或返回 BUSY；调用方须保证生命周期顺序。
- 不把生产测试故障注入做成公开 API。

## Decisions

### D1. 契约：Bridge 透明与 Linux 生命周期优先

- **决策**：
  - bridge/host stub 只做 ABI 适配，guest 经 bridge 调用与直接调用宿主函数的结果/错误/重入一致；
  - 函数指针、handle、`weft_ctx` 仅在目标有效期内有效；卸载/注销后再次使用是调用方 UB，可崩溃；不承诺检测、等待、安全失败或零值；
  - `weft_unregister_hostfunc` 立即移除注册/符号解析可见性；调用方保证注销时无在途/后续分发；旧指针失效 UB；
  - 保留合法并发下的内部线程安全：多线程调用 guest、注册/查询不同 hostfunc、加载不同库、引用计数、锁外回调等。
- **为什么**：与 Linux `dlclose`/函数指针语义一致，bridge 行为透明；删除自设强保证可移除大部分永久状态机与平台绑定。
- **备选**：保留永久 safe-fail（当前实现）复杂度高且非标准；仅做卸载后延迟优雅但保留永久 tombstone 仍引入生命周期语义，不采用。

### D2. 删除永久调用桩/回调机制

- **决策**：
  - `signature_api` 改为普通 libffi closure（per-stub closure，`user_data` 指向轻量记录或直接记录），CIF/类型树按签名内容缓存并引用计数，支持 LRU/动态，不设永久 1024/16384 上限；
  - 失效/最终关闭后在无在途合法调用前提下直接释放 closure、签名解析结果、类型树引用和记录；
  - 删除 `stub_slot` 永久 thunk、手写 LoongArch asm、`$r21`、RWX `mmap`、`#error` 和共享 signature closure 的永久上限；当前目标平台使用 libffi closure 验证 ABI，源码不再因架构专用 thunk 阻断其它宿主架构编译；
  - box64 callback bridge 删除永久 tombstone/重激活安全语义：注销时移除注册并释放/断开 callback 记录；bridge wrapper 可保留最小原子判空作为内部防御，但不作为 API 保证；
  - box64 `addAlternate` 无法删除只作为实现层映射残留记录。
- **为什么**：满足透明契约，恢复跨宿主架构可编译性，去除永久可执行内存与容量悬崖。
- **备选**：保留永久入口但改每桩 libffi closure（仍长期保留 closure 代码，容量有上限）；保留共享 closure + 每架构后端（复杂度高且非必要），不采用。

### D3. 生命周期与卸载状态机简化

- **决策**：
  - `context.c` 使用锁保护的引用计数/存活状态和简单原子 liveness，删除 `WEFT_CTX_ACTIVE_*` 打包 active 计数与 CAS pin；
  - 最后一次 `weft_unload` 在调用方静默前提下直接 teardown，不再 preflight/BUSY/等待 active；
  - `dlclose` 用单一 loader 生命周期锁串行化元数据与最终关闭；不再使用 reservation/commit/rollback/cancel/owner/token/snapshot/range；IFUNC fixup 放在 handle 发布前或失败走普通清理；
  - 关闭流程：限制本次目标的新解析入口 → guest fini/TLS/atexit/munmap → 确认成功后再释放/失效相关 stub 与 bridge 记录并清理状态；失败时保持 handle、库、正常解析可见性与既有调用桩有效（修复提前 tombstone bug）；
  - 删除 box64 侧 unload_reserved/retiring、dlclose_reserved/committing、rollback_reserved、snapshot token/range、`CALL_FIXUP` 追踪、跨线程 quiesce 等待与相关 `WEFT_ENGINE_DI_*`；
  - 保留：引用计数、`RTLD_NODELETE`/`RTLD_NOLOAD`/`RTLD_DEEPBIND`、GNU_UNIQUE、fini/TLS 顺序、稳定 dlopen_idx 防止 fini 重入 realloc、合法并发所需锁与锁外回调。
- **为什么**：跨线程卸载协商是为永久 safe-fail 与精确窗口而引入，大量 commit 是同状态机互相补洞；按顺序责任后可删除。
- **备选**：保留全局 quiesce 等待（仍增加状态机与死锁面）；deferred unmap（改变卸载语义/RSS，不默认采用）。

### D4. 私有引擎协议与加载路径

- **决策**：
  - 若仍需跨 `libweft`/`libweft-engine` 的内部控制请求，使用单一共享私有头定义类型化结构体/常量，或通过 `weft_engine_config`/版本化私有 vtable 注入；删除魔数 `dlinfo` 多路复用与重复结构体定义；
  - `libweft.so` 保持 16 个公开导出；`libweft-engine.so` 为内部实现库，采用显式导出白名单，允许私有接口演进，同步打包校验与文档；
  - 引擎加载改为确定性 `$ORIGIN`/`DT_NEEDED` RUNPATH 路径，删除 weak 符号加普通 `dlopen("libweft-engine.so")` 搜索回退，避免宿主 `LD_LIBRARY_PATH` 影响。
- **为什么**：类型安全、可扩展、失败确定，不为内部 13 导出牺牲接口质量。
- **备选**：继续魔数 `dlinfo`（无类型检查）；保持弱符号回退（受宿主环境影响），不采用。

### D5. 单例、错误存储、registry 与 fork 收敛

- **决策**：
  - `dl_api` 在单例下使用静态默认节点+单例节点，不维护 per-ctx 动态链表；保留合法并发所需锁；
  - 错误存储保留线程局部有界槽（全局+当前上下文等少量槽），删除 32×512 字节按任意指针 LRU；不为伪造/失效指针创建永久节点；
  - registry 保留锁/引用保护合法并发；删除针对注销与分发重叠的永久 epoch/延迟安全契约；注销/清理回收记录；bridge token/别名兼容维护所需最小状态；
  - fork：atfork 回调快照（含 proxy 与用户回调）使用预分配/不可变快照；prepare/parent/child 不调用 `malloc/free`；child 仅重置内部锁/状态；box64 guest `atforks` 数组（注册、库卸载移除、fork 遍历）使用统一锁/快照保护且不在持锁时调用 guest 回调；非静默多线程 fork 限制文档化；删除与 active/quiesce 耦合的 fork 等待。
- **为什么**：消除历史多上下文残留和 fork 分配器风险，保持合法使用正确。
- **备选**：保留 32 槽 TLS LRU（内存大、stale key 边界）；prepare 中 malloc（fork 风险），不采用。

### D6. Box64 适配与剩余缺陷

- **决策**：
  - 保留信号宿主 handler 保存/条件恢复/链式转发/合法 siginfo/ucontext，但并发 unload 与信号处理重叠按调用方顺序责任处理，不保留 active pin 要求；
  - 保留 x87 80-bit/long double/舍入/NaN 必要修复与 LA64 回退解释器；不扩展未覆盖 x87 语义；
  - 4 KiB 宿主页 `madvise` 改为与 16 KiB 逐 guest 页等价校验；若无法支持则显式 fail-closed，不保留弱路径；
  - 删除 7 处 `WEFT_TEST_*` getenv 生产开关，改编译期测试宏或内部测试注入；
  - 默认策略/搜索表由根 `policy.c` 生成共享头或由 Weft core 注入，消除 box64 双份表；
  - 保留线程 TLS generation/guard 栈/cleanup 顺序/GNU_UNIQUE/exit 策略；删除 retiring/quiesce 等待与测试延迟/OOM 注入；
  - 锁序断言改 debug-only 或扩展到引擎锁；box64 补丁按主题收敛并记录上游化候选。
- **为什么**：保留宿主进程嵌入所需的真实行为正确性，同时移除因卸载状态机与测试注入产生的多余补丁。

### D7. 测试、文档与验收调整

- **决策**：
  - 删除要求卸载/注销后旧指针安全失败/零值/不崩溃的断言；不测试 UB 作为契约；
  - 新增 bridge 透明性 E2E（标量/结构体/浮点/long double/重入/错误）、关闭失败保留有效桩（通过 mock engine 或故障夹具注入，不依赖生产环境变量）、unregister 解析可见性、合法并发、正常 reload/资源释放；
  - 消毒器更新：TSan 用 mock engine/纯 Weft 路径覆盖生命周期，不把 SKIP 计 PASS；
  - 文档拆分公开契约（api/exit）与内部设计/验收历史（architecture/acceptance）；`review-findings.md` 更新为新契约和 bug 状态；
  - 验收重跑干净构建、ctest、run_all suites/extras、真实库 smoke/soak、packaging、openspec validate。
- **为什么**：防止测试继续固化被废除的过度契约，并保证简化未降低真实正确性覆盖。

## Risks / Trade-offs

- [调用方不遵守生命周期顺序会在卸载/注销时崩溃] → 与 Linux 标准一致；文档与错误用法边界明确，测试只覆盖合法顺序；保留合法并发锁安全。
- [删除永久安全失败后宿主依赖旧 pointer 安全的代码可能回归] → 这是 BREAKING 行为；迁移文档明确旧指针失效 UB；如确有业务需要只能显式重新解析或该业务自建生命周期。
- [box64 `addAlternate` 无法删除导致映射残留] → 记录为实现层限制；不保留永久记录/安全失败语义，上下文卸载后残留映射不可合法调用。
- [LA64 dynarec x87 回退解释器性能下降] → 正确性优先；记录性能取舍，后续单独优化 x87 热路径（非本 change 目标）。
- [4 KiB 页 fail-closed 可能降低跨平台功能可用性] → 优先安全/正确；支持平台仍为 LoongArch64 16 KiB，4 KiB 后续可补齐完整校验。
- [简化 loader 后复杂并发误用崩溃] → 以 Linux 语义为准；保留 loader 锁与引用计数使合法并发安全；提供文档与测试边界。
- [删除大量代码可能丢失真实修复] → 分组改造，逐组跑既有真实 E2E/消毒器/真实库回归，保留必要行为断言；不把删除范围扩大到信号/内存/x87 正确性修复。

## Migration Plan

1. 先更新规格与公开文档（桥接透明、Linux 生命周期、UB 边界、unregister/卸载语义），提交契约变更；
2. 引入/更新测试契约：移除 UB 断言，新增 bridge 透明、关闭失败保留桩、合法并发、资源释放测试（红→绿）；
3. 删除根仓永久 trampoline/closure 池与 bridge tombstone，改用普通 libffi closure 与正常回收，修复跨架构编译；
4. 删除根仓 active pin/BUSY/preflight/reservation/rollback/cancel/snapshot/range，简化 context/loader/registry/dl_api/error/fork；
5. 收敛 box64：删除 retiring/quiesce/unload snapshot/DI 魔数/test env hooks，改确定性引擎加载，修 4 KiB madvise，去重策略表，保留信号/内存/x87/cleanup/TLS；
6. 更新打包导出白名单/文档/测试，运行全量干净构建、ctest、run_all、消毒器、真实库 smoke/soak、packaging 与 openspec validate；若某项简化回归真实库/消毒器，按根因回退该最小步骤而非恢复永久 safe-fail 状态机。

## Open Questions

无。所有影响规格、设计或任务拆分的决策已在本文与 specs 中确定；后续仅剩实现细节与性能调优。
