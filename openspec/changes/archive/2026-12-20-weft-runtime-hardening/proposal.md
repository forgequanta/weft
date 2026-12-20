# Proposal

## Why

`weft-generic-nbl` 已完成功能实现，但四轮交叉审查在 `docs/review-findings.md` 中记录了 74 项问题：部分路径可导致堆破坏、UAF、ABBA 死锁、宿主内存/信号破坏或静默 ABI 错误，且构建/测试/打包存在“缺引擎仍全绿”、弱断言和未接入策略模块等假契约。该 change 必须在归档和对外发布前一次性收敛这些已知风险，否则后续功能开发只会继续叠加不可靠基础。

## What Changes

- **BREAKING**：把公开上下文语义收敛为进程级单例引用计数句柄：`weft_load` 重复调用只增加引用，配置不一致返回冲突；删除多 `weft_ctx` 独立命名空间/跨 ctx resolver 搜索与 tombstone/live-slot 表，统一错误存储为线程局部固定槽。
- **BREAKING**：为 `weft_config`/`weft_engine_config` 增加 ABI 版本/结构尺寸握手，集中 `libweft` → `libweft-engine` 绑定并做版本校验。
- 建立统一生命周期与锁模型：定义全局锁顺序；禁止持锁调用引擎/guest/用户回调；活动 guest 调用、回调与信号转发引用引擎生命周期，仍有活动调用时 `weft_unload` 返回 `WEFT_ERR_BUSY` 或按明确协议等待；修复线程 TLS `x64emu_t` 跨卸载/重载悬垂与线程退出清理。
- 修复 host bridge 生命周期：callback registry/engine hook 不再 ABBA 死锁；state/entry 引用计数或 epoch 延迟回收；`unregister`/`dlclose`/`unload` 精确失效；修复跨 ctx 泄漏、`foreach`/prune UAF、callback x87 失败返回、`VAARGS` 策略注册/执行不一致。
- 统一调用 ABI 与帧访问：保留 NBL 风格公开签名语法并解析为结构化类型 IR；删除直接按签名字符串查 box64 wrapper 表的 fallback，hostfunc bridge 强制使用通用 dispatcher 或显式安全白名单；host→guest `A` 与不支持的静态变参明确返回 `WEFT_ERR_UNSUPPORTED`；统一 guest frame reader/writer、整数归一化、va_list 边界与 `mem_ops` 使用。
- 引擎管理每线程 guest 栈与调用帧：删除 stub 每次分配/清零 64 KiB 堆栈、固定 4096 字节 `process_vm_readv` 复制和 `process_vm_readv` 失败回退；引擎直接导出 x87 返回并删除宿主堆生成 x86 thunk；补全重入保存/恢复（段寄存器、TLS、延迟信号状态）。
- 修复内存与信号边界：`madvise`/`posix_madvise` 纳入 guest 内存允许区校验；`brk` 按页保护；`host_dispatch_signal=1` 保存并链式调用宿主 handler、向 `SA_SIGINFO` 传递合法 ucontext；保存并恢复所有被 guest 修改的宿主信号 handler；信号快路径无锁、无全局分配、不 `dlopen`，错误路径不做 async-signal-unsafe 锁操作。
- 让 loader 策略成为唯一真实路径：明确并落实 `library_paths` 隔离与 wrapped/emulated 决策，删除死代码 `dl_lifecycle.c` 与 `policy.c` 中未接入生产路径的分支，仅保留真实加载调用的单一策略逻辑，不再宣称未实现的强制策略配置；修复 IFUNC eager fixup（搜索路径、同名、上限、跨页、保护树与锁内执行 guest resolver）、resolver 硬错误传播、UNKNOWN+hostdata 误套 bridge、sstrip/版本匹配边界。
- 统一 exit/atexit/TLS 清理并发模型：per-ELF cleanup 列表加锁、全局 cleanup gate、先线程 TLS cleanup 后关闭 DSO、明确 `PARK`/`RETURN_ERROR` 对 `_exit` 的语义；修复 fork/atfork 的锁重置、半更新状态与重复注册。
- 修复 x87 已知语义问题：`HAVE_LD80BITS` 下 `C87_PC` 精度控制、NaN quiet/signaling 约定；超大 guest 线程栈属性截断返回明确错误。
- 重建可审计的构建与验收：根 CMake 生成/依赖 `libweft-engine.so`；CTest 设置超时且缺引擎/`zig` 不得静默通过；修复弱断言（未解析 lazy 调用、vfork/clone 信号、exit 基线与内存诊断）；补真实端到端覆盖、超时/孤儿清理与临时路径规范；打包脚本精确校验 13 个引擎导出/内部符号/禁用依赖；增加 ASan/UBSan/TSan 或等价专项压力验证。
- 更新 `docs/architecture.md`、`docs/api.md`、`docs/testing.md`、`docs/exit.md`、`docs/packaging.md` 与 `docs/review-findings.md`，逐条记录 74 项发现的处理结论（修复/删除/明确不支持/延后）并保持文档与实现一致。

## Capabilities

### New Capabilities

- `weft-context-lifecycle`: 单例上下文/引用计数、锁顺序、活动调用 pin、卸载/重载、线程 TLS、fork/atfork 与清理生命周期。
- `weft-host-bridge-safety`: hostfunc/hostdata 注册表生命周期、callback bridge/tombstone 回收、符号解析优先级/错误传播与跨上下文安全。
- `weft-abi-integrity`: NBL 风格签名到结构化类型的解析、x86_64/宿主 ABI 编组、guest 调用帧与栈所有权、va_list/变参边界、x87 返回与重入状态。
- `weft-loader-policy`: 显式搜索路径隔离、wrapped/emulated 唯一策略、IFUNC/ELF 元数据/符号解析与 `dlclose` 生命周期。
- `weft-signal-memory-safety`: 宿主信号 handler 共存/转发/恢复、信号快路径安全、guest `mmap`/`madvise`/`brk` 内存边界。
- `weft-build-verification`: 根构建产物、CTest/端到端测试真实性、超时隔离、ASan/UBSan/TSan 验证与打包符号/依赖验收。

### Modified Capabilities

（无：当前仓库 `openspec/specs/` 尚无已归档主 spec；上述能力作为新 delta spec 建立。）

## Impact

- 影响 `include/weft_types.h`、`include/weft.h`、`include/weft_engine.h`、`src/api/**`、`src/runtime/**`、`src/abi/**`、`src/bridge/**`、`src/stub/**`、`src/loader/**`、`src/registry/**`、`src/signal/**`。
- 影响 `third_party/box64/libweft/weft_engine.c` 以及 box64 `weft` 分支中的信号、内存、线程、清理、librarian、ELF loader、x87 和 callback bridge 补丁。
- 影响 `CMakeLists.txt`、`cmake/WeftTests.cmake`、`packaging/verify_package.sh`、`weft.map`、`docs/**` 与 `tests/**`；需要新增回归/压力测试并修正既有弱断言。
- 公开 API 语义变化：单例上下文引用计数、配置冲突返回错误、`weft_config` ABI 版本字段、host→guest `A`/静态变参明确不支持、hostfunc bridge 不再使用不安全的 box64 wrapper fallback；无外部稳定二进制兼容性承诺，但在 `docs/api.md` 明确迁移说明。
- 依赖/构建：根 CMake 需要配置与构建 `third_party/box64` 的 `weft-engine` target；不引入新的运行时外部依赖，不需要 NBL/libbox64 二进制。
