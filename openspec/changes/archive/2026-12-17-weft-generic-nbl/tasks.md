# Tasks

## 执行规则与 subagent 自包含上下文

### 1. 必读文件（任何任务开始前先读）

所有路径相对仓库根 `/home/wgq/workspace/weft`：

- 动机与范围：`openspec/changes/weft-generic-nbl/proposal.md`
- 技术决策与接口契约：`openspec/changes/weft-generic-nbl/design.md`（重点 D1–D8，尤其 D5 退出、D6 fork/dlclose/信号/内存、D7 TDD 与构建约定、D8 API 头文件契约基线）
- 能力行为规格：`openspec/changes/weft-generic-nbl/specs/weft-runtime/spec.md`、`weft-loader/spec.md`、`weft-signature-abi/spec.md`、`weft-host-bridge/spec.md`
- 本任务的完整任务块（依赖/文件所有权/验收命令）

### 2. 环境与固定事实

- 机器：LoongArch64（LA64）、Loongnix 25、gcc 14.2、glibc 2.43、libffi 3.4.8（`/usr/include/loongarch64-linux-gnu/ffi.h`，`FFI_CLOSURES=1`）、zig 0.17.1（`/usr/local/bin/zig`）。
- box64 源码：git submodule `third_party/box64`，来源 `https://github.com/forgequanta/box64.git`（本地副本 `/home/wgq/workspace/box64`），基线 commit `f9d704df57af33b0c4409cb00e9ef4cb46a2e648`。`third_party/box64/**` 是单写者串行链，除声明拥有 box64 修改权的任务外禁止写入。
- 参考资源（只读）：NBL SDK 0.8.53 可放在 `/tmp/opencode/nbl-ref/nbl-0.8.53`（下载地址 `https://ftp.loongnix.cn/nbl/early_access/nbl-0.8.53.tar.gz`，sha256 `06d0ab1fb32bd5475b707299cb48405178b94bd9aab7a5960bfbd9126ff0d635`；二进制在 Loongnix 25 上运行需遵循 `loong-apps/scripts/baidunetdisk-8.11.2/nbl-bridge/tools/prepare_dev_sdk.py` 的 dev 兼容流程或使用 `/opt/baidunetdisk/nbl/` 的 dev 运行时）；真实库 `/opt/baidunetdisk/libbrowserengine-x86_64.so`；guest 系统库 `/usr/gnemul/lat-x86_64/`；现有生成式 shim 参考 `/home/wgq/workspace/loong-apps/scripts/baidunetdisk-8.11.2/nbl-bridge/`（只读/不改其二进制）。禁止复制/分发龙芯 `libnbl.so`、`libbox64-shared.so`。
- 不依赖 `libbox64.so`；weft 产物只包含 `libweft.so` + `libweft-engine.so` + `include/weft.h`。

### 3. 构建与测试约定（消除共享文件冲突）

- 根 `CMakeLists.txt` + `cmake/WeftSources.cmake` 使用 `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)` 自动收集 `src/**/*.c` 构建 `weft_core`/`libweft.so`；`cmake/WeftTests.cmake` 自动把 `tests/unit/**/test_*.c` 注册为 CTest（可执行文件链接 `weft_core`）。
- 后续任务只新增自己目录中的源文件/测试文件，**不得编辑根 `CMakeLists.txt`、`cmake/*.cmake`、`include/weft*.h`**；如接口确需扩展，在完成报告中标注并留待对应契约/集成任务汇总。
- 标准命令：`cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo`；`cmake --build build -j`；`ctest --test-dir build --output-on-failure -R <正则>`；初始测试 `tests/initial/run_all.sh`；单 suite `tests/initial/suites/<name>/run.sh`。
- 引擎构建产物约定：任务 2.2 负责使 `build/libweft-engine.so` 可被根构建/测试使用；`libweft.so` 通过 `$ORIGIN` RPATH 或显式 dlopen 加载它。box64 任务的验证命令可调用 `tests/spikes/` 下的脚本，脚本应自动定位 `build/libweft-engine.so` 或 `build/box64/`。
- 初始测试约定：每个 suite 目录包含 `run.sh` 与 guest/host 源文件；`run.sh` 返回 0 且输出 `[PASS] ...` 为通过，支持 `--compile` 仅编译夹具；guest `.so` 用 `zig cc -target x86_64-linux-gnu -shared -fPIC ...` 构建；每个 case 使用宿主 `fork` 隔离，检查退出码/信号/fd；`run_all.sh --self-check` 验证篡改期望值会 FAIL。

### 4. 任务执行、TDD 与回报

- **TDD 规则**：实现任务前先确认对应测试契约/单元测试已存在且处于失败（红）状态；实现最小代码使其通过（绿）；最后重构并重跑回归。禁止先实现后补测试；纯脚手架/文档任务除外。
- **派发规则**：`依赖` 是本任务的前置任务 ID；只有所有依赖都完成（或对应红测已就绪）后才能派发。无依赖或依赖已满足的任务可同时派发给不同 subagent。
- **文件所有权**：只修改本任务列出的路径。并行任务文件不重叠才可同时执行；共享文件由前置契约任务创建，集成任务汇总接入。
- **box64 串行链**：`third_party/box64/**` 为单一 git submodule 工作树，所有修改它的任务按以下显式串行链执行（后一个依赖前一个）：  
  `2.1 → 2.2 → 2.3 → 2.4 → 2.6 → 4.5 → 4.6 → 5.3 → 6.2b → 6.3b → 6.4b → 6.5b`  
  其余任务不触碰 `third_party/box64/**`，可与该链并行。box64 任务完成后需在 fork 分支提交补丁并报告子模块 commit。
- **无上下文 subagent 交付要求**：每个任务完成后报告：任务 ID、修改文件清单、运行的验收命令及完整结果（PASS/FAIL 计数）、新增/变更的接口或假设、未解决阻塞；若任务要求更新文档或测试，必须实际写入对应文件。

## 1. 契约、脚手架与测试基础设施

- [x] **1.1 初始化仓库脚手架与 box64 submodule** — 验收：`git submodule status` 显示 `third_party/box64` 固定在 `f9d704df57af33b0c4409cb00e9ef4cb46a2e648`，且 `cmake -S . -B build`、`cmake --build build -j` 成功生成占位 `build/libweft.so`。
  - 依赖：无
  - 文件所有权：`.gitmodules`、`third_party/box64`（gitlink）、`CMakeLists.txt`、`cmake/WeftSources.cmake`、`src/build_stub.c`、`THIRD-PARTY-NOTICES.txt`、`.gitignore`
  - 实现要点：添加 submodule 并 checkout 固定 commit；根 CMake 设置 C11/ASM、`-fPIC -fvisibility=hidden`、`weft_core` 静态/对象库（glob `src/**/*.c`）、`libweft.so` SHARED（先链接 placeholder）、可选 `if(EXISTS cmake/WeftTests.cmake) include(...)`；创建 `.gitmodules` 远端 URL，记录 box64 LICENSE/THIRD-PARTY 声明；不要改 box64 源码。
  - 验证命令：`git submodule status && cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build -j && test -f build/libweft.so`

- [x] **1.2 定义公开/内部 API 契约头与版本脚本骨架** — 验收：`gcc -std=c11 -Wall -Werror -Iinclude -fsyntax-only tests/spikes/api_header_smoke.c` 通过且 `gcc -shared -fPIC -Wl,--version-script=weft.map -x c /dev/null -o /tmp/weft_map_test.so` 成功。
  - 依赖：`1.1`
  - 文件所有权：`include/weft.h`、`include/weft_engine.h`、`include/weft_types.h`、`weft.map`、`tests/spikes/api_header_smoke.c`
  - 实现要点：严格按 `design.md` D8 原型实现头文件（含 `#ifdef __cplusplus extern "C"`、include guards、`stddef.h/stdint.h/signal.h/ucontext.h` 依赖）；`weft.map` 仅全局导出 `weft_*` 与 `weft_engine_*`，其余 `local:*`；写一个仅包含头并取函数地址的 smoke 源文件验证 `-Wall -Werror`。
  - 验证命令：`gcc -std=c11 -Wall -Werror -Iinclude -fsyntax-only tests/spikes/api_header_smoke.c && gcc -shared -fPIC -Wl,--version-script=weft.map -x c /dev/null -o /tmp/weft_map_test.so`

- [x] **1.3 建立 TDD 测试基础设施与 dummy suite** — 验收：`tests/initial/run_all.sh --self-check` 返回 0 并输出 `[PASS]`；runner 使用篡改期望的负向自检时输出 `[FAIL]` 且返回非 0。
  - 依赖：`1.1`
  - 文件所有权：`tests/initial/common.h`、`tests/initial/run_all.sh`、`tests/initial/build_guest.sh`、`tests/initial/README.md`、`tests/initial/suites/dummy/**`、`cmake/WeftTests.cmake`
  - 实现要点：`run_all.sh` 自动发现 `tests/initial/suites/*/run.sh`，支持 `--self-check`、单 suite、退出码/信号/fd 检查与 `--no-fork` 调试；`build_guest.sh` 用 `zig cc -target x86_64-linux-gnu -shared -fPIC` 编译 guest；`WeftTests.cmake` 注册 `tests/unit/**/test_*.c` 为 CTest 目标并链接 `weft_core`/include 目录；写 dummy suite 和负向自检（篡改一个期望值必须 FAIL）。不要修改 `tests/initial/suites/` 其它任务目录。
  - 验证命令：`cmake -S . -B build && cmake --build build -j && tests/initial/run_all.sh --self-check`

- [x] **1.4 基础加载与负向路径 guest suite 测试契约（红）** — 验收：`tests/initial/suites/basic/run.sh --compile` 与 `tests/initial/suites/negative/run.sh --compile` 返回 0（可编译发现），端到端运行当前为红/待实现并记录红证。
  - 依赖：`1.2`、`1.3`
  - 文件所有权：`tests/initial/guest_basic.c`、`tests/initial/suites/basic/**`、`tests/initial/suites/negative/**`
  - 实现要点：guest 导出 `hello`（返回 `"hello from x86_64"`）、`add(int,int)`、返回/释放字符串函数；basic suite 覆盖 `weft_load(NULL)`、`weft_dlopen`、`weft_dlsym_with_signature("pFv"/"iFii")`、结果断言、errno 透传边界、重复 dlopen/dlclose；negative suite 覆盖未知符号（NULL+dlerror 非空）、缺失 `.so`、非法签名、NULL 参数、错误句柄；先只提交测试与编译验证。
  - 验证命令：`tests/initial/suites/basic/run.sh --compile && tests/initial/suites/negative/run.sh --compile`

- [x] **1.5 x86 指令/ISA guest suite 测试契约（红）** — 验收：`tests/initial/suites/isa/run.sh --compile` 可编译发现，当前运行失败或对可选扩展输出 `[SKIP]` 并有原因记录。
  - 依赖：`1.2`、`1.3`
  - 文件所有权：`tests/initial/guest_isa.c`、`tests/initial/suites/isa/**`
  - 实现要点：按原计划测试矩阵编写确定性 guest 函数：整数算术/移位/标志位、符号扩展、SSE/SSE2/SSSE3/SSE4（含 `-msse4.2`）、x87/long double、SIMD、原子操作（8 线程 100k）、字符串/内存/rep、TLS 四模型、switch/间接调用/setjmp-longjmp、malloc/fopen/pthread；golden 值固定或 LoongArch 原生对照，避免时间依赖；可选 AVX/CRC 标记 SKIP。
  - 验证命令：`tests/initial/suites/isa/run.sh --compile`

- [x] **1.6 架构、API 与测试文档** — 验收：按 `docs/architecture.md`、`docs/api.md`、`docs/testing.md` 中记录的构建/测试命令原样执行成功，文档包含所有公开 API 与限制。
  - 依赖：`1.2`、`1.3`
  - 文件所有权：`docs/architecture.md`、`docs/api.md`、`docs/testing.md`
  - 实现要点：architecture 说明动态库/两层 API/box64 submodule/engine target/线程/信号/fork/内存模型；api 文档列出 D8 原型、错误码、退出策略、`weft_dlsym` 原始地址不可直接调用、guest/host 内存共享与 FreeStr 所有权、卸载静默要求；testing 文档记录 TDD 红绿流程、suite 契约、负向自检与 `cmake/ctest/initial runner` 命令。

## 2. box64 引擎基线、Exit 复现与修复（box64 串行工作流）

- [x] **2.1 构建基线盒与机制 spike** — 验收：`tests/spikes/run_baseline.sh` 返回 0；`docs/spikes/box64-baseline.md` 记录 commit/编译命令/libffi closure 验证结论和基线 guest 调用输出。
  - 依赖：`1.1`
  - 文件所有权：`docs/spikes/box64-baseline.md`、`tests/spikes/ffi_closure.c`、`tests/spikes/run_baseline.sh`
  - 实现要点：用 `cmake -S third_party/box64 -B build/box64 -DLIBBOX64=ON -DLARCH64_DYNAREC=ON` 构建基线（若 out-of-source 失败记录实际可用命令，勿改源码）；用简单 x86_64 hello/add `.so` 验证 libbox64；编译 `ffi_closure.c` 验证 LoongArch64 `ffi_closure_alloc`+`ffi_prep_closure_loc` 与 `ffi_call`；保存命令/环境/结果到 spike 文档。
  - 验证命令：`tests/spikes/run_baseline.sh`

- [x] **2.2 新增独立 `weft-engine` target 与最小引擎 API** — 验收：`tests/spikes/engine_smoke` 返回 0（x86_64 `add`/`hello` 正确）；`nm -D --defined-only build/libweft-engine.so` 仅出现 `weft_engine_*` 导出；`ldd build/libweft-engine.so` 不含 `libbox64.so`/NBL 库。
  - 依赖：`1.2`、`2.1`
  - 文件所有权：`third_party/box64`（fork 提交：`libweft/**`、`CMakeLists.txt`）、`tests/spikes/engine_smoke.c`、`tests/spikes/run_engine_smoke.sh`
  - 实现要点：在 box64 fork 新增独立 target（编译 `mainobj` + 新 `weft_support`，不编译 `libbox64.c`/`libpython_*`，不链接 `libbox64`；`weft_support` 以 `WEFT_EMBEDDED` 宏/等价方式复用 `no_main_elf`、信号与栈适配）；在 `libweft/` 实现 D8 的 `weft_engine_init/cleanup/dlopen/dlsym/dlclose/dlinfo/dlerror/call` 与 `weft_guest_regs` 映射；将产物输出到 `build/libweft-engine.so`；此阶段保留未修改 `my_exit` 供 2.5/2.6 红绿对照。
  - 验证命令：`tests/spikes/run_engine_smoke.sh`

- [x] **2.3 引擎配置隔离、日志与错误接口** — 验收：`tests/spikes/config_env.sh` 通过：宿主 `LD_LIBRARY_PATH`/`BOX64_*` 快照不变、dynarec=0/1 均能调用 guest、`weft_engine_dlerror` 返回可读错误、`nm -D` 导出面不变。
  - 依赖：`2.2`
  - 文件所有权：`third_party/box64`（fork 提交：`libweft/**`）、`tests/spikes/config_env.sh`
  - 实现要点：`weft_engine_config` 支持 library_paths/dynarec/trace/log_path/exit_policy/host_dispatch_signal/guest_stack_size；路径解析使用显式配置，不修改宿主 `environ`/`LD_LIBRARY_PATH`；实现线程安全错误缓冲与日志路径打开；校验版本脚本只导出 `weft_engine_*`。
  - 验证命令：`tests/spikes/config_env.sh`

- [x] **2.4 回调 bridge 机制最小 spike** — 验收：`tests/spikes/run_callback_bridge.sh` 通过（guest 用原始宿主函数指针调用标量宿主函数并返回正确值）；`docs/spikes/callback-bridge.md` 记录 `AddBridge + addAlternate` 方案/限制。
  - 依赖：`2.3`
  - 文件所有权：`third_party/box64`（fork 提交：`libweft/**`）、`tests/spikes/callback_bridge.c`、`tests/spikes/run_callback_bridge.sh`、`docs/spikes/callback-bridge.md`
  - TDD：先写最小失败 guest 回调测试（host 返回 `x*10+7`，多线程/重入最小场景），再用 `AddBridge` 生成 x86 bridge、`addAlternate(host_entry, bridge)` 映射并在 interpreter/dynarec 下验证；记录 unregister 移除限制。
  - 验证命令：`tests/spikes/run_callback_bridge.sh`

- [x] **2.5 Exit 基线崩溃复现（TDD 红）** — 验收：`tests/initial/suites/exit_legacy/repro.sh` 预期退出非 0 或超时，并在输出/`docs/spikes/exit-legacy-repro.md` 记录崩溃栈/信号或超时证据；`--no-crash` 模式下不误报 PASS。
  - 依赖：`1.3`、`2.1`
  - 文件所有权：`tests/initial/suites/exit_legacy/**`、`tests/baseline/**`、`docs/spikes/exit-legacy-repro.md`
  - TDD：先写多线程 guest 驱动库（4–8 线程持续执行翻译循环/内存操作，barrier 后一个线程调用 `exit(42)`）与宿主 runner；构建未修改 `my_exit` 的基线（`tests/baseline/build_legacy.sh`，可用基线 libbox64 或 2.2 之前的 engine 源）；断言基线崩溃/超时；若简单循环不稳定，按 design 风险增加线程数、`malloc/free` 竞争、atexit 调用 guest、dynarec 压力。
  - 验证命令：`tests/initial/suites/exit_legacy/repro.sh`

- [x] **2.6 Exit 策略修复（TDD 绿）** — 验收：`tests/initial/suites/exit/run.sh` 全 PASS（多线程 `exit(42)` 正常退出码 42 无 SIGSEGV、`_exit(43)`/`_Exit(44)` 跳过 atexit 且退出码正确、guest atexit 执行一次、atexit 重入、宿主并发调用、`PARK`/`RETURN_ERROR` 显式策略）；且 2.5 基线红证仍保留在 `docs/spikes/exit-legacy-repro.md`。
  - 依赖：`2.5`、`2.4`、`2.2`、`2.3`、`1.3`
  - 文件所有权：`third_party/box64`（fork 提交：`libweft/**`、`wrappedlibc.c`）、`tests/initial/suites/exit/**`、`docs/exit.md`
  - 实现要点：按 design D5 实现默认 `WEFT_EXIT_LINUX`：`my_exit` 调 `CallAllCleanup(emu)` 后 `exit(code)`，不调用 `endBox64()`/不卸载等待；`my__exit` 直接 `_exit(code)`；核对 `_Exit`/`_exit` wrapped 符号映射；`PARK` 用 nanosleep 循环不清理；`RETURN_ERROR` 记录错误并返回；更新 exit 文档。
  - 验证命令：`tests/initial/suites/exit/run.sh && test -f docs/spikes/exit-legacy-repro.md`

- [x] **2.7 ABI/变参/长双精度 NBL 行为与 libffi 能力 spike** — 验收：`tests/spikes/nbl_probe.sh` 与 `tests/spikes/ffi_abi_spike.c` 可重复运行；`docs/spikes/abi-nbl.md` 给出 `V/A/D`、结构体/位域、libffi closure 边界的实测结论与对 3.4/3.5/4.4 的决策。
  - 依赖：`1.2`、`1.3`、`2.1`
  - 文件所有权：`docs/spikes/abi-nbl.md`、`tests/spikes/ffi_abi_spike.c`、`tests/spikes/nbl_probe.sh`
  - 实现要点：先检查/解压 NBL SDK 到 `/tmp/opencode/nbl-ref/nbl-0.8.53`，若二进制在 Loongnix25 不兼容则按 `loong-apps/scripts/baidunetdisk-8.11.2/nbl-bridge/tools/prepare_dev_sdk.py` 或 `/opt/baidunetdisk/nbl` dev runtime 运行，不改/不复制 NBL 二进制入 weft；探测 `dlsym_with_signature`/`method_stub` 对 `V/A/D` 的方向语义、`register_hostfunc_with_*` 行为，并验证 libffi closure 对 struct/bitfield/variadic 的支持；结果写入决策文档。
  - 验证命令：`tests/spikes/ffi_abi_spike.c --build-run` / `tests/spikes/nbl_probe.sh`（按实际实现脚本入口执行并记录）

- [x] **2.8 真实库、dynarec 与 Electron 信号/地址空间早期 spike** — 验收：`tests/spikes/real_engine_probe.sh` 在环境具备 `/opt/baidunetdisk/libbrowserengine-x86_64.so` 时完成探测（缺失时记录 SKIP 并写明原因）；`docs/spikes/real-engine-dynarec.md` 记录 dynarec=0/1 结果、旧 NBL 崩溃是否复现、Electron/crashpad 信号与地址空间观测结论。
  - 依赖：`1.3`、`2.1`
  - 文件所有权：`docs/spikes/real-engine-dynarec.md`、`tests/spikes/real_engine_probe.sh`
  - 实现要点：用 2.1 基线（不改 box64 源）加载真实引擎调用 `browser_engine_get_version`/`get_param_by_id`/`FreeStr`；分别跑 `BOX64_DYNAREC=0/1`；用隔离脚本检查宿主信号 handler 是否被覆盖（初始化前后 `sigaction` 查询）、ASLR 多次启动地址冲突；若需兼容旧库使用 `/opt/baidunetdisk` dev 环境/现有 `nbl-poc` 脚本但不得复制 NBL 二进制；记录供 7.2/7.3/6.3b/6.4b 使用的证据。
  - 验证命令：`tests/spikes/real_engine_probe.sh`（无真实库时允许返回 0 并输出 `[SKIP]` + 原因写入文档）

## 3. 签名、类型布局、ABI 与调用桩（纯 weft 模块，可与 box64 链并行）

- [x] **3.1 签名解析器（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R sig` 通过；覆盖基本类型、无参 `vFv`、数组/嵌套 `H{}/U{}`、`V/A/D`、非法签名不崩溃。
  - 依赖：`1.2`
  - 文件所有权：`tests/unit/sig/**`、`src/sig/**`
  - 实现要点：先写 `tests/unit/sig/test_sig.c`（合法/非法/嵌套/数组计数/U/`V`/`A`/`D`/复杂类型 `C1-3` 报明确不支持）并确认红；实现 `src/sig/sig_parse.c`、`src/sig/weft_sig.h`，返回类型 AST/大小对齐等基础字段，错误不 abort；遵循 spec `weft-signature-abi`。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R sig`

- [x] **3.2 x86_64 类型布局与位域/packed/`D` 转换（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R abi_layout` 通过；与编译器 golden 对照一致。
  - 依赖：`3.1`
  - 文件所有权：`tests/unit/abi/test_layout.c`、`src/abi/layout.c`、`src/abi/weft_abi.h`
  - 实现要点：先写 golden 对照用例（8/12/16/24/32/64B、嵌套/数组/union/bitfield/跨存储单元/packed/显式对齐/尾填充/`long double`）；实现按 x86_64 SysV 的 size/align/offset 与字段元数据；`D` 实现 x87 80-bit 与 IEEE binary128 按值转换（处理 NaN/Inf/-0/舍入，禁止位拷贝）；无法支持组合明确 `WEFT_ERR_UNSUPPORTED`。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R abi_layout`

- [x] **3.3 x86_64 SysV 分类与寄存器/栈编组（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R abi_classify` 通过；覆盖 6 整型/8 浮点/溢出栈/混合 struct/sret/bool 小整数/16B 对齐。
  - 依赖：`3.2`
  - 文件所有权：`tests/unit/abi/test_classify.c`、`src/abi/classify.c`、`src/abi/x64_pack.c`
  - 实现要点：实现八字节 INT/SSE/MEMORY 分类、`rdi,rsi,rdx,rcx,r8,r9`/`xmm0-7`/栈对齐（调用前 RSP 16 对齐、entry RSP%16==8）、返回 `rax/rdx`/`xmm0/xmm1`/隐藏 sret、小整数符号/零扩展；先写失败单元测试覆盖 spec `weft-signature-abi` 全部场景。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R abi_classify`

- [x] **3.4 宿主 libffi 调用桩/closure 封装（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R ffi_stub` 通过；若 closure 不可用则以明确 SKIP 记录并产出回退接口声明。
  - 依赖：`3.3`、`1.2`、`2.7`
  - 文件所有权：`tests/unit/stub/**`、`src/stub/ffi_stub.c`、`src/stub/weft_stub.h`
  - 实现要点：先写 libffi closure 调用/返回 struct/float/pointer 的失败测试；实现 `ffi_type` 构建（struct/member/array/union 映射、bitfield 处理策略按 2.7 结论）、`ffi_closure_alloc/prep_closure_loc`、`ffi_call`；按 2.7 spike 结论决定是否需要 LoongArch trampoline 回退接口；stub 不可用返回明确错误。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R ffi_stub`

- [x] **3.5 变参与 va_list 编组（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R vaargs` 通过；覆盖 `AL`、默认提升、寄存器/栈溢出、printf 风格与 `va_list`。
  - 依赖：`3.3`、`2.7`
  - 文件所有权：`tests/unit/abi/test_vaargs.c`、`src/abi/vaargs.c`、`src/stub/va_pack.c`
  - 实现要点：按 2.7 NBL 语义与 x86_64 SysV 实现 `AL` 设置、float→double/int 提升、寄存器保存区/溢出栈、`va_list` 布局转换；覆盖 `V/A/D` 组合和 NBL 三类注册接口所需的运行时签名数据模型；先写失败用例。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R vaargs`

- [x] **3.6 ABI/变参 guest 测试库与 suite 契约（红）** — 验收：`tests/initial/suites/abi/run.sh --compile` 返回 0（可编译发现），端到端运行当前为红/待实现。
  - 依赖：`1.3`
  - 文件所有权：`tests/initial/guest_abi.c`、`tests/initial/guest_va.c`、`tests/initial/suites/abi/**`
  - 实现要点：guest 导出 0–8 整型/1–10 浮点/混合参数、8/12/16/24/32/64B struct/嵌套/union/位域/数组、按值返回/sret、bool 小整数、inout 指针、`long double`、printf 变参/溢出/va_list 等函数；宿主 runner 覆盖 spec `weft-signature-abi` 场景与非法签名；使用 zig 编译 guest，先提交红测。
  - 验证命令：`tests/initial/suites/abi/run.sh --compile`

- [x] **3.7 调用桩 API 与签名缓存（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R method_stub` 通过；覆盖同签名不同 entry、并发缓存与卸载后失效。
  - 依赖：`3.4`、`2.2`
  - 文件所有权：`tests/unit/api/test_method_stub.c`、`src/api/signature_api.c`
  - 实现要点：先写失败测试（同签名两个函数入口不能串用、8 线程同时首次解析、`weft_unload` 后旧桩失效）；实现 `weft_dlsym_with_signature`/`weft_method_stub` 缓存键 `(entry,signature)`、线程安全、生命周期与清理；`weft_dlsym` 保持返回 guest 原始地址（不生成宿主桩）。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R method_stub`

- [x] **3.8 ABI 端到端集成（绿）** — 验收：`tests/initial/suites/abi/run.sh` 全 PASS；负向自检能报 FAIL。
  - 依赖：`3.6`、`3.5`、`3.7`、`2.2`、`2.3`、`5.6`
  - 文件所有权：`src/api/signature_api.c`、`src/abi/**`、`tests/initial/suites/abi/**`
  - 实现要点：将 3.5/3.7 接入 `libweft.so` 和 engine raw call，运行 3.6 suite 并修复本工作流内文件；确认 `weft_load`+`weft_dlopen`（来自 5.6）+`weft_dlsym_with_signature` 全链路；不要改其他模块文件，跨模块问题报告给集成任务。
  - 验证命令：`tests/initial/suites/abi/run.sh`

## 4. 回调、hostfunc/hostdata 与符号注册表

- [x] **4.1 注册表模块（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R registry` 通过；覆盖并发注册/查询/注销、同名同签名复用、不同签名冲突、hostdata 隔离、NULL/非法参数。
  - 依赖：`1.2`、`3.1`
  - 文件所有权：`tests/unit/registry/**`、`src/registry/**`
  - 实现要点：先写失败测试（读写锁并发、冲突错误、签名合法性用 3.1 解析器、`unregister` 标记失效不 UAF）；实现 `src/registry/registry.c`、`src/registry/weft_registry.h`；注册项存 entry/name/signature/类型（func/data）/状态。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R registry`

- [x] **4.2 通用回调 dispatcher 与宿主指针桥接（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R bridge_callback` 通过；覆盖 scalar/float/string/struct 返回/inout/NULL/重入（mock engine + libffi）。
  - 依赖：`3.4`、`3.3`、`4.1`
  - 文件所有权：`tests/unit/bridge/test_callback.c`、`src/bridge/callback.c`、`src/bridge/hostfunc.c`
  - 实现要点：先写失败测试（按签名解码 x86 寄存器/栈→调用宿主 `ffi_call`→写回返回值；struct/float/指针/`inout`/NULL/重入/错误码）；实现 generic dispatcher 与 bridge token 管理，调用 ABI 编组复用 3.3/3.4/3.5。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R bridge_callback`

- [x] **4.3 回调 guest 测试库与 suite 契约（红）** — 验收：`tests/initial/suites/callbacks/run.sh --compile` 返回 0（可编译发现），端到端当前为红/待实现。
  - 依赖：`1.3`
  - 文件所有权：`tests/initial/guest_cb.c`、`tests/initial/suites/callbacks/**`
  - 实现要点：按 spec `weft-host-bridge` 写 guest 函数：标量/字符串/多回调（4/8）/NULL 回调/回调重入 2–3 层/8 线程 10k/后台线程/结构体返回/inout 指针/错误路径；宿主 runner 覆盖注册、签名冲突、注销后安全失败、变参回调；先提交红测。
  - 验证命令：`tests/initial/suites/callbacks/run.sh --compile`

- [x] **4.4 变参 hostfunc 语义（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R bridge_vaargs` 通过；覆盖 `with_callback`、`with_callback_arg`、`with_vaargs_policy`、NULL 终止与 include_terminator。
  - 依赖：`4.2`、`3.5`
  - 文件所有权：`tests/unit/bridge/test_vaargs_policy.c`、`src/bridge/vaargs.c`
  - 实现要点：先写失败单元测试：`iFiiV`+`vFpp` 运行时签名回调、`iFppppA` 指定索引参数、`NBL/weft` 风格 NULL 终止策略与终止符计数、溢出寄存器区；实现策略解析与 ABI 变参编组接入。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R bridge_vaargs`

- [x] **4.5 box64 回调 bridge 生产化（测试先行 + box64 单写者）** — 验收：`tests/spikes/run_callback_bridge.sh` 与 `ctest -R bridge_callback` 在真实 engine 下通过；guest 通过原始宿主指针回调可用。
  - 依赖：`2.6`、`2.4`、`4.2`、`4.1`
  - 文件所有权：`third_party/box64`（fork 提交：`libweft/**`、`src/tools/bridge.c`/alternate 相关）、`tests/unit/bridge/test_callback.c`（集成部分）
  - 实现要点：先确认 2.4 的 red/green 机制与 4.2 dispatcher；将生产注册路径接到 `AddBridge + addAlternate`，支持同指针同签名复用、冲突报错、unregister 标记失效（不 free bridge），实现 `weft_engine_make_callback_bridge`/token 表；在 interpreter 与 dynarec 下验证。
  - 验证命令：`tests/spikes/run_callback_bridge.sh && cmake --build build -j && ctest --test-dir build --output-on-failure -R bridge_callback`

- [x] **4.6 box64 elfloader 符号解析 hook（测试先行 + box64 单写者）** — 验收：`tests/initial/suites/registry/run.sh` 通过，覆盖按名字解析 hostfunc、hostdata 数据重定位、解析优先级与失败报错。
  - 依赖：`4.5`、`4.1`、`2.3`
  - 文件所有权：`third_party/box64`（fork 提交：`src/elfs/elfloader.c` 及 hook）、`tests/initial/suites/registry/**`
  - 实现要点：先写 guest fixture/run.sh 红测（未定义函数 `test_host_i` 命中注册表、未定义数据符号命中 hostdata、同名优先级、缺失符号报错、hostdata 不可调用）；在 box64 解析路径接入回调 hook，按 `guest 已加载库 → hostfunc → wrapped → emulated → 明确错误` 顺序；`RTLD_NOW`/`LAZY` 语义按 design。
  - 验证命令：`tests/initial/suites/registry/run.sh`

- [x] **4.7 回调与注册表端到端集成（绿）** — 验收：`tests/initial/suites/callbacks/run.sh` 与 `tests/initial/suites/registry/run.sh` 全 PASS；含 8 线程 10k、重入、结构体返回、变参、注销后旧指针安全失败、100 次重复无崩溃。
  - 依赖：`4.3`、`4.4`、`4.6`、`4.5`、`4.2`、`3.8`、`2.6`、`5.6`
  - 文件所有权：`src/api/callback_api.c`、`src/bridge/**`、`src/registry/**`、`tests/initial/suites/callbacks/**`、`tests/initial/suites/registry/**`
  - 实现要点：将 dispatcher/vaargs/registry/hook 通过 public API 串起；运行 suite 修复本工作流 bug；确认 unload 清理注册表/bridge 后重新 `weft_load` 可用；跨模块问题记录给集成任务。
  - 验证命令：`tests/initial/suites/callbacks/run.sh && tests/initial/suites/registry/run.sh`

## 5. 加载器、wrapped/emulated 策略与 dlclose

- [x] **5.1 Loader 策略模块（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R loader_policy` 通过；覆盖 forced lists、默认系统/应用库分类、回退规则与宿主环境隔离。
  - 依赖：`1.2`
  - 文件所有权：`tests/unit/loader/test_policy.c`、`src/loader/policy.c`、`src/loader/weft_loader.h`
  - 实现要点：先写失败策略测试（`forced_wrapped`/`forced_emulated` 优先、系统基础库默认 wrapped、应用 x86 库 emulated、X11/GL/ALSA 可配置、wrapped 符号缺失回退/报错、库路径只来自配置，不读宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD`）；实现纯数据决策模块，供 engine 使用。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R loader_policy`

- [x] **5.2 Loader guest 测试库与 suite 契约（红）** — 验收：`tests/initial/suites/loader/run.sh --compile` 返回 0；端到端当前为红/待实现。
  - 依赖：`1.3`
  - 文件所有权：`tests/initial/guest_dep.c`、`tests/initial/guest_dep_b.c`、`tests/initial/suites/loader/**`
  - 实现要点：guest 夹具覆盖 DT_NEEDED 依赖链、`$ORIGIN` RPATH/RUNPATH、TLS 四模型、IFUNC、weak、symbol version、constructor/destructor、`RTLD_NOW/LAZY/LOCAL/GLOBAL/NODELETE/NOLOAD/DEEPBIND` 语义、重复 load/close；用 zig 编译两个 guest `.so`，先提交红测。
  - 验证命令：`tests/initial/suites/loader/run.sh --compile`

- [x] **5.3 dlclose/RTLD_NODELETE/dlinfo 生命周期（测试先行 + box64 单写者）** — 验收：`ctest --test-dir build --output-on-failure -R dlclose` 通过；覆盖引用计数、归零卸载、重新加载、RTLD_NODELETE、JIT block 清理与 dlinfo 支持集。
  - 依赖：`4.6`、`5.1`、`5.2`、`2.6`、`1.2`
  - 文件所有权：`third_party/box64`（fork 提交：`wrappedlibdl.c` 及 dl 清理）、`tests/unit/loader/test_dlclose.c`、`src/loader/dl_lifecycle.c`
  - 实现要点：先写失败单元测试；在 box64 fork 实现 `RTLD_NODELETE` 永不卸载标记（dlclose 仅减引用、`RTLD_NOLOAD` 仍可查到）、核实 `my_dlclose` 引用计数/fini/JIT `cleanDBFromAddressRange`/`gnuunique` 保护；实现 weft 生命周期封装；完整 loader suite 在 5.7 跑。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R dlclose`

- [x] **5.4 dlinfo/dlerror 与 API 封装（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R dl_api` 通过；覆盖错误 TLS 并发隔离、未知句柄、不支持 dlinfo 请求明确报错、错误文本。
  - 依赖：`1.2`、`5.1`
  - 文件所有权：`tests/unit/loader/test_dl_api.c`、`src/loader/dl_api.c`
  - 实现要点：先写失败测试（多线程各自错误信息互不污染、未知/已关闭句柄错误、`RTLD_DI_LINKMAP` 通过、未知 dlinfo request 返回 `WEFT_ERR_UNSUPPORTED`、缺失路径/符号错误文本包含库/符号名）；实现 TLS `weft_dlerror` 与参数校验封装。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R dl_api`

- [x] **5.5 依赖检查工具（测试先行）** — 验收：`tests/initial/suites/deps_check/run.sh` 通过；工具对坏库返回失败、好库返回成功并列出 NEEDED/未解析符号/包装模式。
  - 依赖：`5.1`、`5.2`、`2.2`、`2.3`
  - 文件所有权：`tools/weft-check-deps.c`、`tests/initial/suites/deps_check/**`
  - 实现要点：先写坏库/好库 fixture 与期望输出；实现工具调用 engine/loader（或链接 `libweft` 基础 API）读取 ELF NEEDED、解析缺失符号、输出 wrapped/emulated 策略与退出码；文档写到 `docs/api.md`? 不，仅写工具 help 与测试说明，后续 docs 集成任务可补充。
  - 验证命令：`tests/initial/suites/deps_check/run.sh`

- [x] **5.6 最小公共加载 API 集成（绿）** — 验收：`tests/spikes/public_loader_smoke.c` 编译运行通过：`weft_load`+`weft_dlopen`+`weft_dlsym`+`weft_dlerror`+`weft_dlinfo` 基础路径与错误路径正确，`weft_unload` 生命周期正常。
  - 依赖：`2.3`、`5.1`、`5.4`、`6.1`、`1.2`
  - 文件所有权：`src/api/loader_api.c`、`tests/spikes/public_loader_smoke.c`、`tests/spikes/run_public_loader_smoke.sh`
  - 实现要点：实现 `weft_dlopen/dlclose`（基础路径，RTLD_NODELETE/完整生命周期由 5.7 接入 5.3）、`weft_dlsym`、`weft_dlinfo`、`weft_dlerror`，调用 `weft_engine_*` 并转发配置；先写 smoke 红测再接入；`weft_dlsym` 返回 guest 原始地址，测试中需要调用时通过 engine raw call 或后续 signature API。
  - 验证命令：`tests/spikes/run_public_loader_smoke.sh`

- [x] **5.7 Loader 完整生命周期与端到端（绿）** — 验收：`tests/initial/suites/loader/run.sh` 全 PASS（含 dlclose/reload/NODELETE/构造析构/TLS/IFUNC/version/RTLD flags），`tests/initial/suites/deps_check/run.sh` 通过，100 次重复无崩溃/泄漏。
  - 依赖：`5.6`、`5.3`、`5.5`、`3.8`、`6.2b`、`2.6`
  - 文件所有权：`src/api/loader_api.c`、`src/loader/**`、`tests/initial/suites/loader/**`、`tests/initial/suites/deps_check/**`
  - 实现要点：把 5.3 生命周期接入公共 API，跑完整 loader suite 与 deps_check、负向用例；确认 RTLD_NODELETE/NOLOAD、ctor/fini 次数、TLS、IFUNC、symbol version 正确；跨模块问题报告给集成任务。
  - 验证命令：`tests/initial/suites/loader/run.sh && tests/initial/suites/deps_check/run.sh`

## 6. Runtime：生命周期、线程/TLS、信号、内存边界与 fork

- [x] **6.1 Runtime 上下文/错误/日志模块（测试先行）** — 验收：`ctest --test-dir build --output-on-failure -R runtime_context` 通过，覆盖 `weft_load/unload` 引用计数、`weft_load(NULL)` 默认配置、无效配置、错误 TLS、日志路径与配置隔离。
  - 依赖：`1.2`、`2.2`
  - 文件所有权：`tests/unit/runtime/test_context.c`、`src/runtime/context.c`、`src/runtime/error.c`、`src/runtime/log.c`
  - 实现要点：先写失败单元测试（单引用/多引用/unload 后重用、无效 exit_policy/dynarec、日志文件写入、多线程错误隔离、卸载静默假设）；实现 `weft_ctx` 包装 `weft_engine*` 引用计数、配置校验、错误缓冲与日志；按 D8 原型，不改共享头文件。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R runtime_context`

- [x] **6.2a 线程/TLS 测试库与 suite 契约（红）** — 验收：`tests/initial/suites/threads/run.sh --compile` 返回 0；端到端当前为红/待实现。
  - 依赖：`1.3`
  - 文件所有权：`tests/initial/suites/threads/**`
  - 实现要点：先写 guest/host fixture：8 宿主线程并发调用同一 guest 函数 10k 次结果正确；guest 创建/join 100 线程并验证 `__thread` TLS 独立值；宿主先建线程池再 `weft_load` 后由线程池线程调用 guest；负向/重入最小用例。
  - 验证命令：`tests/initial/suites/threads/run.sh --compile`

- [x] **6.2b Runtime 线程/TLS 实现（测试先行 + box64 单写者）** — 验收：`ctest --test-dir build --output-on-failure -R runtime_thread` 与 `tests/initial/suites/threads/run.sh` 通过。
  - 依赖：`5.3`、`6.2a`、`6.1`、`2.3`
  - 文件所有权：`tests/unit/runtime/test_thread.c`、`src/runtime/thread.c`、`third_party/box64`（fork 提交：`src/libtools/threads.c`）
  - 实现要点：先写失败单元测试（guest_stack_size 配置生效/上限、线程退出清理、TLS 隔离、初始化前已有宿主线程懒建 emu）；在 box64 `threads.c` 接入配置栈大小与 `WEFT_EMBEDDED` 清理；运行 suite 修复线程/TLS 问题。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R runtime_thread && tests/initial/suites/threads/run.sh`

- [x] **6.3a 信号/崩溃诊断测试 suite 契约（红）** — 验收：`tests/initial/suites/signals/run.sh --compile` 返回 0；端到端当前为红/待实现。
  - 依赖：`1.3`
  - 文件所有权：`tests/initial/suites/signals/**`
  - 实现要点：先写用例：宿主预装 SIGUSR1/SIGTERM handler 初始化后仍被调用；宿主预装 SIGSEGV handler 在 guest 未捕获崩溃时收到信号（crashpad 模拟）；host_dispatch 模式宿主转发信号给 `weft_handle_signal` 并回退；guest `raise(SIGUSR1)` 行为可控；guest 非法地址在隔离进程产生包含 guest PC/ELF 路径/符号偏移的日志。
  - 验证命令：`tests/initial/suites/signals/run.sh --compile`

- [x] **6.3b 信号协同与诊断实现（测试先行 + box64 单写者）** — 验收：`ctest --test-dir build --output-on-failure -R signal_forward` 与 `tests/initial/suites/signals/run.sh` 通过；卸载后宿主原 handler 恢复。
  - 依赖：`6.2b`、`6.3a`、`6.1`、`2.3`、`2.6`、`2.8`
  - 文件所有权：`tests/unit/signal/test_forward.c`、`src/signal/forward.c`、`third_party/box64`（fork 提交：`emit_signals_linux.c`/engine hook/signals.c 初始化改造）
  - 实现要点：先写失败单元测试（转发/回退/未处理信号链）；修改 box64 `init_signal_helper`/`fini_signal_helper` 在嵌入模式保存/链式转发 SIGSEGV/BUS/ILL/ABRT 原 handler、不触碰 SIGUSR1/SIGTERM、unload 条件恢复；实现 `weft_handle_signal`/engine dispatch 与 guest PC→ELF+符号诊断（用 2.8 观测结论）。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R signal_forward && tests/initial/suites/signals/run.sh`

- [x] **6.4a 内存边界/guest 分配器测试 suite 契约（红）** — 验收：`tests/initial/suites/memory/run.sh --compile` 返回 0；端到端当前为红/待实现。
  - 依赖：`1.3`
  - 文件所有权：`tests/initial/suites/memory/**`
  - 实现要点：先写 guest/host 探头：guest 用 `MAP_FIXED` 尝试映射宿主已有匿名/文件映射地址必须失败且宿主内容不变；guest malloc/free/mmap/munmap 合法范围内成功；越界/非法地址产生明确错误或可诊断崩溃；检查 guest 栈/地址区不与宿主 pre-map 冲突（多次 ASLR）。
  - 验证命令：`tests/initial/suites/memory/run.sh --compile`

- [x] **6.4b Runtime 内存边界实现（测试先行 + box64 单写者）** — 验收：`ctest --test-dir build --output-on-failure -R runtime_memory` 与 `tests/initial/suites/memory/run.sh` 通过。
  - 依赖：`6.3b`、`6.4a`、`6.1`、`2.3`、`2.8`
  - 文件所有权：`tests/unit/runtime/test_memory.c`、`src/runtime/memory.c`、`third_party/box64`（fork 提交：`custommem.c`/`guestalloc.c`）
  - 实现要点：先写失败单元测试（区域判断、MAP_FIXED 拒绝、guest allocator 所有权）；在 box64 `custommem`/syscall 路径限制 guest `mmap/mprotect/brk` 到受控区域并拒绝覆盖宿主映射；配合 2.8 地址空间观测；明确 guest `FreeStr` 由 guest free 释放的契约写入文档（可更新 `docs/api.md` 由集成任务汇总）。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R runtime_memory && tests/initial/suites/memory/run.sh`

- [x] **6.5a fork/zygote 测试 suite 契约（红）** — 验收：`tests/initial/suites/fork/run.sh --compile` 返回 0；端到端当前为红/待实现。
  - 依赖：`1.3`
  - 文件所有权：`tests/initial/suites/fork/**`
  - 实现要点：先写 guest/host fixture：guest fork 子进程继续调用 guest；`pthread_atfork`/`__register_atfork` prepare/parent/child 顺序；宿主初始化后自行 fork，子进程调用 guest 并 unload，父进程继续调用；子进程调用 `exit(45)` 与父进程存活；外来 `vfork`/clone 语义记录。
  - 验证命令：`tests/initial/suites/fork/run.sh --compile`

- [x] **6.5b fork/zygote 实现（测试先行 + box64 单写者）** — 验收：`ctest --test-dir build --output-on-failure -R runtime_fork` 与 `tests/initial/suites/fork/run.sh` 通过，并与 exit suite 联跑无回归。
  - 依赖：`6.4b`、`6.5a`、`6.2b`、`6.1`、`2.3`、`2.6`
  - 文件所有权：`tests/unit/runtime/test_fork.c`、`src/runtime/fork.c`、`third_party/box64`（fork 提交：`x64emu_fork`/threads/context）
  - 实现要点：先写失败单元测试（子进程非创建者/锁复位/worker 计数复位/TLS 可用）；在 box64 宿主 `pthread_atfork` 子回调与 `x64emu_fork` 路径修复锁/计数/清理责任；验证 guest fork/vfork/clone 路径与 atfork 回调顺序。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R runtime_fork && tests/initial/suites/fork/run.sh`

- [x] **6.6 Runtime 端到端集成（绿）** — 验收：`tests/initial/run_all.sh` 中 threads/signals/memory/fork/exit 全部 PASS；重复 100 次无崩溃、无 fd/socket/子进程泄漏；2.5 legacy 红证保留。
  - 依赖：`6.1`、`6.2b`、`6.3b`、`6.4b`、`6.5b`、`2.6`、`1.6`、`3.8`、`5.6`
  - 文件所有权：`src/api/runtime_api.c`、`src/runtime/**`、`src/signal/**`、`tests/initial/run_all.sh`（仅集成接入）
  - 实现要点：将 runtime 模块通过 public API 汇总（`weft_load/unload/handle_signal` 等），确保 `libweft.so` 链接/加载 `libweft-engine.so` 正常；运行各 suite，修复本工作流内文件；确认 legacy 红测脚本仍记录为预期失败。
  - 验证命令：`tests/initial/run_all.sh`

- [x] **6.7 基础/ISA/负向端到端集成（绿）** — 验收：`tests/initial/suites/basic/run.sh`、`tests/initial/suites/isa/run.sh`、`tests/initial/suites/negative/run.sh` 全 PASS（ISA 不支持项按约定 SKIP 并有原因），负向自检可报 FAIL。
  - 依赖：`6.6`、`1.4`、`1.5`、`3.8`、`5.6`、`5.7`、`2.6`
  - 文件所有权：`tests/initial/suites/basic/**`、`tests/initial/suites/isa/**`、`tests/initial/suites/negative/**`、`src/api/weft_api.c`
  - 实现要点：汇总 public API 基础调用；运行 basic/isa/negative suites 并补齐缺失行为（不修改其他工作流的核心模块，跨模块问题报告给集成任务）；记录 SKIP 项与原因。
  - 验证命令：`tests/initial/suites/basic/run.sh && tests/initial/suites/isa/run.sh && tests/initial/suites/negative/run.sh`

## 7. 真实库接入、迁移与发布

- [x] **7.1 NBL 迁移适配与可选兼容层（测试先行）** — 验收：`tests/compat/test_nbl_shim_swap.sh` 通过；可复用生成式 wrapper 思路调用测试 guest 库；`docs/nbl-migration.md` 命令可复现。
  - 依赖：`4.7`、`5.7`、`6.7`、`3.8`
  - 文件所有权：`tests/compat/**`、`compat/**`、`docs/nbl-migration.md`
  - 实现要点：先写测试 guest shim 换用 weft；实现 `compat/weft_nbl_runtime.c`（参考只读 `loong-apps/scripts/baidunetdisk-8.11.2/nbl-bridge/runtime/nbl_runtime.c` 改写底层为 `libweft.so` API，保持生成 wrapper 逻辑不变）与可选 `compat/nbl_compat/`（独立小块，不污染主 API）；文档说明 NBL→weft 迁移步骤与 license 约束；不复制 NBL 二进制。
  - 验证命令：`tests/compat/test_nbl_shim_swap.sh`

- [x] **7.2 真实 `libbrowserengine-x86_64.so` 接入冒烟与 soak** — 验收：`tests/real/run_browser_engine.sh --smoke` 通过（`get_version`=`1.3.7.42`、`get_param_by_id`/`FreeStr` 1000 次/`global_init` 回调）；自动登录 HOME + Xvfb soak（dynarec=0/1）无 SIGSEGV、无 be-server/socket；`docs/real-browserengine.md` 记录命令/结果。
  - 依赖：`7.1`、`3.8`、`4.7`、`5.7`、`6.7`、`2.8`
  - 文件所有权：`tests/real/**`、`docs/real-browserengine.md`
  - 实现要点：先写 smoke 脚本与失败基线；使用真实引擎路径（缺失时明确 SKIP 并写原因）；检查 `browser_engine_global_init` 回调注册、FreeStr guest allocator 释放、窗口出现/版本日志；soak 参考 `loong-apps/.../nbl-bridge/tests/smoke.sh` 方法但使用 weft runtime；若 `/opt/baidunetdisk` 环境不足，记录阻塞并在环境具备时运行，不得改系统库或 NBL 二进制。
  - 验证命令：`tests/real/run_browser_engine.sh --smoke`

- [x] **7.3 性能、稳定性与 dynarec 问题定位** — 验收：`tests/perf/bench_calls.sh` 产出调用延迟/启动/RSS/解释器 vs dynarec 结果；100 次回归通过；dynarec 崩溃 case 已修复或明确记录 `BOX64_DYNAREC=0` 回退（`docs/perf.md`）。
  - 依赖：`7.2`
  - 文件所有权：`tests/perf/**`、`docs/perf.md`
  - 实现要点：写可重复 benchmark（预热后单次调用延迟、启动时间、RSS、dynarec/解释器对比）；复现 2.8/7.2 记录的 dynarec crash，带符号日志/guest PC 映射定位或记录配置回退；避免时间依赖导致 flaky（范围/单调性断言）。
  - 验证命令：`tests/perf/bench_calls.sh`

- [x] **7.4 打包与许可证审计** — 验收：`packaging/verify_package.sh` 通过；打包产物仅含允许文件、无 NBL 二进制、`THIRD-PARTY-NOTICES` 完整、干净系统安装 smoke 成功。
  - 依赖：`7.2`、`7.3`
  - 文件所有权：`packaging/**`、`docs/packaging.md`
  - 实现要点：先写 verify 脚本检查产物清单/许可证/无 NBL 二进制/`ldd` 不依赖 `libbox64.so`/NBL；编写 SDK 与 `.deb` 构建脚本（Loongnix25 glibc2.43 可复现，无 `LD_PRELOAD`/系统库修改）；文档记录安装、回滚（保留 `+rpc1`/`+nbl-dev1` 回退）。
  - 验证命令：`packaging/verify_package.sh`

- [x] **7.5 最终集成验收** — 验收：`tests/initial/run_all.sh --all` 在 `BOX64_DYNAREC=0` 与 `1`（按引擎 config 切换）下全部 PASS，含 100 次重复、fd/socket/子进程泄漏检查、负向自检；2.5 legacy 红证仍可复现；输出 `docs/acceptance.md` 报告。
  - 依赖：`7.1`、`7.2`、`7.3`、`7.4`、`3.8`、`4.7`、`5.6`、`5.7`、`6.6`、`6.7`、`2.6`
  - 文件所有权：`docs/acceptance.md`、`tests/initial/run_all.sh`
  - 实现要点：汇总运行所有 initial suites（basic/isa/abi/callbacks/loader/threads/signals/memory/fork/exit/negative/deps_check/compat/real smoke），记录两组 dynarec 结果与资源泄漏对比；核对验收标准与许可证清单；将最终测试输出写入报告。
  - 验证命令：`tests/initial/run_all.sh --all`

## Workflow follow-up

- 所有任务完成且验收通过后，按项目评审要求归档 OpenSpec change。
- 将实现阶段发现的 API/行为决策回写 specs/design，并保留可复现的 legacy exit 红测记录作为回归证据。
