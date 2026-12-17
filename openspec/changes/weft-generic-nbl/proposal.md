# Proposal

## Why

LoongArch 应用（如 Electron/Node 宿主）需要在不修改应用架构的前提下，于同一进程内加载并调用闭源 x86_64 共享库（如百度网盘 `libbrowserengine-x86_64.so`）。龙芯 NBL 0.8.53 试用版存在许可证禁止二进制再分发、Loongnix 25/glibc 2.43 兼容、`my_exit` 清理竞态和 dynarec 崩溃等问题。我们基于 MIT 许可的 box64 源码独立实现通用 NBL 替代品 Weft，既解决上述问题，也支持任意 C 函数签名、结构体/位域、回调、变参、多线程、信号和 dlopen 语义。

box64 上游已提供 `LIBBOX64` 嵌入式共享库能力，但它面向 Python/PyTorch 扩展，只支持标量调用和固定回调签名，不能直接满足通用 C ABI 与 NBL 功能语义；Weft 应复用其 box64 源码与 ELF/翻译器能力，但**不依赖 `libbox64.so`**，而是在其上实现独立的原生 `weft_*` API 与引擎层。

## What Changes

- 建立 `weft` 仓库结构、构建系统与 `third_party/box64` git submodule，固定 box64 fork commit；在 box64 fork 中增加独立 `weft-engine` 共享库 target（不链接/不依赖 `libbox64.so`，不编译 Python 专属集成代码）。
- 交付动态库 `libweft.so`（公开 `weft_*` C API）与 `libweft-engine.so`（内部 `weft_engine_*` 引擎 API，隐藏符号 + version script）。
- 原生 `weft_*` API：`weft_load/unload`（引用计数）、`weft_dlopen/dlclose/dlsym/dlinfo/dlerror`、`weft_dlsym_with_signature`、`weft_method_stub`、`weft_register_hostfunc*`、`weft_register_hostdata`、`weft_unregister_hostfunc`、信号/退出配置等；语义参考 NBL，但采用显式 `weft_ctx *`、配置结构与错误码。
- 实现签名解析与类型布局（`v B b S s I i L l p f d D H{} U{} V A` 及数组/嵌套），实现 x86_64 SysV 与宿主 LoongArch64 两侧 ABI 编组；宿主侧优先使用 libffi closure（LoongArch64 已确认 `FFI_CLOSURES=1`），必要时实现回退 trampoline。
- 实现宿主↔guest 双向回调：用 box64 `AddBridge + addAlternate` 将宿主函数指针映射为 guest 可调用入口，libffi `ffi_call` 调用宿主函数；支持任意签名、结构体/浮点/指针返回、重入、多线程、NULL 结尾变参和运行时签名回调。
- 实现 hostfunc/hostdata 线程安全注册表，并接入 box64 ELF 符号解析优先级：guest 已加载库 → hostfunc 注册表 → wrapped native 库 → emulated x86 库 → 明确报错。
- 实现生命周期策略：`exit/_exit/_Exit` 默认遵循 Linux 语义（`exit` 执行 guest atexit/stdio 清理后终止进程，`_exit` 直接 `exit_group`，不做 `endBox64()` 全局销毁），保留显式调试策略；按 box64 最大能力支持 fork/vfork/clone、TLS、dlclose 引用计数与 `RTLD_NODELETE`；信号默认不无条件覆盖宿主处理器（保存并回退原有处理器），支持宿主转发与 crashpad 共存。
- **采用 TDD 开发流程**：每个行为先写可失败测试（红）再实现（绿）后重构；`tasks.md` 按 DAG 组织，测试契约任务先于实现任务，无文件冲突的独立工作流可并行交给 subagent 执行。
- 建立 `tests/initial/` 测试套件（zig 0.17.1 编 x86_64 guest，LoongArch gcc 编宿主 runner，逐 case fork 隔离），覆盖加载/调用、x86 指令/ISA、ABI/结构体/变参、双向回调、线程、信号、fork、exit 回归（先证明原始 `my_exit` 崩溃，再验证修复）、dlclose/加载器和负向路径。
- 为现有 `nbl-bridge` 迁移预留：生成器 `gen_shim.py` 保持不变，阶段 5 将 `nbl_runtime.c` 底层从 NBL 换为 Weft API；可选提供独立 `libweft-nbl-compat.so` 适配层，但不污染主 API。

## Capabilities

### New Capabilities

- `weft-runtime`: Weft 引擎配置、上下文/生命周期、动态库产物与符号可见性、退出策略、线程/TLS、fork/zygote、信号协同、内存边界与错误/日志诊断。
- `weft-loader`: x86_64 ELF 共享库加载/卸载、`dlopen/dlsym/dlclose/dlinfo/dlerror`、RPATH/RUNPATH、TLS/IFUNC/weak/version、wrapped/emulated 库策略与注册符号解析优先级。
- `weft-signature-abi`: 签名语法解析、类型布局（结构体/联合体/位域/数组/嵌套/`long double`/`va_list`/变参）、x86_64 SysV ABI 分类与调用桩生成、缓存与生命周期。
- `weft-host-bridge`: hostfunc/hostdata 注册表、按名字符号回退、任意签名双向回调、重入/多线程、变参策略（NULL 结尾与运行时签名回调）和安全注销。

### Modified Capabilities

（无：当前仓库尚无既有 specs。）

## Impact

- 新增仓库结构：`include/weft.h`、`src/{api,sig,stub,registry,signal,runtime}/`、`third_party/box64`（submodule）、`tests/initial/`、`tools/`、`packaging/`。
- 依赖：box64 fork（MIT，固定 commit）、libffi（LoongArch64 closure）、Loongnix 25 / gcc 14 / glibc 2.43、zig 0.17.1（仅测试构建 x86_64 guest）。
- 产物：`libweft.so`、`libweft-engine.so`、`include/weft.h`、测试可执行与 runner。
- 与现有工程：`loong-apps/scripts/baidunetdisk-8.11.2/nbl-bridge` 的生成器与打包脚本可复用，`nbl_runtime.c` 后续切换到 Weft API；不复制、不链接、不修改龙芯 NBL 二进制，不使用 `libbox64-shared.so`。
- 风险：宿主符号/TLS/libc 冲突、Electron 地址空间/信号/crashpad/seccomp 共存、长双精度/位域/变参 ABI 边界、dynarec 真实库崩溃需复现定位。
