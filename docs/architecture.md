# Weft 架构说明

本文档记录 Weft 的内部架构、动态库产物、两层 API、box64 补丁边界、实现机制与设计限制，
供维护者与集成者参考。公开 API 契约见 `docs/api.md`，退出语义见 `docs/exit.md`，测试与
验收流程见 `docs/testing.md`/`docs/acceptance.md`，打包与导出见 `docs/packaging.md`。

总原则与公开契约一致：**bridge 透明 + Linux 生命周期**。函数指针、handle、`weft_ctx`
只在目标有效期内有效；卸载/注销后旧指针失效、再次使用属调用方 UB；调用方负责生命周期
顺序；保留合法并发下的内部线程安全。共享地址空间**不是安全沙箱**，内存保护仅防止误伤
宿主映射，存在平台/TOCTOU 限制；不承诺抵御恶意 guest。

## 1. 产物形态与依赖边界

Weft 交付两个动态共享库：

| 产物 | 源码/构建归属 | 职责 | 导出符号 |
| --- | --- | --- | --- |
| `libweft.so` | 本仓库 `src/**/*.c` | 公开 C API：上下文、动态加载、签名调用桩、hostfunc/hostdata 注册、信号转发入口 | 精确 16 个显式 `weft_*`（`weft.map` 逐项白名单 + `local: *;`） |
| `libweft-engine.so` | `third_party/box64` fork 中独立 `weft-engine` CMake target（`libweft/`、`weft_support`） | 内部引擎实现：初始化/清理、ELF 加载与符号解析、guest 调用、回调 bridge、信号处理、受控内存/策略注入 | 内部显式允许列表（`packaging/verify_package.sh` 校验）；当前列表含 14 个 `weft_engine_*` 接口与 4 个 LOCAL glue（`calloc`/`dlopen`/`dlsym`/`free`），**不再要求固定数量**，允许随私有协议演进并同步脚本/文档 |

约束：

- 两个库均使用 `-fPIC -shared -fvisibility=hidden` + version script/允许列表控制导出；
  引擎内部符号除白名单外不得泄漏（无 `my_*`/`my32_*` 自动导出、无非预期 LOCAL）。
- **不依赖** `libbox64.so`、`libbox64-shared.so`、`libnbl.so` 或其它龙芯 NBL 二进制；
  不预加载/链接 `libpython3.so`；不编译 box64 的 `libbox64/src/libbox64.c` 与
  `libpython_*` 集成源码。
- 不修改宿主 `environ`、`LD_LIBRARY_PATH`、`LD_PRELOAD`；引擎配置由 `weft_config` /
  `weft_engine_config` 显式传入，库路径解析/分类默认隔离宿主环境。
- `libweft.so` 按 `$ORIGIN` 确定性加载同目录 `libweft-engine.so`（见 2.3）；不依赖当前
  工作目录、弱符号或通用 `dlopen("libweft-engine.so")` 搜索回退。
- **根构建集成**：根 `CMakeLists.txt` 通过 `include(cmake/WeftEngine.cmake)` 把
  `third_party/box64` 的独立 `weft-engine` target 以 `ExternalProject` 接入标准构建；
  `weft` target 与 `tests/unit` 单元测试 target 显式依赖 `weft-engine`（sanitizer/stress
  目标的链接边界见 `docs/testing.md`）。引擎输出 `libweft-engine.so` 直接写入根构建
  目录与 `libweft.so` 同目录，以满足 `$ORIGIN` 查找；box64 子构建位于 `<build>/box64/`
  仅为自动管理的中间目录。`third_party/box64` 缺失或引擎配置/编译失败时根构建非零失败
  并输出诊断。
- **构建选项**：`cmake/WeftEngine.cmake` 支持
  - `WEFT_PREBUILT_ENGINE=/path/libweft-engine.so`：不调用 box64，复制给定预编译产物到
    `WEFT_ENGINE_OUTPUT_DIR` 并提供 `weft-engine` 目标（产物必须由同一 Weft 版本/私有
    协议构建）；
  - `WEFT_SKIP_ENGINE_BUILD=ON`：不调用 box64，但要求 `WEFT_ENGINE_OUTPUT_DIR/
    libweft-engine.so` 已存在；
  - `WEFT_ENGINE_BUILD_DIR`：指向已有 box64 子构建目录复用已编译对象；`
    WEFT_BOX64_SOURCE_DIR`/`WEFT_ENGINE_OUTPUT_DIR` 可覆盖路径。
  打包与验收细节见 `docs/packaging.md`。

## 2. 两层 API、版本协议与符号可见性

### 2.1 公开层（`include/weft.h`、`include/weft_types.h`）

面向宿主应用的稳定接口：

- 进程级单例 `weft_ctx *` 引用计数句柄（相同配置返回同一指针，最后引用在静默前提下
  卸载后允许新配置重载；持久地址复用、旧指针失效且不提供永久 ABA token）；
- 配置结构 `weft_config`（尾部 `struct_size`/`abi_version` ABI 握手，`WEFT_ABI_VERSION=1`）
  + 默认配置（`weft_load(NULL)`）；
- `int` 返回码（`weft_status` 负值表示错误）+ 线程局部错误文本 `weft_dlerror(w)`
  （每线程全局/上下文两个固定槽）；
- 动态加载：`weft_dlopen`/`weft_dlclose`/`weft_dlsym`/`weft_dlsym_with_signature`/
  `weft_method_stub`/`weft_dlinfo`/`weft_dlerror`；
- 宿主桥接：`weft_register_hostfunc*`/`weft_register_hostdata`/
  `weft_unregister_hostfunc`；
- 信号转发：`weft_handle_signal`；
- 生命周期：`weft_load`/`weft_unload`。

所有公开符号使用 `weft_` 前缀与 C ABI（`extern "C"` 保护）；语义参考 NBL，但采用原生
上下文/错误码/配置结构，不导出 NBL 函数表结构体。

### 2.2 内部引擎层（`include/weft_engine.h`、`include/weft_engine_protocol.h`）

供 `libweft.so` 内部调用、引擎测试与 spike 使用，不属于应用稳定 ABI：

- `weft_engine_config` 尾部携带 `struct_size`/`abi_version`（`WEFT_ABI_VERSION=1`），
  可选尾部字段仅用于核心注入 `library_policy`/`library_policy_user` 与 `memory_ops`
  （guest 写/设置保护/读取保护回调）以及内部 helper 宿主生命周期字段 `host_pid`
  （普通 `weft_engine_init` 默认取当前宿主进程 PID；`weft-exec` 从私有配置传入根宿主
  PID）；`weft_engine_init(NULL)` 自动补默认值，显式结构不匹配即拒绝。
- `weft_engine_init`/`cleanup`；`weft_engine_dlopen`/`dlsym`/`dlclose`/`dlinfo`/`dlerror`；
  `weft_engine_call(engine, entry, weft_guest_regs *)`；
  `weft_engine_make_callback_bridge`/`set_callback_dispatcher`/
  `invalidate_callback_bridge`；`weft_engine_set_symbol_resolver`；
  `weft_engine_handle_signal`。标准 `RTLD_DI_LINKMAP` 保留公共值。
- **私有协议 v2**：`include/weft_engine_protocol.h` 是根与引擎共享的私有头（非公开
  ABI），定义 `weft_engine_protocol_header{struct_size, protocol_version}`、
  `WEFT_ENGINE_PROTOCOL_VERSION=2u` 与类型化请求结构（当前唯一内部请求
  `WEFT_ENGINE_PROTOCOL_FIND_OWNER`，payload 为 `weft_engine_find_owner_request`）。
  取代分散的魔数请求和重复结构体定义；请求两侧都必须校验 header 的 `struct_size` 与
  `protocol_version`，不匹配即明确拒绝。
- **成对部署**：`libweft.so` 与 `libweft-engine.so` 必须由同一 Weft 版本/协议版本构建并
  放在同目录（`$ORIGIN`）成对部署。混合构建（旧 root + 新 engine 或反向）**不支持**；
  header/version 只用于确定性拒绝不匹配 peer，不提供跨版本兼容。
- `weft_guest_regs` 包含通用寄存器（`rax`–`r15`）、`rip`、`rflags`、`xmm[16][2]`，
  以及 stub 精确栈参数载荷 `stack_args`/`stack_args_len`、回调分发时的 guest 栈边界
  `guest_stack_lo/hi`、x87 raw 返回输出缓冲 `x87_ret`。`weft_engine_config.memory_ops`
  由引擎在 init 时填充 `user` 与函数表，经 `weft_controlled_write`/set/get_protection
  转发。

### 2.3 符号可见性与确定性引擎加载

- 头文件导出函数带 `WEFT_API`（`visibility("default")`），编译单元统一
  `-fvisibility=hidden`；实际导出由链接期白名单决定。
- 构建后精确核验（与 `packaging/verify_package.sh --check-artifacts` 一致）：
  - `nm -D --defined-only build/libweft.so`：恰好 16 个公开 `weft_*` 导出，无其它
    GLOBAL/WEAK/LOCAL 定义符号；`weft.map` 逐项白名单不使用 wildcard。
  - `nm -D --defined-only build/libweft-engine.so`：必须包含允许列表要求的符号，所有
    GLOBAL/WEAK 导出必须属于显式允许列表（当前含 14 个 `weft_engine_*` 接口），允许
    内部接口演进但须同步 `packaging/verify_package.sh` 与本文档；仅允许 4 个 LOCAL glue
    `calloc`/`dlopen`/`dlsym`/`free`，其它 LOCAL（含 `my_*`/`my32_*`）或额外 GLOBAL/WEAK
    均视为泄漏并拒绝。
  - `readelf -d`/`ldd` 不得出现 `libbox64.so`、`libbox64-shared.so`、`libnbl.so`、
    `libpython3.so`；`RPATH/RUNPATH` 仅允许 `$ORIGIN` 或不存在。
- `src/api/engine_bridge.c` 集中解析引擎函数表：以 `dladdr` 取得 `libweft.so` 实际路径
  并推导 `$ORIGIN`（相对/bare soname 加载时经 `RTLD_NOLOAD` 查 origin 或 `realpath`
  兜底），只打开同目录 `libweft-engine.so`，不读取 `LD_LIBRARY_PATH`/公共搜索路径；删除
  weak 符号回退与 `dlopen("libweft-engine.so")` 通用搜索。成功解析后进程期缓存完整表；
  失败不缓存，后续 `weft_load` 可重试；已解析后替换磁盘引擎文件不保证生效。宿主环境变量
  污染测试与加载/协议单元测试见 `tests/unit/api/test_engine_loading.c`、
  `tests/unit/api/test_engine_protocol.c`、`tests/spikes/root_build_smoke.c`。

## 3. box64 集成：submodule、补丁边界与上游化

### 3.1 submodule 基线与当前状态

- `third_party/box64` 是 git submodule（MIT），远端
  `https://github.com/forgequanta/box64.git`；固定上游基线
  `37a6acf7ad84c411861ce776d7dd145f2c53784d`（2026-12-25 从
  `f9d704df57af33b0c4409cb00e9ef4cb46a2e648` 升级并重放全部 Weft 主题提交；适配
  upstream dynarec workspace 缓存重置与 `x64emu_t.fpu_ip` 嵌套状态保存/恢复），
  Weft 补丁沿 fork 的 `weft` 分支线性维护。
- 历史提交链（含早期嵌入 target、信号/内存/x87/线程/cleanup 适配）记录在 git 历史与
  `weft-runtime-hardening`/`weft-runtime-simplification` OpenSpec artifacts；本仓库当前
  box64 工作树在 hardening 基础上按简化契约删除了卸载状态机与测试注入，并保留必要适配。
- **升级流程**：升级到新上游基线时按主题重放/复核补丁，不 squash 主题历史；保持公开
  `libweft.so` 16 导出与内部引擎允许列表同步；检查所有新增跨模块 helper 为 hidden/local；
  最后复跑完整构建、root smoke、`loader`/`registry`/`signals`/`memory`/`fork`/`threads`/
  `exit` 套件与打包验证。

### 3.2 删除的机制（简化契约）

按 `weft-runtime-simplification` 已删除的过度实现（不再保留兼容或永不触发分支）：

- **根仓调用桩永久机制**：16384 槽永久 trampoline 池、512 KiB RWX `mmap` 池、LoongArch
  `$r21` 手写机器码、`#error` 架构阻断、共享签名 closure 1024 上限、永久零返回安全路径；
  改为普通 per-stub libffi closure + 可回收签名/CIF 缓存，失效/最终关闭后直接释放。
- **根仓上下文/loader 卸载状态机**：活动调用 pin/CAS 计数、在途调用等待、`WEFT_ERR_BUSY`
  卸载协商、preflight/unload reservation、`dlclose` reservation/commit/rollback/cancel、
  owner/token/range 快照、retiring/quiesce、`CALL_FIXUP` 豁免、跨线程 active-call 等待；
  改为简单 `LIVE|UNLOADING` liveness 拒绝新公开入口、调用方静默/顺序责任、单一 loader
  锁 + 引用计数 + handle claim/closing + 错误即恢复可见性与既有桩。
- **根仓 registry/callback 永久安全承诺**：注销后 tombstone/延迟安全调用、永久 token/
  延迟回收表；改为立即从注册表移除并释放记录（并发读者用原子引用保护到快照结束），
  注销后旧指针/旧 bridge 属 UB；保存别名 bridge/token 重定向所需最小状态。
- **根仓错误存储**：32×512 字节按任意指针 LRU；改为每线程全局/上下文两个固定槽，伪造/
  已卸载指针不建节点、不增长内存。
- **box64 卸载状态机与测试注入**：unload/dlclose reservation、commit/rollback/cancel、
  retiring/quiesce 等待、卸载快照 owner/token/range、`CALL_FIXUP` 递归豁免、桥区间
  `DLCLOSE_RANGES` 协议、魔数 `WEFT_ENGINE_DI_*` 请求；生产路径的 7 处 `WEFT_TEST_*`
  getenv 测试延迟/OOM 注入已删除（测试改用 mock engine/故障夹具或编译期测试注入，不通过
  生产环境变量；当前生命周期相关补丁无生产 `WEFT_TEST_*` getenv）。跨卸载的 active pin
  依赖一并删除，保留简单 liveness/unloading 标记阻止
  新 root 调用且允许 teardown 自身 fini/TLS 回调。
- **默认策略双份表**：根 `src/loader/policy.c` 与 box64 `box64context.c` 的手工同步表
  合并为根包含头 `include/weft_default_policy_table.h` 单一来源（含 75 项 wrapped 表与
  默认搜索集），两处引用同一宏定义；直接引擎无 hook 默认策略同样使用该表。
- **box64 wrapped libc/libdl 残留**：wrapped libc 不再永久驻留，正常执行 `freeMy()` +
  `WrappedLib_FinishFini` 释放 host handle/alt/needed/bridge；wrapped libdl 不再在普通
  依赖卸载时 `closeAllDLOpened` 关闭其它存活 handle，仅 engine cleanup 统一关闭。

### 3.3 保留的适配、当前 hook 清单与上游化候选

保留补丁按真实正确性/嵌入需求分类，尽量集中在 `libweft/` 或显式 hook 字段：

| 主题 | 主要文件/接口 | 保留原因 | 上游化候选/升级注意 |
| --- | --- | --- | --- |
| 独立 `weft-engine` target、配置/输出隔离 | `CMakeLists.txt`、`libweft/weft_engine.c`、`libweft/gen_my_symbol_table.sh`、`src/tools/env.c`、`src/os/*`、`src/box64context.c` | 需要无 `libbox64`/无 python 的嵌入库与显式路径/日志/环境隔离 | target、符号表生成脚本、`$ORIGIN` 打包为 fork-only；配置注入/环境恢复可建议上游通用配置 API |
| 信号宿主共存、保存/条件恢复/链式转发、`SA_SIGINFO`/ucontext | `src/libtools/signals.c`、`src/include/signals.h`、`src/box64context.c`、`src/os/emit_signals_linux.c` | 宿主进程已有 handler（如 crashpad）不得被替换/覆盖；guest 修改信号需正确恢复；host_dispatch 需合法 siginfo/ucontext | 可上游化为通用 handler origin/last-write 表、live dispatch 查询、合成 host ucontext；升级时复跑 `signal_forward`/`signals` 并核对异步安全边界（3.4） |
| 访客内存边界与受控跨页写/保护同步 | `src/custommem.c`、`src/wrapped/wrappedlibc.c`、`src/dynarec/**`、`libweft/weft_engine.c` | `MAP_FIXED`/`mprotect`/`munmap`/`madvise`/`brk` 不能误伤宿主映射；IFUNC GOT 跨页写需同步 box64 保护树/`memprot` flags（含 `PROT_CUSTOM`） | `weft_controlled_write`/set/get protection 可上游为通用受控写/保护查询；`madvise` 4K/16K 统一逐 guest 页校验/fail-closed 属 Weft 适配边界；升级用 `memory` 套件与 `unit_runtime_memory`（含 4K 分支）守门 |
| x87/long double 必要精度与 LA64 回退 | `src/emu/x87emu_private.*`、`src/emu/x64run*.c`、`src/dynarec/dynarec_native_functions.c`、`src/dynarec/la64/**`、`libweft/weft_engine.c` | 80-bit 精度/精确 raw 存取值/LA64 dynarec 精度；x87 返回值直出 `x87_ret` | 逐项上游化（尤其 LA64 PC 控制/NaN 位处理）；升级对照 `abi`/x87 测试；**不追求完整 x87 指令语义/异常标志/transcendental/legacy raw 清理**（见 3.5） |
| 线程 generation/TLS key、受控栈、销毁顺序 | `src/libtools/threads.c`、`src/emu/x64int3.c`、`src/tools/cleanup.c`、`libweft/weft_engine.c` | 宿主线程池跨 reload 不能访问已释放 context/generation；TLS 析构 owner 线程执行；失败创建回滚与栈上限 | 上游化难度高，建议保留本地补丁并配 `threads`/`runtime`/`sanitizer`；升级重点检查锁序、generation 绑定、cleanup 锁/gate 与 fork child 复位 |
| 符号解析 hook、硬错误、IFUNC 回滚与 ELF 元数据 | `src/librarian/librarian.c`、`src/librarian/library.c`、`src/elfs/elfloader.c`、`src/wrapped/wrappedlibdl.c`、`src/include/box64context.h` | 需要 kind-aware resolver（FUNC/DATA/UNKNOWN）、硬错误终止重定位、GNU_UNIQUE/NODELETE、sstrip ELF、wrapped/emulated 唯一策略、IFUNC eager fixup | resolver 注入、hard error 传播、policy hook、ELF 无节头解析可建议上游；升级复跑 `loader`/`registry`/`chain`/`policy` 用例 |
| guest atfork 表并发保护与卸载移除 | `src/wrapped/wrappedlibc.c`、`wrappedlibpthread.c`、`src/emu/x64int3.c`、`src/librarian/library.c` | guest `pthread_atfork`/`__register_atfork` 注册、库卸载移除与 fork 遍历需锁/快照且不持锁调用 guest 回调 | 表锁/快照语义可讨论上游；保留 `weft_atfork_*` 前缀 helper hidden/local，升级用 `fork` 套件与 `stress_fork_atexit_core` 守门 |
| cleanup/exit/atexit 并发与 gate | `src/tools/cleanup.c`、`src/wrapped/wrappedlibc.c`、`src/wrapped/wrappedlibdl.c` | 多线程 exit/atexit/`__cxa_finalize` 必须等待在途清理、不得截断；guest 退出策略与 `_exit`/`_Exit` 语义 | 通用 exit hook/cleanup callback/atfork 复位可争取上游；升级保持 `-1` legacy 行为并复跑 `exit`/fork 回归 |
| wrapped libdl 最终卸载目标、归属查询、unloading 隔离 | `src/wrapped/wrappedlibdl.c`、`src/librarian/library.c`、`libweft/weft_engine.c` | 最终 close 需先计算真实卸载 ELF/wrapped 集合以执行 owner 线程 TLS 析构、跳过 NODELETE/GNU_UNIQUE、隔离 unloading 路径并查询入口 owner 供 stub 归属迁移 | 最终目标模拟/owner 查询/unloading 隔离与 box64 内部 `dllibs`/`maplib` 强耦合；保留为本地适配，协议请求经 `weft_engine_protocol.h` 版本化；升级复跑 `loader` 归属/共享依赖/wrapped 资源用例 |
| 默认策略/搜索表 | `include/weft_default_policy_table.h`（根共享）、`src/loader/policy.c`、`third_party/box64/src/box64context.c`、`src/loader/dl_elf.c` | wrapped/emulated 分类与搜索路径不得受宿主环境或双份表漂移影响 | 已单源化；如上游接受通用 library policy hook，可进一步把表驱动移至上游 |

**当前 hook 与符号边界快照**（全部内部 helper 为 hidden/local，不进入公开 ABI）：

- **编译/导出**：`weft_support` 以 `WEFT_ENGINE` 编译；`weft-engine` 链接 `mainobj`/
  `dynarec`/`interpreter` + `weft_support` + 生成的 `weft_my_symbols`；引擎 version
  script/允许列表只导出显式 `weft_engine_*` 集合；`weft_engine_lookup_my_symbol`/
  `weft_engine_lookup_wrapper` 仅内部使用。
- **配置注入**：`weft_engine_config.library_policy`/`library_policy_user`、
  `memory_ops`；box64 context 上 `weft_symbol_resolver`/`weft_symbol_resolver_user`、
  `weft_library_policy`/`weft_library_policy_user`（无 hook 时 `NewBox64Context` 安装
  `weft_default_library_policy`）。
- **信号**：`weft_signal_helper_configure`、`weft_signal_helper_is_embedded`、
  `weft_signal_chain_host`、`weft_signal_log_diag`、`weft_signal_handle_guest_signal`、
  `weft_signal_fill_host_ucontext`、`weft_embed_*` 内部表/辅助（`MAX_SIGNAL+1` 原
  disposition/最后写入、`weft_embed_orig_seq` seqlock、`weft_embed_lock`、条件恢复、
  host_dispatch live query）。`FreeBox64Context` 在嵌入模式跳过统一信号复位；fork child
  复位 `weft_embed_lock`。
- **线程/fork/cleanup**：`weft_thread_context_begin/end`、`weft_thread_emu_matches`、
  `weft_thread_reset_after_fork`、`weft_thread_node_*`、
  `weft_alloc_guarded_stack`/`weft_thread_create_lazy_emu`；`weft_cleanup_register_atfork`；
  guest atfork 表 helper `weft_atfork_add`/`weft_atfork_remove_owner`/
  `weft_atfork_snapshot_take`/`weft_atfork_snapshot_free`/
  `weft_atfork_snapshot_install_in_child`/`weft_atfork_detach_elf`（锁为
  `my_context->mutex_tls`，见 7.5）。
- **内存**：`weft_controlled_write`/`weft_controlled_set_protection`/
  `weft_controlled_get_protection`；`weft_guest_madvise` 统一 4K/16K 宿主页逐 guest 页
  两阶段校验并 fail-closed。
- **loader/退出/ELF**：`weft_box64_get_exit_policy`/`set_exit_policy`、
  `weft_internal_note_exit_error`、`weft_dllib_mark_nodelete`、`weft_dlclose_final_targets`、
  `weft_find_owner_handle_for_addr_ex`、
  `weft_is_unloading_path`、`weft_library_is_unloading`、`weft_mark_library_unloading`/
  `weft_clear_library_unloading`、`weft_atfork_detach_elf`、`weft_reloc_symbol_kind`、
  `weft_symbol_pre_search`、`weft_symbol_resolver_lookup`、`weft_symbol_requester_name`、
  `weft_plt_unresolved_abort`（TLS）。
- **引擎内部**（`libweft/weft_engine.c`）：`weft_engine` 单例、`g_active_engine`/
  generation、TLS 错误文本、callback 记录链表/dispatcher/user、
  `weft_saved_emu_t`/`weft_emu_state_save/restore/begin_nested`、嵌套深度 `weft_call_depth`、
  `weft_teardown_depth`、受控 guest 栈边界与 `weft_prepare_guest_frame`；测试专用
  `libweft_internal_test_state` 标记 `visibility("hidden")`，不作为导出符号。

### 3.3.1 后续运行时修复（weft-runtime-followup-fixes）

- **Guest `pthread_once`**：采用与 guest glibc 兼容的 `0=未初始化/1=进行中/2=完成` 状态
  机与 futex 等待/唤醒；每线程回调帧指针链支持嵌套 once 不覆盖上下文；回调正常完成后
  才发布完成状态。`pthread_exit`/取消经宿主 cleanup 恢复控制块并唤醒等待者；guest
  `longjmp` 通过 `my_longjmp` 调用 `weft_pthread_once_abort_thread()` 标记活动帧并恢复
  in-progress 控制块，后续返回不再覆盖为新完成状态；fork child 在 atfork 复位中把属于
  已消失线程的 in-progress once 恢复为未初始化。调用内部保存/恢复 errno。
- **errno 边界隔离**：每线程维护独立 guest errno 值、host errno 边界帧栈与 callback
  guest errno 帧栈；host→guest 进入时保存宿主 errno 并切入 guest errno，返回时保存 guest
  更新并恢复宿主快照；guest→host callback 进入时保存当前 guest errno、同步 guest
  持久值并切回宿主边界 errno，返回时恢复外层 guest errno（回调宿主 errno 局部丢弃，
  不写回外层宿主快照）；嵌套 host→guest→host→guest 各层独立，内层 guest 从外层
  guest 当前 errno 起步，内部 futex/once/同步操作不修改 guest errno。guest errno 在
  多次 host→guest 调用之间保持持久。
- **Embedded guest exec / `weft-exec`**：嵌入式引擎的 `exec*`/`posix_spawn*` 走统一目标
  解析（权限/ELF 架构/setuid 拒绝/shebang/`/proc/self/exe`/PATH/直接依赖预检），可预检
  失败在调用进程返回 `-1`/errno；`posix_spawn*` 通过配置/状态通道同步上报 helper 加载
  失败并回收失败子进程。启动配置与 guest argv/envp/argv0 通过私有 memfd/管道协议传递
  （`libweft/weft_exec_protocol.h` 版本 2 含根宿主 `host_pid`），helper 以最小环境启动
  并在 guest 进程构造精确 environ，不再泄漏 `WEFT_EXEC_*`/`BOX64_ARG0`；helper 解析为
  引擎库同目录绝对路径并校验可执行（无 PATH 回退），`weft-exec` 仅带 `$ORIGIN` 的
  `DT_RPATH`。`weft_engine_exec_main` 成功进入后为 one-shot，加载失败则回滚全局/TLS
  状态并释放半初始化 emu/context/guest allocator/env files（回滚后可重试）；使用真实
  内核 auxv 与调用方 envp 初始化 guest、将 `host_dispatch_signal`/`guest_stack_size`
  传递到 helper、配置信号协作，并跳过嵌入式 Linux 退出下的 `atexit(endBox64)`。
- **Guest helper 宿主生命周期**：`weft-exec` 按配置中的根宿主 `host_pid` 启动进程级
  watchdog 线程（Linux `pidfd_open` 监听，不可用时轮询进程存活）；宿主进程退出后先向
  自身发送 `SIGTERM` 给 guest 有界清理机会，超时后 `SIGKILL` 终止，避免 guest helper
  （如独立 `fork/exec` 服务进程）在主进程退出后成为孤儿并累积。该机制与具体应用无关，
  以宿主进程而非创建线程为生命周期锚点；同一宿主进程可继续运行任意长时间而不影响 helper。
- **LA64 信号帧**：`la64_mapping.h` 提供共享 spill/EFLAGS 合并宏，写 `emu->eflags` 前按
  LBT 合并标志；`la64_next`/`la64_next_invalid` 先写 RSP/RIP/EFLAGS 并标记 spill 起止
  标签，`signals.c` 对落入该窗口的 PC 从宿主 `ucontext` 重建完整 guest 状态；`LinkNext`
  返回后同步改写后的 RIP 到 `emu->ip`；`call_c`/`call_n` 也完整 spill guest GPR/EFLAGS/
  RIP，C 侧有偏移 `static_assert`。
- **回调重新注册与 alternate 并发**：见 3.5 更新说明。
- **打包/文档**：`weft-exec` 纳入 payload/ELF/NEEDED/RPATH 验收；payload 12 文件、引擎
  显式允许接口 14 个。

### 3.4 信号内部异步安全边界

公开转发层（`src/signal/forward.c` + 固定 TLS 错误存储）在上下文有效时的快路径只读缓存
状态/已解析函数表与 TLS 错误槽，不做普通互斥锁、堆分配、`dlopen` 或格式化，且不设活动
pin/不等待并发卸载（并发卸载与信号处理重叠属调用方 UB；上下文失效返回
`WEFT_SIGNAL_INVALID`）。但**不能据此把整个引擎/box64 信号路径宣称为完全
async-signal-safe**：

- box64 真实信号分发路径中的 `thread_get_emu()` 可能获取 `g_thread_reg_lock`（内部线程/
  emu 注册锁），公开 `weft_handle_signal` 包装层不经过该锁但引擎内部 handler/信号循环会；
- `weft_embed_active`/`weft_embed_host_dispatch` 等普通标志与另一线程 configure/cleanup
  存在并发生命周期边界；
- `weft_signal_chain_host`/guest 信号循环的严格 TSan/seqlock 语义未在 box64 内部全路径
  证明无竞争；日志模块（`log_path` 写锁）不保证异步信号安全；
- `weft_load`/`weft_unload`/`weft_dlopen`/`weft_dlclose` 等生命周期/加载 API 不是异步
  信号安全的，不得在信号 handler 中调用，也不应在 handler 内触发日志格式化/guest
  callback/loader 路径。

### 3.5 `addAlternate` 残留与 x87 已知限制

- **callback 记录与 alternate 映射（后续修复）**：callback record/bridge 稳定保留到
  engine cleanup；`invalidate_callback_bridge` 仅把记录标记 inactive 并从活动分发中拒绝，
  不再释放已登记到 box64 alternate 表的记录。同一 `host_entry + signature` 重新注册会
  复用稳定 bridge 并更新 token/活跃状态，不同签名仍返回冲突；旧 bridge 指针在注销后的
  直接调用仍属调用方 UB，但不会因映射残留访问已释放内存。box64 `alternate.c` 使用写入
  串行化 + 原子不可变快照发布，热路径读取无锁；旧快照由 `cleanAlternate`/engine cleanup
  统一回收。记录在 `include/weft_engine.h` 与 `weft_engine_make_callback_bridge()` 注释。
- **x87 已知限制/非目标**：
  - 不追求完整 x87 指令集语义、异常标志/屏蔽位细节、transcendental 精确性、完整 legacy
    raw 清理；这些不作为本 change/后续简化契约的修复目标。
  - LA64 `!HAVE_LD80BITS` 下 x87 算术由 raw 80-bit 缓存 + host binary128 实现，LA64
    dynarec 对 x87 指令回退解释器以保证 80-bit 精度，x87 密集路径性能下降是已知取舍
    （正确性优先，后续可单独优化热路径）。
  - `HAVE_LD80BITS` 数值转换路径会将宿主 long double NaN 规范化为 canonical x87 qNaN
    载荷（保留符号，但不保留 signaling/payload 位）；`BOX64_X87_NO80BITS` 历史 raw 编码
    细节未完全重写。
  - 仍存在未统一清理的 legacy raw 10 字节拷贝点：`src/emu/x64rundd.c`、
    `src/emu/x64rundb.c`、`src/emu/x64run66dd.c`（历史记录位置见 git 历史），
    `src/emu/x64emu.c` 调试 `PrintLD` 仍读取 raw x87 视图；迁移/升级时需与 x87 精度测试
    一并复核，但当前不作为公开契约缺陷。
  - `D` 标量/回调 x87 类返回值支持直出与失败零 `ST(0)`；含 `long double` 聚合体在
    host stub/ffi/va_list 路径明确返回 `WEFT_ERR_UNSUPPORTED`（不静默位拷贝）。

## 4. 签名、ABI 与调用桩

### 4.1 签名解析与类型布局

- 支持类 NBL 签名语法 `<ret>F<args>`：`v B b S s I i L l p f d D`、结构体 `H{...}`、
  联合体 `U{...}`、数组计数、嵌套、变参 `V`、`va_list` `A`。
- 按 x86_64 SysV ABI 计算 `sizeof`/`alignof`/成员偏移，覆盖嵌套结构体、数组、联合体、
  位域（不同底层类型、跨存储单元、未使用位、union 零宽位域）、packed/显式对齐与尾填充。
- `D`/long double 在 x87 80-bit 与 LoongArch binary128 间按值转换（NaN/Inf/-0/舍入，
  quiet/signaling/payload 位对称保留、低 payload 位折叠 sticky bit0、防止 sNaN 退化）；
  `HAVE_LD80BITS` 分支按 `C87_PC` 24/53/64 与 `C87_RD` 舍入；`!HAVE_LD80BITS` 用 host
  long double 运算并手动按控制字舍入，所有写 ST 路径同步失效 raw/f80 缓存。
- `_Complex` 明确不支持；NBL 字母与 box64 wrapper 命名空间不互换；运行时签名回调拒绝
  尾部 `V`；`WEFT_VAARGS_NULL_TERMINATED` 仅接受 `vaargs_type='p'` 且注册阶段校验；
  非法签名返回明确错误且不 abort/崩溃宿主。

### 4.2 两侧 ABI 编组

- 宿主侧统一使用 libffi closure/`ffi_call`（LoongArch64 `FFI_CLOSURES=1`）；不再有
  LoongArch 专属手写 trampoline 或架构 `#error` 阻断。`src/stub/ffi_stub.c` 封装宿主
  libffi ABI 限制（子字宽返回 `ffi_arg` 截断、结构体内数组展开、1/2/4/8 字节 union
  映射、位域存储单元、含 `long double` 聚合体拒绝、变参需完整静态 CIF 等）。
- guest 侧独立 x86_64 SysV 分类器：整数/指针寄存器 `rdi,rsi,rdx,rcx,r8,r9`、浮点
  `xmm0-7`、栈对齐/溢出、结构体八字节分类（INTEGER/SSE/MEMORY）、>16B 聚合 MEMORY/
  sret、返回值 `rax/rdx`/`xmm0/xmm1`/sret、小整数/bool 扩展、变参 `AL` 与寄存器保存区。
  `src/abi/frame.c`/`x64_pack.c`/`vaargs.c`/`src/stub/va_pack.c`/`src/bridge/callback.c`/
  `vaargs.c` 共用统一访问与归一化规则，避免多条路径分歧。
- `weft_engine_call` 填充完整 guest 寄存器与 emu 状态，经 `DynaCall` 执行；嵌套时保存/
  恢复完整 guest 状态（通用寄存器、x87/MMX/MXCSR、段/TLS、deferred-signal 队列、critical
  section 等；top-level 保留 guest 进程级突变）；x87 返回值在恢复外层上下文前从 ST(0)
  读 raw 80-bit（LE 10B + 6B padding）写入 `regs->x87_ret`，空栈/无效 tag/错误/lazy PLT
  abort 输出 16B 全零；不再生成宿主堆 x86 thunk、不改写返回地址/不依赖 r14/r15。
- 栈帧：stub 通过 `regs->stack_args/stack_args_len` 提供精确栈参数载荷，引擎校验
  guarded per-thread guest 栈范围并按实际长度复制（保留 128B red zone 与 16B 对齐）；
  旧调用者 `regs->rsp` 若落在 guest 栈内保留语义，外部/宿主栈且无 stack_args 时拒绝，
  不在未受保护的宿主栈执行。
- 变参：设置 `AL`、默认提升、寄存器保存区/溢出栈，处理 host/guest `va_list` 布局差异；
  公开 host→guest 桩拒绝静态 `V` 与任何 `A`（`NULL` + `WEFT_ERR_UNSUPPORTED`）；hostfunc
  guest→host A-tail 转换保留，宿主 va_list 镜像仅支持 LoongArch64 8-byte 槽（带 1 个
  8 字节哨兵槽，总槽数受 `WEFT_SIG_MAX_ARGS` 与 `n*8` 溢出检查）；非 LoongArch64/布局
  不匹配/聚合体/`long double` 在调用宿主前明确返回不支持。
- **宿主回调 CIF/类型树缓存**：以完整 ret + promoted 参数内容指纹（含 `nargs`/`nfixed`，
  递归覆盖嵌套 struct/union/array）作 key；当前 64 项 LRU、key 上限 16 KiB；CIF 深拷贝
  自持完整类型树（不引用 registry AST）；miss 在缓存锁外构建，锁内复核 generation 并
  发布，并发 miss loser 锁外释放；调用方原子引用计数 pin 在途 CIF；注销/context
  destroy/unload/generation 切换清空/失效；fork child `after_fork` 重置锁并丢弃继承条目。

### 4.3 调用桩与缓存

- `weft_dlsym` 返回 guest 原始地址，宿主不可直接调用；可调用入口由
  `weft_dlsym_with_signature`/`weft_method_stub` 生成。**每个 stub 使用普通 per-stub
  libffi closure**，回调体 `stub_closure_body` 将宿主参数打包为 x86_64 SysV guest 帧、
  调用注入的 engine call hook、解包 guest 返回值；closure 的 `user_data` 直接指向轻量
  `api_stub_rec`。删除永久 trampoline 槽池、RWX 内存、`$r21`、共享签名 closure 上限与
  失效后零返回槽；失效/最终关闭直接释放 closure/签名/记录。
- 缓存键按三类 lookup 隔离：显式 handle（`lookup_kind=0`，含 `owner_handle`）、
  `RTLD_DEFAULT`/`NULL` 全局（`lookup_kind=1`，按 entry+signature 共享、不绑单一 owner）、
  全局伪句柄（`lookup_kind=2`，含伪句柄）；`weft_method_stub` 无 owning handle
  （`owner_handle=NULL`），仅随 `set_ops`/`clear_ops`/`invalidate_stubs`/context unload
  失效。签名解析/CIF 创建/closure 创建在 `g_api_lock` 外做，锁内复核 state `generation`/
  `serial`/`clearing_ops`/ops 可用性后发布；命中或新建时都复核，失效时销毁未发布 closure；
  并发 miss loser 锁外释放。ops hook 调用通过 `active_ops` 计数与 condvar quiesce 保护，
  `set_ops/clear_ops/ctx_destroy` 等待在途 hook 返回后再更新/释放 `ops.user`。
- **全局查找 entry 归属与 stub 生命周期**：
  - `RTLD_DEFAULT`/`NULL` 解析 entry 经 `weft_engine_dlinfo` 私有协议
    `WEFT_ENGINE_PROTOCOL_FIND_OWNER`（类型化请求前向校验 header 版本/尺寸）与
    `weft_find_owner_handle_for_addr_ex` 区分：正在 unloading（`-2` -> busy），未映射/
    不可读（`-3` not found，不当作 main/host），guest ELF/wrapped bridge 无存活 owner
    （`-4` not found），合法 ownerless `NULL`（box64 system/callback/hostfunc bridge；
    host 符号先 `dladdr`，其余 hostdata 以 `/proc/self/maps` 确认真实可读映射，支持
    `weft_load` 后新增 mmap/malloc，PROT_NONE/unmapped 拒绝），以及实际 owner handle；
    wrapped library 的 box64 bridge 经 `BridgeContainsAddress` 归属。`result_flags` 可报告
    `WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED`（NODELETE/GNU_UNIQUE 等映射保留但 root
    handle 无引用）。该检查只代表考察时真实可读，不是任意解引用/生命周期保证。
  - 全局/伪句柄 stub 创建前对实际 owner 调 `weft_loader_handle_claim_resolved`（已注册且
    未 closing），在 claim 下重新校验 entry 归属/未卸载后发布再释放 claim；并发最终关闭
    先 closing 则 claim 失败，claim 先则关闭被防御性拒绝/等待调用方顺序，不会发布指向已
    卸载代码的桩。
  - loader 为每个 handle 记录经 `dlsym_with_signature` 归属的 entry；最终关闭成功后对
    这些 entry 及 deferred entry 做有界重查询（最多 4 轮，`FIND_OWNER` 在 loader 锁外）：
    owner 迁移到其它存活 handle -> 记录到新 owner；仍为当前 handle 或 retained ->
    保留/延后；NODELETE hint 且已查不到 -> 保留；否则按地址精确调用
    `weft_api_signature_invalidate_entries` 释放该全局桩；查询 busy/失败/NOMEM 时保守
    保留并延后/失效受影响桩（NOMEM fail-closed 明确错误）；最终释放显式 handle 桩并
    `weft_api_signature_invalidate_handle`。**关闭失败路径在调用 engine `dlclose` 前不触碰
    任何桩**，失败后恢复 handle 可见性与 closing，既有桩继续有效。
  - 伪句柄最后引用关闭时失效伪句柄类桩；`RTLD_DEFAULT` 全局类桩不随首个 handle/伪句柄
    关闭误失效；hostfunc ownerless 全局桩（不在 ELF/wrapped 区间内）保持有效直到全局
    失效/context 卸载；context 卸载统一 `weft_api_signature_ctx_destroy` 释放所有桩并清空
    CIF 缓存。`weft_api_signature_invalidate_global_stubs` 保留为保守全局失效接口。
- **Hostdata/ownerless 边界**：仅 box64 bridge 或真实 host-readable 映射可作 ownerless
  host symbol；不是 `memExist`/`mapallmem` 记账子集。不阻止并发 `munmap`/`mprotect`，
  需要稳定 hostdata 时调用方保持映射/对象存活（`loader.hostdata_runtime`）。

### 4.4 回调 bridge

- 方向：宿主函数指针（或按名字解析出的宿主入口）→ guest 可调用 x86 入口。机制：
  box64 `AddBridge` 生成 bridge，并用 `addAlternate(host_entry, bridge_addr)` 让 guest
  间接/直接调用原始宿主指针时被 interpreter/dynarec 改写。同 `host_entry+signature` 的
  活跃 bridge 可复用：registry 别名共享一条 engine bridge 记录，各别名独立 token；engine
  记录 `token` 指向当前活跃别名，注册/注销/重试时在无 callback 锁状态下重定向到 registry
  权威 token（并发重复注册以 registry write-once `set_bridge` 已发布 token 为权威）；
  最后一个别名注销才 invalidate。
- **通用 dispatcher 强制**：公共注册路径安装 `weft_engine_set_callback_dispatcher`，
  wrapper 捕获 guest 寄存器/栈边界（`guest_stack_lo/hi`）并交 dispatcher 按解析后的 NBL
  签名经 libffi/结构化帧编组调用宿主并写回；支持结构体/浮点/指针/inout、重入、多线程、
  NULL 结尾变参与运行时签名回调。删除 NBL→box64 wrapper 表 fallback；无 dispatcher 时
  仅显式白名单 `iFi`/`iFii`/`dFd`/`dFdd` 直接 C 签名调用，其它签名拒绝创建；已有 bridge
  调用若既无 dispatcher 又不在白名单则记录诊断并走内部失败路径。
- **失效与记录生命周期**：`weft_engine_invalidate_callback_bridge` 立即从链表移除并释放
  记录（无永久占位/重激活槽）；旧 bridge 指针调用属 UB。`weft_engine_cleanup` 在完成
  当前线程 cleanup/`closeAllDLOpened` 后 `free_callback_entries` 释放剩余记录；合法并发
  依赖调用方在清理/注销前静默。**`addAlternate` 残留**见 3.5。
- **失败/内部错误返回值语义**：失败路径清理 `rax`/`rdx`/`xmm0`/`xmm1`；返回签名为 x87
  类（`D` 或精确单 x87 成员 `H{D}`/`U{D}`/嵌套）还按 guest x87 栈压入零 `ST(0)` 并维护
  栈槽；其它 MEMORY/sret 聚合不误动 x87 栈。成功路径 `WEFT_ENGINE_CALLBACK_X87_RETURN`
  标志 + `x87_ret` 通过 `fpu_do_push`/`fpu_st_set_raw` 精确写回。

## 5. 注册表与符号解析

- 线程安全 registry（pthread rwlock）保存函数条目（entry/name/signature/kind/state/
  metadata）、数据条目与别名 token；条目身份字段发布后不可变，运行时字段原子访问，
  条目经原子引用计数保护读者。
- **统一注册契约（registry 与公共 callback API 共用）**：
  - 同 `name`+`entry`+`signature`+相同 metadata（callback mode、c_entry、
    callback_arg_index、c_signature、vaargs policy/type/include_terminator）复用现有 active
    条目；`*_ex` 在同一写锁内原子返回 `created`（1=新建，0=复用）；
  - 与现有 active 条目冲突（同名不同 kind/entry/signature、同指针不同 signature/kind、
    重复注册 metadata 不一致）返回 `WEFT_ERR_CONFLICT` 无可见副作用；
  - 同指针+同签名+不同 name 创建别名条目：各自独立 token，共享 engine bridge 记录；
    engine token 在无锁状态重定向到 registry 权威活跃别名；最后别名注销才失效 bridge；
  - hostfunc/hostdata 共享名称命名空间；hostdata 仅数据重定位，不可调用；
  - **注销/clear 立即摘除并 drop registry owner 引用**；并发读者/foreach 快照已持有
    引用时记录存活到其 release；无永久 tombstone/prune 表（`prune` 为报告 0 的兼容
    no-op），注销后旧 token/名字不再可见，重复注册创建新条目；
  - 绑定/engine bridge 创建失败只回滚本次原子创建且仍未被其它线程发布的条目
    （`weft_registry_unregister_if_unbound`），不注销并发线程已发布的同名条目；
  - `weft_registry_foreach` 在锁内快照/取引用或安全遍历，回调/清理不破坏仍在迭代的
    数据结构；token 预留/发布在注册表写锁内保护。
- **变参/运行时签名校验**：`WEFT_VAARGS_NULL_TERMINATED` 仅接受 `vaargs_type='p'`，
  注册阶段拒绝其它类型返回 `WEFT_ERR_UNSUPPORTED`；运行时签名回调返回尾部 `V` 严格拒绝
  （`WEFT_ERR_SIGNATURE`，不调用宿主）；host→guest 桩创建拒绝静态 `V` 与任何 `A`；
  hostfunc 变参注册保留 guest→host A-tail 低层转换。
- 解析 hook（`weft_engine_set_symbol_resolver`）插入 box64 elfloader 路径，kind-aware
  （FUNC/DATA/UNKNOWN），优先级固定：
  1. guest 已加载库；
  2. hostfunc 注册表；
  3. wrapped native 库；
  4. emulated x86 库；
  5. 明确失败（报告库名与符号名，不返回野指针）。
- resolver 硬错误（类型/种类冲突、注册冲突等非 `NOT_FOUND`）立即终止当前重定位并保留
  symbol/requester/reason 诊断，不降级为未找到/不 fallback；`UNKNOWN` 命中 hostdata 保留
  数据地址，不被改写为 bridge/alternate 代码地址；hostdata 当函数解析返回冲突错误。
- `RTLD_NOW` 下应在 `dlopen` 前注册 hostfunc；`RTLD_LAZY` 后注册的生效时机由 API 文档
  约束；失败设置非空 `weft_dlerror`。

## 6. 加载器、wrapped/emulated 策略与 dlclose

### 6.1 策略表、搜索路径与 IFUNC/ELF 限制

- 每个 `DT_NEEDED` 库经唯一 loader 策略选择 wrapped native 或 emulated x86：Weft core
  安装 `weft_engine_config.library_policy`/`library_policy_user`（`loader_api.c::
  weft_loader_engine_library_policy` 每次建立临时 policy 快照调用
  `weft_loader_decide()`），box64 `library.c::NewLibrary` 只调用该 hook 并仅执行返回类别
  的一条路径，wrapped 失败不静默回退 emulated。无公开强制分类配置/optional/fallback；
  已删除未接入的 `dl_lifecycle.*` 及无公开入口分支。
- 默认表与默认搜索集全部来自根共享头 `include/weft_default_policy_table.h`：
  `WEFT_DEFAULT_WRAPPED_LIB_TOKENS` **75 项**（基础系统库、X11、显式 xkb/xcb 表、GL/音频/
  Vulkan/tcmalloc；`libxcb-render`/`libxcb-render-util` 归 emulated 因 box64 wrapped 导出
  集不完整，`libstdc++`/`libgcc_s` 归 emulated）、`WEFT_DEFAULT_LIBRARY_*` 默认搜索集；
  根 `src/loader/policy.c` 与 box64 `box64context.c::weft_default_library_policy` 引用同一
  宏定义，严格匹配规则一致：`<token>.so` 精确匹配或后接一个/多个 `.<digits>` 段
  （`libc.so.6` 命中 `libc.so`，`libc.so.6.bad`/`libc.so.6x`/`libc` 不命中）。测试
  `loader.direct_engine_policy`、`unit_loader_policy` 锁定 75 项、类别与严格匹配边界。
- 搜索路径规则：显式 `library_paths` 非空时按 `:` 拆分、trim、忽略空项，显式项是唯一
  非 ELF 搜索源，只与 guest ELF 的 `DT_RPATH`/`DT_RUNPATH`/`$ORIGIN` 配合，不追加宿主
  默认目录；未配置/空白时使用共享头默认相对路径 + 存在时加入的主机默认目录。超长项
  （`>=4095`）跳过并诊断，不退回默认。`LD_LIBRARY_PATH`/`LD_PRELOAD`/`BOX64_*`/
  `SDL_VIDEO_GL_DRIVER` 不参与搜索/分类；引擎初始化清除内部 `BOX64ENV(libgl)` 派生值，
  不修改宿主 `environ`；wrapped 宿主库最终经 glibc `dlopen` 装载仍受进程启动期宿主 loader
  环境影响（已知边界）。
- **IFUNC eager fixup**：`RTLD_NOW` 或真实 link_map 链任一 guest ELF 带
  `DT_BIND_NOW`/`DF_BIND_NOW`/`DF_1_NOW`（PHDR/`PT_DYNAMIC`，支持 sstrip）时执行；收集
  `RTLD_DI_LINKMAP` 链（含依赖），上限 `link_map=4096`、IFUNC 记录 `65536`，超限返回明确
  错误不静默截断。记录键含 base/name/resolver/is_irelative：普通 reloc `old=resolver+
  addend`/`new=impl+addend`；IRELATIVE `old=resolver`/`new=impl`；IRELATIVE 槽已非
  resolver 则跳过不二次调用；普通 IFUNC 每次收集调用 resolver、写入前当前槽已等于 impl
  则跳过写入；当前无跨 `weft_dlopen` resolver 结果缓存。支持同名多库、父库依赖 IFUNC、
  跨页 GOT/IRELATIVE；跨页写经 `memory_ops.write_guest`（`weft_controlled_write`）临时
  启用/恢复页权限并同步保护树/`memprot` flags。resolver 在 loader 锁外调用，调用前后
  检查 live/generation/closing，失败/impl=0 使 `weft_dlopen` 失败并按普通
  `engine dlclose` 清理回滚已加载 handle/设置 `weft_dlerror`，不留半修补状态。
- **ELF 元数据**：bind_now/IFUNC/版本诊断/依赖图优先 ELF64 PHDR + `PT_DYNAMIC`，无节头
  sstrip 库可解析；畸形/IO 错误/越界/循环/超限返回负错误。资源上限：单文件 `512 MiB`；
  `PT_LOAD` 段 `128`；`PT_DYNAMIC` 项 `8192`；dynsym `1<<20`；符号图深度 `512`、visited
  `4096`；`DT_VERNEEDNUM`/单 `vn_cnt` `4096`；版本诊断 `DT_NEEDED` `4096`。版本匹配严格
  `.so(\.digits)*`；版本需求缺失尽量在 `weft_dlerror` 列出所需版本/库名。

### 6.2 dlclose、引用计数、关闭失败与 stub 归属

- 单一递归 `g_loader_lock` 串行化 loader 元数据；引用计数 `refs`、在途 claim `active`、
  `closing` 标记、`RTLD_NODELETE`、路径别名集合与 pending open 表。engine `dlopen`/
  `dlclose`/IFUNC callback 在 loader 锁外执行；`weft_dlclose` 最终关闭时：
  1. 加锁校验 handle/关闭状态/active/pending open；置 `closing=1` 阻止新解析/同路径
     open/同 handle 并发操作（无关 handle 仍可用）；解锁；
  2. engine `dlclose` 在锁外运行 guest fini/TLS/DSO 卸载，期间不触碰既有调用桩；
  3. 返回后复核上下文 generation；失败则 `closing=0` 恢复 handle/可见性，既有调用桩
     从未失效，返回 engine 错误诊断；
  4. 成功且仍有引用（非最终）则递减 `refs`、清 closing 返回；成功且最终则摘除 handle
     记录与 entry 归属 worklist，在 loader 锁外经 `FIND_OWNER` 重查询迁移/保留/失效全局
     stub（4 轮有界，锁内记录），最后在锁内移除 handle/dl_api 注册并
     `weft_api_signature_invalidate_handle` 释放显式桩；OOM fail-closed 对受影响桩失效
     并返回 `WEFT_ERR_NOMEM`。
- **路径别名与 pending open**：`weft_dlopen` 为标准路径生成别名集合：强身份
  `P:`(canonical realpath)、`W:`(wrapped library name) 与弱别名 `S:`(ELF `DT_SONAME`/
  basename)、`R:`(fallback 展开 request key)，覆盖显式路径/默认搜索/`$ORIGIN`/symlink/
  相对路径/`..`/soname。重叠规则：双方都有强身份只比较强身份（不同目录同 basename/
  同 SONAME 独立库可并存且无关 close 正常返回 OK，`loader.path_alias_independent`）；仅
  一方有强身份时允许 `S:` 匹配已加载库的 SONAME/basename；双方无强身份只按 `R:`；同库
  full path + soname 别名仍匹配。closing handle 匹配别名 open 返回 NULL；同路径 pending
  open 期间 `weft_dlclose` 防御性返回 `WEFT_ERR_BUSY` 不提前注销/失效桩
  （`loader.path_alias_close_busy`）；IFUNC/注册/绑定失败按普通 `engine dlclose` 回滚
  本次新增引用，不触碰外层状态，失败显式写入错误。
- **engine 侧最终关闭**（`libweft/weft_engine.c`）：`weft_engine_dlclose` 在 `op_lock`
  下调用 `weft_dlclose_final_targets` 计算本次真实最终卸载 ELF + wrapped library 集合
  （0 成功/-1 invalid/-2 NOMEM，动态数组无固定 64/128 上限；`wrappedlibdl.c` 递归模拟
  `DT_NEEDED` 引用计数；NODELETE/仍然引用的库不卸载，GNU_UNIQUE DSO 视为非最终卸载直到
  engine cleanup）；失败 fail-closed 不调用 `my_dlclose`，保留 handle/DSO 并映射
  `WEFT_ERR_INVALID`/`WEFT_ERR_NOMEM`。随后解锁，在 `weft_teardown_depth++` 下对最终卸载
  ELF 执行当前线程 `CallThreadCleanupForElf`，再 `my_dlclose`，结束 frame；不持有
  `op_lock`/lib-loader 锁执行 fini/TLS 回调（防止和时间锁重入死锁）。
- **unloading 隔离与 wrapped 资源**：`library.c` 在最终卸载批释放 lib-loader 锁执行
  fini/TLS 前标记 `unloading`：同路径 `my_dlopen`/public `weft_dlopen`/`AddNeededLib`
  fail-closed 返回 NULL 不修改 `dllib` count/refcount；`my_dlsym`（局部/全局/递归）与
  `GetAnySymbolStartEnd`/`GetSymTabStartEnd` 跳过 unloading ELF，无关 handle/路径仍可用；
  `weft_engine_call`/resolver 拒绝进入 unloading ELF 或 wrapped bridge；失败清理标记后
  同路径可重新 `dlopen`。`Free1Library` 在 `FinishFini` 后才移出 maps；wrapped libc 正常
  `freeMy()+WrappedLib_FinishFini` 释放 host dlopen handle/alt/needed/bridge；wrapped
  libdl 不再普通卸载关闭其它 handle，仅 engine cleanup `closeAllDLOpened` 统一关闭。
  `loader.wrapped_resource_cycle` 验证 open/close 资源不泄漏。
- **deferred TLS / fini 重入边界**：`library.c` 使用线程局部 deferred ELF 批处理：
  递归卸载链内 `weft_run_deferred_elf_cleanup(emu, 0)` 仅执行 pending TLS 析构、不 unmap
  （保持当前/依赖/wrapped bridge 映射存活）；顶层 `weft_flush_deferred_elfs` 在全部
  `FiniLibrary`/`RunElfFini`/`.fini_array`/`.fini` 完成后以单次 4096 项/最多 64 轮资源
  保护预算执行剩余析构并统一 `FreeElfHeader` unmap（上限是异常/恶意自注册保护非常态
  语义，超限诊断后丢弃残余项，不遗留指向已 unmap 的 cleanup）；无 emu 时尝试
  `thread_get_emu_no_create`/`thread_get_emu`，仍无则错误级诊断。`RunElfFini`/cleanup
  回调前释放本线程递归 lib-loader 锁、回调后恢复，`cleanup_mutex` 始终锁外。
  `Free1Library` 在 fini/TLS 回调前保存稳定 `lib`+`dlopen_idx` 并清空调用方槽位，
  `RemoveDlopen` 按稳定 idx 清理，避免 fini 内重入 `dlopen` 触发 `dllibs` realloc 后
  解引用旧槽位（`loader.realloc_fini_reentry`）；`weft_atfork_detach_elf` 在表锁下移除 ELF
  及 owned atfork 项。GNU_UNIQUE 识别与 dep→main 反向 TLS 注册均有回归覆盖。
- `RTLD_NODELETE` 保持映射/符号可解析/可调用，`dlclose` 只减引用；`RTLD_NOLOAD` 未加载
  返回 NULL+错误、加载后返回已有句柄不重新加载；最终卸载后重新 `dlopen` 可重新执行构造
  并调用；旧句柄/旧桩失效属 UB。`dlinfo` 支持 `RTLD_DI_LINKMAP`，其它请求明确报错。
- 解析作用域：显式非 NULL handle 的 `dlsym` 走库自身 + `DT_NEEDED` 递归查找，不进入
  全局 link-map/resolver scope；`RTLD_DEFAULT`/伪句柄按全局/已加载 scope 查找；公开
  `weft_dlsym`/`weft_dlsym_with_signature` 对 `RTLD_NEXT` 始终返回
  `WEFT_ERR_UNSUPPORTED`（无 caller link map；返回地址猜测 self 仅属 guest 侧 box64
  `wrappedlibdl` 内部兼容路径）。

## 7. 运行时：生命周期、线程/TLS、信号、fork、内存、exit

### 7.1 上下文、ABI 与生命周期

- **单例引用计数**：`weft_load` 校验显式 `weft_config` 的 `struct_size`/`abi_version`
  （`WEFT_ABI_VERSION=1`，NULL 填默认）与字段范围；首次成功 load 初始化引擎返回持久
  单例 handle；后续深配置相同（含字符串内容）递增引用计数并返回同一指针；不一致返回
  NULL + `configuration conflict/mismatch` 错误且不影响活动上下文。最后引用 unload 后
  可重新按新配置初始化。
- **持久 handle 复用**：`weft_ctx` 与 core 存储为静态持久对象；卸载后旧指针失效，reload
  复用同一地址代表新实例，**不提供永久 ABA/generation-token 保证**；旧实例的指针在
  reload 后不能区分新旧，属于调用方 UB。
- **状态与清理顺序**：状态字仅 bit0=LIVE、bit1=UNLOADING，无活动引用计数/等待协议。
  `weft_load` 校验 live；`weft_unload` 非最后引用递减计数；最后引用在调用方静默前提下
  置 `UNLOADING`（保持 LIVE 让 teardown 自身 fini/TLS 回调仍可用，同时拒绝新公开
  load/resolve/register 入口；`weft_runtime_ctx_pin` 返回 NOT_INIT，
  `pin_callback` 仅要求 LIVE 供清理期间合法回调），解锁后在无锁状态执行
  `weft_runtime_ctx_teardown`：
  1. `weft_loader_ctx_destroy`：持 loader 锁摘除 per-context state/handles/pending/
     deferred；解锁后 quiesce dl_api ops（等待已拷贝 hook 退出）并释放 `ops.user`
     （`loader_ctx_state` 保持到 engine close/fini 完成以免签名 hook 悬空），逐个
     `weft_dlapi_unregister_handle` + engine `dlclose`（按 refs 循环，失败则停止该 handle
     重试；正常静默前提下引擎直接关闭），释放 handles/st；
  2. `weft_callback_ctx_destroy`：从可见状态摘除/阻断新 resolver/dispatch，等待在途
     state 引用退出，注销 bridge（invalidate）并销毁 registry/state，最后清 engine
     侧 resolver/dispatcher hook；回调期间不持 `g_cb_lock`；
  3. `weft_api_signature_ctx_destroy`：quiesce 在途 ops hook，释放所有 stub closure/
     记录并清空 CIF 缓存；
  4. `weft_fork_state_destroy`（移除 fork state 注册项，不泄漏 atfork 项）与
     `weft_dlapi_error_destroy`（清当前线程槽并 quiesce/释放 dl_api ops/handles）。
  5. `core_release_storage` 调用 engine `cleanup`：`weft_engine_cleanup` 入口在
     `lifecycle_lock` 置 `initialized=0`/`callback_shutting_down=1` 阻止新 root 调用但
     保留 `my_context` 让 teardown 自身/嵌套活动帧可完成；随后在 `weft_teardown_depth++`
     下当前线程 `CallThreadCleanup` → `CallAllCleanup` → 再 drain 当前线程 TLS →
     `closeAllDLOpened` → `e->context=NULL` → `weft_thread_context_end(my_context,
     generation)`（清除 active generation 并按固定 32 项栈批处理 detach 剩余节点）→
     `thread_set_emu(NULL)` → `weft_fini_env_files`/`guest_alloc_fini` →
     `FreeBox64Context` + dynarec cache/updateflags 重置 → `weft_reset_all_helpers` →
     释放受控栈映射 → `weft_teardown_depth--`；释放 callback entries/日志/box64 环境
     恢复/exit policy 恢复/引擎对象。不再执行旧卸载等待/状态机；调用方保证无并发合法
     使用，清理按 best-effort 完成并失效上下文；`weft_runtime_ctx_teardown` 对有效上下文
     返回 `WEFT_OK`，`weft_loader_ctx_destroy` 不回报 per-handle `dlclose` 失败并直接
     释放 loader 状态；不宣称回报 teardown 错误状态，也不留下 torn live 上下文。
  - 清理期间 `weft_dlerror` 可重入；清理线程内重入 `weft_load` 被拒绝并写可读错误而不
    死锁；其它线程并发 `weft_load` 等待 `g_unload_in_progress` 广播后再初始化/附加。
  - **fork 子进程**：`context_atfork_prepare` 按 `load -> state` 锁序；若其它线程正在
    最终 unload，释放双锁后在 `g_state_cond` 等清理完成，再重取复核；当前线程自身在清理
    中 fork 则记录 torn 标志。`context_atfork_child` 接收早期 child-only handler 已重建
    的锁（若未执行则补解锁/重建），复位 unload/in-progress/torn 状态；`torn` 或首次 load
    初始化未完成的 unsafe child 将 context 失效（`g_core=NULL`、state=0、`g_fork_child_unsafe=1`，
    后续 load 拒绝、unload 清理跳过 engine）；正常 child 保留当前线程单个引用并清
    LIVE/unloading 状态，随后统一 `weft_runtime_reset_locks_after_fork` 复位 loader/
    callback/signature/dl_api/engine_bridge/signal/log/registry/fork 锁。正常 child 后续
    可重新 load/使用。
- **错误 TLS**：每线程固定 2 槽（全局/上下文），按 `ctx == NULL` 选择，不按指针建表，
  不创建全局 dl_api 节点；固定文本入口 `weft_error_set_text` 纯 TLS 有界复制。
- **锁序**：状态/load 锁 → 模块锁（loader/callback/signature/dl_api/registry 等同级）；
  禁止持内部锁调用引擎 hook、guest 代码或用户回调。`weft_runtime_lock_order_enter/leave`
  在非 NDEBUG 构建（或 `WEFT_LOCK_ORDER_CHECKS`）启用，abort 于逆序；引擎 hook/回调前
  调用 `weft_runtime_lock_order_require_none`。调试/发布差异与测试见
  `docs/testing.md`。
- **内部 ops quiesce**：`weft_api_signature_set_ops/clear_ops/ctx_destroy` 与
  `weft_dlapi_set_ops/clear_ops/error_destroy` 阻断新 hook 拷贝并等待 `active_ops` 归零
  后才更新/清理并返回，调用方可随后释放 `ops.user`；hook 内同线程重入对应清理 API 会
  自等待（不支持），fork child 复位继承的 active/clearing 计数。这是内部 hook 生命周期
  保护，不是库/上下文卸载协议。

### 7.2 退出策略、cleanup 并发与 DSO/TLS 生命周期

- 默认 `WEFT_EXIT_LINUX`、`_exit`/`_Exit` 三策略直接终止、`WEFT_EXIT_PARK`/
  `WEFT_EXIT_RETURN_ERROR` 语义与公开契约见 `docs/api.md` 2.2 与 `docs/exit.md`。
- `_exit` 策略 `>=0` 直接宿主 `_exit`，跳过 GdbJIT/SerializeAllMapping/CallAllCleanup/
  `endBox64()`；`_Exit` native `GOW` 映射天然跳过；`exit` 在当前线程执行 `CallAllCleanup`
  后调用宿主 `exit(code)`，不调用 `endBox64()` 全局释放，避免与其它翻译线程竞争；同线程
  回调重入 `exit` 直接宿主终止不重跑清理。
- 清理列表与并发：per-ELF/context-wide/quick/每线程 cleanup 表由 `cleanup_mutex` 保护，
  锁内逐项弹出、锁外执行；普通/quick 回调经 `weft_run_guest_cleanup_cb`/
  `weft_run_guest_quick_cleanup_cb` 前后释放/恢复递归 lib-loader 锁，`cleanup_mutex`
  始终锁外；`CallAllCleanup` 进程级 single-owner gate，并发调用者等待在途清理完成，
  同线程回调重入直接返回；`CallQuickCleanup` 按两参数 quick-exit 签名调用；atfork child
  复位 cleanup 锁/gate/owner 标志；所有列表字段访问在锁内，pending/discard/budget helper
  受锁保护，列表变化后通知线程注册表 condvar，移除最后一项释放空表/清 `clean_cap`。
- **TLS 析构与最终范围**：guest `__cxa_thread_atexit_impl` 析构在 owner 线程执行；线程
  退出时 `emuthread_destroy` 在自己的 emu 上 `CallThreadCleanup` 后释放栈/emu 并摘除节点。
  最终 `dlclose`/`weft_unload` 仅在当前线程执行目标 ELF 的 TLS 析构（`weft_dlclose_final_
  targets` 判定真实最终卸载 ELF+wrapped，`CallThreadCleanupForElf` 在 `my_dlclose` 前），
  不代跑其它存活线程析构；引擎/上下文清理也在关闭 DSO 前 drain 当前线程剩余 TLS
  （fini/atexit 中补注册项）。deferred unmap 批处理保证全部 fini 后统一 `FreeElfHeader`
  并处理同批/依赖互注册，详见 6.2。`stress_exit_cleanup` 覆盖 cleanup/finalize 并发，
  `tests/initial/suites/exit/` 覆盖全部退出策略与 TLS/fini 边界（用例表见 `docs/exit.md`）。

### 7.3 线程、TLS 与栈约束

- 任意宿主线程（含引擎初始化前已存在线程）可调用 guest；首次调用懒建 per-thread
  `x64emu_t` 与 guest 栈；支持 guest pthread 创建/join/退出；每线程独立 guest 栈/TLS
  （initial-exec/local-dynamic/global-dynamic 等），每 guest 栈带 guard 页；
  `weft_config.guest_stack_size` 范围 64 KiB..1 GiB（0 默认 32 MiB 并按宿主页对齐）。
- **guest pthread 栈上限**：`WEFT_PTHREAD_STACK_MAX = 1 GiB`，与 `guest_stack_size` 上限
  一致并低于 `int` 范围。64 位 `pthread_attr_setstacksize/setstack` 超限返回 `EINVAL` 不
  修改属性；`pthread_attr_setstack` 自定义栈地址/大小经 attr 辅助表（`AddStackSize`/
  `GetStackSize`/`FreeStackSize`）保存，`my_pthread_create` 校验 `attr_stacksize==0 ||
  > max` 返回 `EINVAL`，外部栈 `own=0` 不归 box64 分配/释放；自有 guarded stack 在创建/
  销毁/失败路径分配/释放。`my_pthread_create`、`my_prepare_thread(size_t)`、GThread/SDL
  创建前同样校验，超限不创建线程/不运行 worker。
- **32 位线程栈（`BOX32=ON`）**：`src/libtools/threads32.c` 对 32 位 attr setstack/
  setstacksize、`my32_pthread_create`、`my32_prepare_thread(size_t)` 在 `size_t -> int`
  转换前同样做 1 GiB/`INT_MAX` 校验，超限返回 `EINVAL`/`EAGAIN`/`ENOMEM`、不残留 attr
  记录；`my32_pthread_create` 失败回滚释放自有栈并保持不发布 `pthread_t`。当前仓库无
  32 位 guest fixture/suite 运行时机制，**仅为 `BOX32=ON` 编译级 + 代码路径校验，不宣称
  32 位 guest 运行时红转绿证据**。
- **失败创建回滚**：`pthread_create` 失败/registry 登记失败时回滚释放 registry node、
  `emuthread_t`/`x64emu_t` 与自有 guarded stack，不残留可被 cleanup 误用的 worker；
  `threads.failed_create_rollback`（外部栈 `own=0`）与
  `threads.failed_create_guarded_rollback`（`RLIMIT_AS` 注入自有栈失败校验 VM 不增长）
  覆盖。
- **emu 与 context/generation 绑定**：每个宿主线程 `x64emu_t` 绑定 `box64context_t` +
  engine generation（线程注册表节点记录 context/generation）；`ensure_emu` 在进入调用/
  loader API 时校验 TLS emu 与当前 generation，不匹配时销毁旧 TLS emu 再懒建新 emu；
  长驻线程池跨 unload/reload 复用不会访问已释放 context。`weft_engine_call` 入口/退出与
  `weft_emu_state_restore` 均复核 context/generation。
- **线程注册表与节点保留**：`weft_thread_node_*` 维护线程/emu 注册；engine cleanup 的
  `weft_thread_context_end`/`weft_thread_detach_nodes` 以固定 32 项栈批处理（无堆分配）
  清理未销毁节点；宿主线程仍存活时保留 `emuthread_t` 节点（emu 置 NULL、context/
  generation 清空）防止 TLS 指针 stale ABA，节点由 owner 线程退出析构或后续 registry
  操作回收；`weft_thread_registry_after_fork` 复位 mutex/cond 并裁剪消失线程节点
  （emu 置 NULL），无分配/无释放。当前简化契约下 cleanup 不等待其它线程 active 调用/
  worker/pending TLS cleanup（调用方必须保证静默），但仍保持节点/emu 生命周期安全。
- **pthread key 生命周期**：key 按需创建，`fini_pthread_helper` 清理当前线程、摘除剩余节点
  并删除/复位 key；重复 init/cleanup 不每代泄漏 key；线程退出对已清理/摘除 emu 安全返回；
  非 glibc key 删除/线程局部值语义或极端并发卡死属已知边界。
- **嵌套深度 guard**：`src/runtime/thread.c` 每线程嵌套深度计数（上限
  `WEFT_THREAD_MAX_NESTING_DEPTH=64`，可配置 1..64）接入 stub → engine dispatch 与
  callback dispatcher：每层 host→guest/guest→host 递增，超限返回 `WEFT_ERR_BUSY` 并写
  上下文可读错误；这不是卸载协商。测试覆盖 `threads.reentrant`、`threads.stack_size_config`、
  `threads.huge_stack_attr`、`threads.stack_attr_boundary`、`threads.failed_create_*`、
  `threads.mt_tls_cleanup_race`、`threads.guest_worker_cleanup`、
  `threads.active_call_then_unload`、`threads.slow_worker_quiesced_unload`（调用方先等
  worker 静默再 unload）、`threads.unload_commit_many_threads` 等。

### 7.4 信号协同

- **公开转发**：`weft_handle_signal` 校验参数/上下文 live，读取缓存转发状态/已解析函数
  表并调用 engine hook；快路径无普通锁/无堆分配/无 `dlopen`/无格式化、无活动 pin；未处理
  时返回 `WEFT_SIGNAL_UNHANDLED` 由调用方转发；参数/上下文错误返回
  `WEFT_SIGNAL_INVALID` 并用固定 TLS 文本写诊断。`weft_load` 预解析并缓存
  `READY/UNAVAILABLE`（失败不重试 `dlopen`，新 load/bridge 成功刷新为 READY）。
- **初始安装与 guest 修改保存**：默认模式保存并安装 `SIGSEGV`/`SIGBUS`/`SIGILL`/
  `SIGABRT` 四个同步异常 engine handler；`host_dispatch_signal=1` 不安装自身 handler、
  不保存同步异常原 handler。guest 经 `my_sigaction`/`my_signal`/`rt_sigaction` 修改其它
  信号时，首次覆盖前保存宿主原 disposition 并记录 Weft 最后写入 disposition（
  `MAX_SIGNAL+1` 表、`weft_embed_orig_seq` seqlock 供 handler 无锁读、`weft_embed_lock`
  保护配置写入）；guest 自定义 handler 安装 wrapper，`SIG_DFL`/`SIG_IGN` 直接写入。
- **条件恢复**：卸载由 `fini_signal_helper`/`weft_embed_restore_all` 仅当前内核
  disposition（`sa_flags`/`sa_mask`/`sa_restorer`/handler，含 `SA_SIGINFO+NULL`）与 Weft
  最后写入完全匹配时才恢复宿主原 disposition；未涉及信号保持宿主设置，宿主在 load 后自行
  替换的 handler 不被覆盖；`FreeBox64Context` 嵌入模式不再统一重置 `SIG_DFL`；fork
  child 复位 `weft_embed_lock`。
- **链式转发与 host_dispatch**：仅引擎内部 handler/`EmitSignal` 在无 guest handler、
  非 guest 故障或无法处理时调用 `weft_signal_chain_host` 转发宿主原 handler（跳过 Weft
  自身 handler 防递归）；默认模式优先已保存原 handler，`host_dispatch_signal=1` 优先
  实时查询宿主 disposition（仅 live 为 Weft 或查询失败回退已保存）；`SA_SIGINFO` 始终
  收到非 NULL `siginfo_t`/`ucontext_t`；普通 handler 按信号调用、`SIG_IGN` 不调用、仅
  确认 `SIG_DFL` 才 unblock 后 `raise`，`SA_RESETHAND` 先重置 `SIG_DFL`。公开
  `weft_handle_signal` 不走内部链式回退，返回 `UNHANDLED` 交调用方/宿主。
- **EmitSignal/ucontext**：`weft_signal_fill_host_ucontext` 以 `getcontext` 为基底，按
  guest emu 状态填 x86_64/LA64 PC/RSP/GPR 合成 host `ucontext_t`，其它宿主保留合法 host
  上下文；guest `SA_SIGINFO` handler 路径提供 guest x86_64 `ucontext`。诊断日志输出 guest
  PC 对应 ELF 路径、符号与偏移。
- **异步安全边界**：见 3.4 与 `docs/api.md` 3.6；明确不把内部 `thread_get_emu` 锁/
  配置生命周期标志/日志/guest 信号循环宣称为完全 async-signal-safe，也不因公开快路径
  无锁而改变调用方在信号 handler 内调用生命周期/加载 API 的限制。

### 7.5 fork / atfork / zygote

- 继承 box64 对 guest `fork`/`vfork`/`clone`、guest `pthread_atfork`、TLS/栈/tid 更新与
  子进程锁复位支持；`vfork` 按 box64 fork+waitpid 语义并文档化。
- **root Weft atfork（不可变快照、无新堆分配）**：
  - context/engine/box64 context/custommem/signal/cleanup atfork 以及 fork proxy 均经
    `pthread_once`/初始化路径只注册一次，重复 load/unload 不累积旧回调；`weft_load` 在取
    `g_load_lock` 前注册一次性 child-only 早期复位 handler，首次 load 期间若另一线程 fork，
    child 先复位 context load/state/cond 锁与 lock-order TLS，避免继承锁死。
  - `src/runtime/fork.c` 使用全局 `g_fork_lock` 保护 `g_states` 与不可变引用计数
    `fork_snapshot`；注册/注销在锁内分配并发布新 snapshot（旧 snapshot 引用计数减到 0 时
    正常 free；atfork 阶段丢弃的引用仅 retire 到 `g_retired_snapshots`，由后续非 fork
    注册变更统一 flush，不在 prepare/parent/child free）。每个 fork 线程用 TLS 保存本次
    snapshot 引用：prepare 只加锁 acquire 引用并执行匹配活跃 entry 的用户 prepare 回调
    （锁外），parent/child 只读不可变 snapshot 执行回调并释放引用，**不调用
    `malloc`/`free`、不复制 snapshot**；并发 fork 在各自 TLS 独立。prepare 中若发现上次
    失败 fork 遗留 TLS 引用，仅 retire 不 free。回调顺序按注册逆序 prepare、注册顺序
    parent/child，用户回调在所有内部状态复位后最后执行（late dispatcher）。
  - 注册顺序：早期 child-only 复位 → box64 内部 atfork → fork proxy → context atfork →
    late user dispatcher；prepare 逆序、parent/child 正序。`context_atfork_prepare` 按
    `load -> state` 锁序，遇其它线程在最终 unload 时释放双锁在 condvar 等待完成再重取
    （避免清理线程重入 load 与 fork 持 load 锁死锁），自身清理中 fork 记录 torn；
    `fork_proxy_prepare` 持 `g_fork_lock` 跨 fork，parent 更新 pid 并解锁，child 重建
    锁并 `fork_state_child_locked` 清零 worker/递增 generation/reset counter。
  - child 仅保留当前线程：正常 fork 保留单个 context 引用并清除卸载状态；torn/unsafe
    child 失效 context（`g_core=NULL`、state=0、unsafe 标记），后续 load 拒绝、unload
    跳过 engine cleanup 并返回 BUSY；继承的 teardown 在 guest fini 返回后提前停止。
  - **非静默 fork 限制**：prepare 只串行 context load/state 与 fork registry，不静默
    loader/callback/signature/registry/engine 等全部模块；其它线程正在执行 guest 原生
    操作、外部库锁、模块链表半更新或 guest fini 时 fork，child 可能继承不一致状态（child
    会复位内部锁但不修复数据一致性）。完整一致快照需在 Weft API/guest 调用静默点 fork
    或进程隔离；该限制为明确文档边界。
- **box64 guest atfork 表并发保护**：
  - `my_context->atforks` 表由 `my_context->mutex_tls` 保护（fork child 的 box64 context
    host-fork handler 会重建该锁）；`weft_atfork_add()` 在锁内解析 owner ELF 并扩容/
    追加条目；`weft_atfork_remove_owner()` 与 `weft_atfork_detach_elf()`（库最终卸载前）
    在锁内移除条目；`library.c` 调 `weft_atfork_detach_elf` 同时在同锁中从 context ELF
    表摘除目标；注册/卸载与 fork 遍历并发不越界/UAF。
  - 遍历方 `x64int3.c::x64emu_fork`/`wrappedlibc.c` 使用
    `weft_atfork_snapshot_take()` 在表锁内 `box_malloc` 复制快照、解锁后再执行 guest
    prepare/parent/child 回调，**不持表锁调用 guest 回调**；fork 失败不运行 parent/child
    回调并释放快照；parent 回调后保持父表；child 侧
    `weft_atfork_snapshot_install_in_child()` 为子进程 context 安装独立的可变表副本
    （在回调内新注册/扩容不破坏本次不可变快照），并**直接丢弃继承的旧表指针/容量，不检查
    也不释放该旧表**（父进程并发注册可能使其撕裂/悬空，子进程资源随 exit/exec 丢弃，
    属明确 child 生命周期残留边界）。snapshot 分配失败 fail-closed 清空子表并返回错误。
  - 回归：`tests/unit/runtime/test_fork.c`（单次注册/顺序/注销/并发注册与 fork/预分配
    atfork 无堆分配 `test_preallocated_atfork_no_heap`/重入 red 测试）、
    `tests/initial/suites/fork/`（`fork.atfork_concurrent_register_unload_fork` 300 次注册
    + 并发 fork + 卸载移除、`fork.atfork_single_registration`）、
    `tests/stress/exit/stress_fork_atexit_core.c` 与 `loader.atfork_release`/
    `loader.atfork_nodelete`/`loader.atfork_refs`。
  - root fork proxy 的 retired snapshot 延迟 free 残留：prepare/parent/child 不 free；
    失败 fork 或并发 fork 丢弃的引用留待下一次 registry 变更（或进程退出）释放，边界是
    短暂延迟回收而非并发访问悬垂内存；测试覆盖预分配无堆与并发 fork。

### 7.6 内存边界、`madvise`/`brk` 与 TOCTOU

- **非安全沙箱前提**：guest/host 共享同一 Linux 进程地址空间，可读写可访问内存；Weft
  内存规则只防止 guest 经 libc/syscall 路径误伤宿主映射，不是恶意代码隔离/安全沙箱。
  不可信代码隔离需独立进程/地址空间（容器/namespace/seccomp/VM 属部署建议）。
- 保留 box64 高地址 guest 区（如 `0x7fff00000000`/`0x3f00000000`）与 `custommem`/
  `guestalloc`；`src/runtime/memory.c` 是纯策略/归一化辅助，实际边界由 box64
  `custommem.c`/`wrappedlibc.c` 的 `guestmem_*`/保护树执行。
- `mmap`/`mprotect`/`munmap`/`mremap`/`brk`：`MAP_FIXED`/`MAP_FIXED_NOREPLACE` 经
  `guestmem_guest_mmap_fixed_allowed` 拒绝覆盖宿主/非 guest 映射（部分重叠 host 失败且
  不改内容；未映射 span 仅允许 guest 窗口内）；`MREMAP_FIXED` 对旧/新地址分别校验；
  `mprotect`/`munmap` 经 `guestmem_guest_memory_allowed` 验证并同步保护树/`memprot` flags；
  越界/非法请求返回明确失败（guest 路径主要 `EPERM`/`EINVAL`；内部策略 helper 以
  `WEFT_ERR_CONFLICT` 表示 host overlap），不静默成功/不返回野指针。
- **`madvise`/`posix_madvise`**：
  - 统一入口 `weft_guest_madvise` 对所有 advice、所有支持宿主页大小执行同一套逐 guest
    4 KiB 页两阶段校验：先拒绝未按 guest 4K 对齐/不支持 advice/地址长度溢出/非法或非
    power-of-two/非 guest 页倍数的宿主页大小（fail-closed `EINVAL`，不保留直接 host
    `madvise` 弱路径）；再经 `guestmem_guest_memory_allowed` 确认 guest 自有/逻辑保护；
    宿主私有匿名/共享/堆/栈/libc/ELF/`MEM_*` 区域在锁内逐页校验前拒绝，不修改内容。
  - 锁内第一阶段逐 guest 页确认 owned/逻辑保护、非 ELF/file、私有匿名可写或共享 guest；
    任一失败返回 `EPERM`/`EINVAL` 且整段不修改；第二阶段 `MADV_DONTNEED`（及
    `MADV_DONTNEED_LOCKED`）对确认的私有匿名可写页逐页 `memset` 清零、共享 guest 映射
    按 native 语义保留内容不清零；非 DONTNEED advice 先确认宿主页对齐（16 KiB 下跨页/
    部分 host 页 `EINVAL`），再调用 host `madvise`（4 KiB 对齐等价，逐 guest 页已校验）。
    混合 file/ELF 或只读/未跟踪页整段拒绝不部分破坏；`length==0`+已知 advice 成功，未知
    advice/未对齐返回 `EINVAL`；`posix_madvise` 映射 POSIX 建议，其它 `EINVAL`。
  - 回归：`memory.madvise_host_*`、`memory.madvise_guest_allowed`、
    `memory.madvise_guest_edges`、`unit_runtime_memory` 的
    `test_madvise_4k_branch`（临时切 `box64_pagesize=4096` 覆盖逐页校验、私有清零、宿主
    拒绝、ELF/file 拒绝、非对齐 advice 与非法页大小 fail-closed）。
- **`brk` 页保护**：arena 以 `PROT_NONE` 预留，按宿主页随 brk 增长增量 RW、收缩回收
  PROT_NONE；保护变更在 `mutex_mmap -> mutex_prot` 下两阶段（先逐页 `mprotect` 记录原
  host 保护，全部成功后统一提交保护树/`memprot`/`memprot_guest` 并更新 `guest_brk_cur`；
  任一失败逆序恢复 host 保护并返回错误，保护树/brk 保持不变）；只操作精确 brk 页，跳过
  guest `MAP_FIXED`/重映射页、线程栈与 ELF；越出当前 brk 读写触发受控 SIGSEGV
  （`memory.brk_oob_*`/`memory.brk_shrink_guard_*`/`memory.brk_fixed_remap_shrink`）。
- **TOCTOU**：`guestmem` 记账/保护树/`/proc/self/maps` 读取与内核 `mmap`/`mprotect`/
  `munmap`/`madvise` 非原子；多线程并发修改同一范围存在 TOCTOU 窗口，保护不是安全边界；
  恶意 guest 可直接访问共享地址空间宿主可访问内存。
- 所有权：guest 分配的内存/字符串由 guest 分配器释放，宿主分配并传入的内存同理；`inout`
  指针仅在调用期间有效，跨回调/异步线程由调用方保证生命周期。

### 7.7 卸载与清理边界

- **调用方顺序责任**：最后一次 `weft_unload`/最终 `dlclose`/`weft_unregister_hostfunc`
  与其它线程 guest 调用/回调/信号处理重叠属 UB；不提供活动 pin、在途等待、
  `WEFT_ERR_BUSY` 卸载协商或永久零返回兜底。保留合法并发下的内部锁/引用计数安全与
  `UNLOADING`/closing 状态阻止新公开入口，teardown 自身 fini/TLS 回调经
  `pin_callback`/`allow_unloading` 合法执行。
- **清理顺序**：loader 关闭/guest fini/TLS（callback resolver/dispatcher 仍有效）→
  callback bridge/registry/hook 清理（旧桥失效 UB）→ signature stub/closure/CIF 清理
  （旧桩失效 UB）→ fork/dl_api/error 清理 → engine cleanup（当前线程 TLS/cleanup/
  closeAllDLOpened/thread context end/emu detach/context free）。在状态锁外执行，cleanup
  回调前释放内部锁；guest fini 内重入 `weft_dlerror`/安全拒绝的 `weft_load` 不死锁。
- **关闭失败保留**：只有 engine `dlclose` 成功后才释放/迁移/失效相关桩与 bridge；失败
  恢复 handle/正常解析可见性与既有桩。旧句柄/旧桩成功后失效（UB），不访问已解除映射
  内存；测试只验证合法顺序、资源释放与 reload，不将 UB 误用断言为安全返回/不崩溃。
- **持久 handle/错误/桩资源**：单例地址 reload 复用不提供永久 ABA token；错误为线程局部
  2 固定槽（不按伪造指针建全局节点）；调用桩为普通 per-stub libffi closure，签名解析/
  CIF 缓存（64 项 LRU，key ≤16 KiB）按引用计数回收，无永久 trampoline 池/RWX/固定闭包
  上限；信号快路径与内部边界见 7.4。
- **最终验收/验证入口**：`ctest --test-dir build --output-on-failure -R
  'signal_forward|runtime_thread|runtime_memory|runtime_fork'`、`tests/initial/suites/
  {signals,memory,threads,exit,loader,fork,registry,callbacks}/run.sh`、
  `build/tests/sanitizer/stress_exit_cleanup`、`tests/spikes/run_root_build_smoke.sh build`
  等；完整矩阵、消毒器 SKIP 规则与最新结果由 `docs/testing.md`、`docs/acceptance.md`、
  `docs/real-browserengine.md` 维护（本任务不提前宣称未执行的最终验收结果）。

## 8. TDD 测试分层

| 层级 | 位置 | 目标 | 运行方式 |
| --- | --- | --- | --- |
| unit | `tests/unit/**/test_*.c` | 纯模块与算法（签名解析/布局/ABI 分类/注册表/loader 策略/上下文/fork/engine 加载与协议等），链接 `weft_core`；mock engine 覆盖故障与生命周期 | `ctest --test-dir build --output-on-failure -R <name>` |
| spike | `tests/spikes/` | 机制可行性验证（libffi closure、box64 基线、callback bridge、NBL 行为对照、真实库/dynarec 探针） | 对应 shell/c 程序 |
| initial | `tests/initial/` | 端到端 guest `.so` + 宿主 runner，逐 case fork 隔离，覆盖加载/ISA/ABI/回调/loader/线程/信号/内存/fork/exit/registry/callbacks；per-case 超时/进程组清理、受控 `TMPDIR` 与 `--self-check` | `tests/initial/run_all.sh` 或单 suite `run.sh`（`--all` 追加 compat/real/perf/packaging/legacy 验收） |
| real / browserengine | `tests/real/`（及 `tests/compat/`、`tests/perf/`） | 真实 `libbrowserengine-x86_64.so` 接入 smoke/soak、性能与迁移兼容 | 对应脚本（环境缺失显式 `[SKIP]`，不计真实通过） |
| sanitizer / stress | `tests/sanitizer/`、`tests/stress/<domain>/` | ASan+UBSan/TSan 合法并发/透明性/关闭失败回归与按领域 stress；mock engine/纯 Weft 路径替代未插桩引擎依赖 | `tests/sanitizer/run_sanitizers.sh`；细节见 `docs/testing.md` |

基础设施契约：CTest 为每个单元测试设置 `TIMEOUT` 与 `SKIP_RETURN_CODE=77`，缺引擎/
`zig` 输出可审计 `[SKIP]` 原因并以 77 退出不计 PASS；`tests/initial/run_all.sh
--self-check` 校验正向/篡改负向与真实 suite `--tamper`；打包符号/依赖精确校验结果见
`packaging/verify_package.sh` 与负向夹具 `tests/packaging/verify_package_selftest.sh`。
