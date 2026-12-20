# Tasks

## 执行规则与 subagent 自包含上下文

### 1. 必读文件（任何任务开始前先读）

所有路径相对仓库根 `/home/wgq/workspace/weft`：

- 动机与范围：`openspec/changes/weft-runtime-hardening/proposal.md`
- 技术决策与接口契约：`openspec/changes/weft-runtime-hardening/design.md`（重点 D1–D12）
- 能力行为规格：`openspec/changes/weft-runtime-hardening/specs/weft-context-lifecycle/spec.md`、`weft-host-bridge-safety/spec.md`、`weft-abi-integrity/spec.md`、`weft-loader-policy/spec.md`、`weft-signal-memory-safety/spec.md`、`weft-build-verification/spec.md`
- 发现项清单与逐条状态：`docs/review-findings.md`
- 本任务的完整任务块（依赖/文件所有权/TDD 要求/验收命令）
- 相关既有文档：`docs/architecture.md`、`docs/api.md`、`docs/testing.md`、`docs/exit.md`、`docs/packaging.md`

### 2. 环境与固定事实

- 机器：LoongArch64（LA64）、Loongnix 25、gcc 14.2、glibc 2.43、libffi 3.4.8、zig 0.17.1（`/usr/local/bin/zig`）。
- box64：git submodule `third_party/box64`，基线 `f9d704df57af33b0c4409cb00e9ef4cb46a2e648`，当前 `weft` 分支 HEAD `e135e59fe`；`third_party/box64/**` 为单写者串行链，只有声明拥有 box64 修改权的任务可写入。
- 真实库路径：`/opt/baidunetdisk/libbrowserengine-x86_64.so`；guest 参考库 `/usr/gnemul/lat-x86_64/`；禁止复制/分发龙芯 NBL 二进制，且不依赖 `libbox64.so`。
- 公开产物：`build/libweft.so`（16 个 `weft_*` 导出）与 `build/libweft-engine.so`（13 个 `weft_engine_*` 导出）；本 change 的根构建任务 1.1 负责让标准根 CMake 同时构建两者并放到 `$ORIGIN` 可解析位置。
- 关键背景：当前 `docs/review-findings.md` 记录了 74 项发现；本 change 的 `design.md` 已给出 74/74 追溯矩阵，所有实现/删除/明确不支持决定必须能对应到该清单。

### 3. 构建与测试约定

- 标准命令：`cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo`；`cmake --build build -j`；`ctest --test-dir build --output-on-failure -R <正则>`；初始测试 `tests/initial/run_all.sh`；单 suite `tests/initial/suites/<name>/run.sh`；single test binary `<build>/tests/unit/**/test_*`。
- `cmake/WeftTests.cmake` 可通过 `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)` 自动发现 `tests/unit/**/test_*.c`；新增测试优先放入既有目录并按 `test_*.c` 命名。
- 端到端 guest `.so` 用 `tests/initial/build_guest.sh`（zig 0.17.1 `x86_64-linux-gnu`）构建；每个 case 使用 fork/超时隔离；`run_all.sh --self-check` 与真实 suite `--tamper` 必须能捕获失败。
- 任务 1.1 完成后，根构建必须产出两个库；测试缺引擎/`zig`/真实库时只能输出可审计 `[SKIP]` 或失败，不能静默计为 PASS。
- 所有新增/修改的 C 代码需通过 `-Wall -Wextra` 构建；反汇编/符号/依赖检查使用 `nm -D --defined-only`、`readelf -d`、`ldd`。
- 文档中的构建/测试命令必须与实际一致；不得用 `BOX64_*`/`LD_LIBRARY_PATH` 绕过配置验证。

### 4. 任务执行、TDD 与回报

- **TDD 强制流程**：每个实现任务必须依赖对应“测试契约（红）”任务；实现前先运行红测确认按预期失败并保存输出/退出码/失败断言到任务报告（汇总证据可放 `docs/spikes/review-hardening-red.md`）；随后编写最小实现使红测转绿（绿）；最后重构并运行相关回归（重构）。禁止先实现后补测试；纯构建/文档/清理死代码任务可没有红测，但必须给出可观察验收命令。若新 API 字段/函数尚未存在，红测允许以“编译失败”作为红证，但测试源文件必须先提交；实现任务补头文件/API 后转绿，不得为避免红测先改接口再写测试。
- **红测必须有效**：测试要能在当前实现上因目标缺陷失败，不能只是编译通过；负向测试（篡改期望、注入 bug、假产物）必须能报 FAIL；禁止用宽泛 SKIP/忽略失败绕过红测。
- **派发规则**：`依赖` 列出前置任务 ID；只有所有依赖完成（对应红测已红、上游实现/契约已就绪）后才能派发实现任务。无依赖且文件不重叠的任务可并行给不同 subagent。
- **文件所有权**：只修改本任务列出的路径；并行任务不得同时写同一文件；共享头文件/CMake/公共实现由对应契约/集成任务单独拥有。需要跨文件修复时报告给拥有者或在任务中列出该文件并声明串行依赖。
- **box64 串行链**：`third_party/box64/**` 为单一 git submodule 工作树，所有修改它的任务按以下显式串行链执行（后一个依赖前一个）：  
  `2.2 → 2.8 → 2.10 → 3.5 → 4.6 → 4.8 → 4.10 → 5.2 → 5.3 → 5.5 → 5.6 → 6.2 → 6.6 → 6.7 → 6.9`  
  其余任务不触碰 `third_party/box64/**`，可与该链并行；每个 box64 任务完成后在 fork 分支提交补丁并报告子模块 commit。
- **无上下文 subagent 交付要求**：每个任务完成后报告任务 ID、修改文件清单、运行的验收命令与完整结果（PASS/FAIL 计数、红→绿证据）、新增/变更接口或假设、未解决阻塞。若任务要求更新文档或测试，必须实际写入对应文件。

## 1. 构建、测试与验收真相底座

- [x] **1.1 根构建接入 `weft-engine` 并产出双库** — 验收：全新 build 目录执行标准 `cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build -j` 同时产出 `build/libweft.so` 与 `build/libweft-engine.so`（或统一输出目录并在 `$ORIGIN` 可解析），`nm -D` 分别显示 16/13 个约定导出；缺少 box64 子模块或引擎编译失败时根构建非零失败；用 `weft_load(NULL)` smoke 验证引擎能被加载。
  - 依赖：无（可与后续红测并行，但实现完成后其它测试以其产物为准）
  - 文件所有权：`CMakeLists.txt`、`cmake/**`、`tests/spikes/` 构建 smoke、`docs/testing.md`/`docs/packaging.md` 构建段落（不修改 `third_party/box64/**`，通过根 CMake 外部构建/custom target 接入）
  - TDD/实现要点：先记录当前 clean build 缺 `libweft-engine.so`/测试静默跳过的红证；以 `add_subdirectory`/ExternalProject/custom target 将 box64 `weft-engine` 接入根构建，显式声明 Weft/测试/打包对引擎 target 的依赖；处理输出目录与 `$ORIGIN` 查找；不要通过手工 copy 或修改宿主环境规避。
  - 验证命令：`rm -rf build-clean && cmake -S . -B build-clean -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build-clean -j && test -f build-clean/libweft.so && test -f build-clean/libweft-engine.so && nm -D --defined-only build-clean/libweft-engine.so | grep -q weft_engine_call`

- [x] **1.2 CTest 超时、可审计 SKIP 与测试环境真实性** — 验收：`cmake/WeftTests.cmake` 注册的测试各自有合理 `TIMEOUT`；在缺少 `build/libweft-engine.so` 或 `zig` 的受控环境运行 `ctest` 时，相关测试输出可审计的 SKIP/FAIL 并带原因，PASS 计数不把被跳过的真实引擎检查计入；在完整环境运行 `ctest` 时这些真实路径实际执行。修复 `tests/unit/bridge/test_callback.c`、`tests/unit/loader/test_dlclose.c`、`tests/unit/runtime/test_thread.c`、`test_memory.c`、`test_fork.c`、`tests/unit/signal/test_forward.c` 中缺引擎/`zig` 时 `return` 或 `g_pass++` 的行为。
  - 依赖：`1.1`（需要双库存在以区分“真实执行”与“缺依赖跳过”）
  - 文件所有权：`cmake/WeftTests.cmake`、`tests/unit/bridge/test_callback.c`、`tests/unit/loader/test_dlclose.c`、`tests/unit/runtime/test_thread.c`、`tests/unit/runtime/test_memory.c`、`tests/unit/runtime/test_fork.c`、`tests/unit/signal/test_forward.c`、`docs/testing.md`
  - TDD/实现要点：先写一个缺依赖/超时最小 bad fixture 验证当前 harness 会误报通过或长时间挂起；再引入统一 `WEFT_TEST_SKIP`/退出码或 CTest `SKIP_RETURN_CODE` 机制、`TIMEOUT`、真实引擎可用性检测；缺依赖测试只能 SKIP/FAIL，SKIP 不计入真实集成通过数。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -N && WEFT_FORCE_NO_ENGINE=1 ctest --test-dir build --output-on-failure -R 'unit_(bridge_callback|loader_dlclose|runtime_thread|runtime_memory|runtime_fork|signal_forward)'`（按实际跳过变量名验证 SKIP 清单，并确认完整环境同命令实际执行）

- [x] **1.3 弱断言修复与真实 suite 负向自检（TDD 红→绿）** — 验收：`registry_runner.c` 的 `case_lazy_unresolved_safe` 对“未解析符号调用静默成功/未调用宿主函数”输出 FAIL 并返回非零；`fork_runner.c` 的 vfork/clone 子进程被任意信号（含 SIGSEGV）杀死时 FAIL 而非 SKIP；`exit_legacy/repro.sh` 精确验证预期退出码/崩溃行为；`memory/host_memory.c` 同时断言 guest PC、ELF 路径、符号/偏移；删除 `signals/host_runner.c` 重复检查并补 raw `weft_dlsym` 不可直接调用断言；真实 suite（abi/callbacks/loader/deps_check）的 `--tamper` 纳入 `run_all.sh --self-check` 并产生非零失败。
  - 依赖：`1.1`、`1.2`
  - 文件所有权：`tests/initial/suites/registry/registry_runner.c`、`tests/initial/suites/fork/fork_runner.c`、`tests/initial/suites/exit_legacy/repro.sh`、`tests/initial/suites/memory/host_memory.c`、`tests/initial/suites/signals/host_runner.c`、`tests/initial/suites/abi/abi_runner.c`、`tests/initial/suites/callbacks/runner.c`、`tests/initial/suites/loader/loader_runner.c`、`tests/initial/suites/deps_check/run.sh`、`tests/initial/run_all.sh`、`docs/testing.md`
  - TDD/实现要点：先注入/保留当前弱断言行为并运行确认“缺陷存在但 suite PASS/退出 0”（红证）；再改测试为强断言/精确退出码/SKIP 白名单；对每个真实 suite 执行 `--tamper` 或等价负向注入验证会 FAIL；修正 `run_all.sh` 判定逻辑不把非零/FAIL 父进程吞掉。
  - 验证命令：`tests/initial/run_all.sh --self-check && tests/initial/suites/registry/run.sh --tamper`（预期 tamper 返回非零；对 abi/callbacks/loader/deps_check 分别执行 tamper 并断言非零；正向 suite 全部 PASS）

- [x] **1.4 测试临时目录、per-case 超时、进程组清理与 dynarec 拦截器（TDD 红→绿）** — 验收：`/tmp/opencode`、`/tmp/weft_bridge_guest_*` 等硬编码改为 `TMPDIR`/`mkdtemp` 受控临时根，失败/崩溃路径清理；所有 suite 的 `waitpid` 有 per-case 超时，`run_all.sh` 使用进程组/`setsid`+killpg 或等价机制终止超时 suite，无孤儿进程；直接运行单 suite 遇 guest 死循环会超时 FAIL 而非无限挂起；`--dynarec 1` 拦截器不绕过显式 `cfg.dynarec=0/1` 的公共 API 用例，registry 公共路径在 dynarec 模式下真实使用 dynarec。
  - 依赖：`1.2`、`1.3`
  - 文件所有权：`tests/unit/runtime/test_context.c`、`tests/unit/runtime/test_memory.c`、`tests/unit/bridge/test_callback.c`、`tests/initial/run_all.sh`、`tests/initial/suites/basic/runner_basic.c`、`tests/initial/suites/negative/runner_negative.c`、`tests/initial/suites/abi/abi_runner.c`、`tests/initial/suites/callbacks/runner.c`、`tests/initial/suites/registry/public_api_runner.c`、`tests/initial/suites/isa/isa_runner.c`、`tests/initial/suites/loader/loader_runner.c`、其它涉及 hardcode temp/timeout 的 suite 脚本
  - TDD/实现要点：先构造超时/孤儿/空 `TMPDIR`/dynarec 拦截器最小失败夹具，确认旧 harness 会挂起、残留或误测；再统一 timeout/清理/临时目录 helper 与 dynarec 拦截规则（显式配置保留，缺省配置按 `--dynarec` 注入）；在失败/信号路径也清理临时目录。
  - 验证命令：`TMPDIR=$(mktemp -d) ctest --test-dir build --output-on-failure`；在空 `TMPDIR` 下运行 `tests/initial/run_all.sh`；用超时 fixture 直接运行单个 suite `run.sh` 确认超时 FAIL 且 `pgrep` 无残留；`tests/initial/run_all.sh --dynarec 1 registry` 观察公共路径实际走 dynarec

- [x] **1.5 打包/符号/依赖验收脚本精确化（TDD 红→绿）** — 验收：`packaging/verify_package.sh` 精确校验 `libweft.so` 16 个公开导出和 `libweft-engine.so` 全部 13 个（含 `weft_engine_set_callback_dispatcher`、`weft_engine_invalidate_callback_bridge`）导出；显式拒绝 `my_*`/`my32_*` 与未授权 LOCAL 符号；对现有 `nm -D` 中 `calloc/dlopen/dlsym/free` LOCAL 条目要么消除、要么列入脚本允许 glue 并在文档说明；`DT_NEEDED`/`ldd` 检查包含 `libbox64`、`libbox64-shared`、`libnbl`、`libpython3`；通过临时假产物/篡改脚本确认缺导出、内部符号、禁用依赖都会非零失败；`weft.map`/version script 与文档核验命令一致。
  - 依赖：`1.1`
  - 文件所有权：`packaging/verify_package.sh`、`weft.map`、`docs/packaging.md`、`docs/architecture.md`（符号核验段落）、`tests/` 下相关包装验收 fixture（如需要）
  - TDD/实现要点：先构造缺 `set_callback_dispatcher`、多出 `my_exit`、多出 `libpython3.so` 依赖等假 `nm`/假库测试当前脚本是否漏报（红）；再改脚本用精确白名单/黑名单和 `readelf`/`ldd` 检查；同步所有构建/打包/文档命令。
  - 验证命令：临时篡改产物清单/符号表运行 `packaging/verify_package.sh` 必须失败；对真实产物运行返回 0 并输出完整允许符号/依赖证明

- [x] **1.6 ASan+UBSan 与 TSan 验证目标/压力骨架** — 验收：项目提供可重复的 ASan+UBSan 与 TSan（或平台等价）构建/运行入口（CMake preset/脚本/目标均可），可构建并运行最小并发/生命周期用例；当前环境若工具链不支持的项记录明确原因与替代验证命令。
  - 依赖：`1.1`、`1.2`、`1.4`（串行共享 `docs/testing.md`）
  - 文件所有权：`CMakeLists.txt`、`cmake/**`（除 1.2 已完成的 `cmake/WeftTests.cmake` 改动外，不并发修改该文件）、`tests/stress/**`、`docs/testing.md`、`tests/` 下最小消毒器 smoke
  - TDD/实现要点：先写能触发已知 UAF/竞争路径的最小 stress fixture（例如并发 callback 注册/分发、线程池卸载重载、大栈参数），在普通析构下保存红证/崩溃日志；配置 sanitizer 编译选项（仅测试/工具目标，不污染发布产物）与脚本入口。
  - 验证命令：按文档执行 ASan+UBSan 最小压力测试与 TSan 最小压力测试（或输出明确平台限制及替代检查），确认命令/返回码可复现

- [x] **1.7 构建/测试/打包文档同步** — 验收：`docs/testing.md`、`docs/packaging.md`、`docs/architecture.md` 中根构建步骤、引擎产物位置、CTest 超时/SKIP 规则、真实 suite 自检命令、符号/依赖验收命令与实际一致；按文档从干净目录执行成功。
  - 依赖：`1.1`、`1.2`、`1.3`、`1.4`、`1.5`、`1.6`
  - 文件所有权：`docs/testing.md`、`docs/packaging.md`、`docs/architecture.md`
  - 实现要点：删除“另行配置 build/box64 才能得到引擎”的旧说明；写明所有 SKIP 必须可审计、真实意图可确认；记录 sanitizer/平台限制与替代检查；确保文档不含未实现承诺。
  - 验证命令：逐条复制文档中的 clean build / ctest / run_all / package verify 命令执行并核对结果

## 2. 单例上下文、ABI 版本与生命周期/锁

- [x] **2.1 测试契约（红）：ABI 版本握手与集中 engine bridge** — 验收：新增单元测试在 mock 引擎/伪造版本下能失败：`weft_config`/`weft_engine_config` 缺版本/尺寸校验、不同引擎 ABI 版本未被拒绝、`libweft-engine.so` 首次加载失败被永久缓存、重复 dlopen 分散在多个模块时无法统一注入。运行测试确认当前实现按预期失败（红），保存失败证据。
  - 依赖：`1.4`（需 1.4 先完成共享测试文件修改）
  - 文件所有权：`tests/unit/runtime/test_context.c`、`tests/unit/loader/test_dl_api.c`、`tests/unit/signal/test_forward.c`、`tests/unit/bridge/test_callback.c`、`tests/fixtures/mock_engine/**`（如需要新建）
  - TDD/实现要点：只写测试与最小 mock 引擎/loader（不实现生产逻辑）；覆盖版本不匹配、引擎缺符号、瞬时加载失败后重试、结构尺寸字段；若新字段尚不存在，先提交测试并以编译失败作为红证，由 2.2 补头文件/API 后转绿；红测输出必须明确指向设计 D2。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_context|loader_dl_api|signal_forward|bridge_callback'`（预期新增断言失败并记录）

- [x] **2.2 实现 ABI 版本/结构尺寸与集中 engine bridge** — 验收：`weft_config`/`weft_engine_config` 增加版本/尺寸字段并通过 `weft_engine_abi_version`/等价能力校验；`src/api/engine_bridge.c` 统一加载/解析/缓存引擎（仅在全部符号成功后置 resolved，失败可重试），context/callback/loader/signal 不再重复 dlopen；2.1 测试转绿，旧公开 API 测试更新。
  - 依赖：`2.1`（box64 串行链首任务）
  - 文件所有权：`include/weft_types.h`、`include/weft_engine.h`、`src/api/engine_bridge.c`（新建）、`src/api/engine_bridge.h`（新建）、`src/runtime/context.c`、`src/api/callback_api.c`、`src/api/loader_api.c`、`src/signal/forward.c`、`tests/unit/runtime/test_context.c`、`tests/unit/loader/test_dl_api.c`、`tests/unit/signal/test_forward.c`、`tests/unit/bridge/test_callback.c`、`third_party/box64/libweft/weft_engine.c`（仅导出 ABI 版本/结构校验）
  - TDD/实现要点：先运行 2.1 红测；实现集中 bridge 的加载/符号表/版本校验/失败重试；更新所有调用点到统一函数表；补齐平滑错误文本；本任务不修改 box64 其他源码。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_context|loader_dl_api|signal_forward|bridge_callback'`

- [x] **2.3 测试契约（红）：单例上下文、配置冲突、错误存储与旧结构删除** — 验收：新增/扩展测试验证当前行为失败：重复 `weft_load` 相同配置返回独立指针而非同一引用、不同配置未报冲突；`weft_dlerror`/错误设置对伪造/卸载指针创建全局节点；4096+ 次 load/unload 出现 live-slot 满/假成功；`g_retired_ctxs`/per-ctx stub 增长；删除跨 ctx callback 搜索后隔离语义；错误存储应线程局部固定槽。
  - 依赖：`1.2`、`2.2`
  - 文件所有权：`tests/unit/runtime/test_context.c`、`tests/unit/loader/test_dl_api.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/api/test_method_stub.c`
  - TDD/实现要点：写单线程/并发测试验证单例引用计数、配置深比较冲突、错误槽隔离、长循环内存/live 检查；测试不依赖旧“多 ctx 独立”语义；保存 2.3 红证。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_context|loader_dl_api|method_stub'`（预期新增断言失败）

- [x] **2.4 实现单例 `weft_ctx` 引用计数、错误 TLS 与旧结构清理** — 验收：重复 `weft_load` 相同配置返回同一活动句柄并增加引用、不同配置返回 `NULL` 且 `weft_dlerror(NULL)` 给出冲突；最后 unload 后销毁引擎并允许按新配置重载；删除 `g_live_slots`/`g_retired_ctxs`/per-ctx `g_ctx_list` 与跨 ctx callback 搜索；错误存储改为 TLS 固定槽、不为非法/已卸载指针创建全局节点；`weft_method_stub`/`weft_dlsym_with_signature` 对已卸载/伪造 ctx 明确失败且不泄漏；2.3 转绿。
  - 依赖：`2.3`
  - 文件所有权：`src/runtime/context.c`、`src/runtime/error.c`、`src/runtime/weft_runtime.h`、`src/loader/dl_api.c`、`src/api/callback_api.c`、`src/api/signature_api.c`、`tests/unit/runtime/test_context.c`、`tests/unit/loader/test_dl_api.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/api/test_method_stub.c`
  - TDD/实现要点：先确认 2.3 红测；实现单例状态机（含引用/配置字符串深比较、关闭中状态）、TLS 错误槽、删除旧 live-slot/tombstone/跨 ctx 列表；更新所有调用点与新 API 语义；保留小型持久 handle 防 ABA；单例/配置冲突迁移说明由 2.11 统一同步到 `docs/api.md`。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_context|loader_dl_api|bridge_callback|method_stub'`

- [x] **2.5 测试契约（红）：活动调用 pin、BUSY 卸载、锁序与 fini 重入** — 验收：新增测试验证当前失败：在途 guest 调用/回调/信号/loader `dlopen/dlsym/dlclose` 操作期间最后一次 `weft_unload` 直接销毁引擎（UAF/崩溃）；回调内重入 unload 未返回 `WEFT_ERR_BUSY`；持 `g_state_lock` 执行 guest fini 时 fini 重入 `weft_load/weft_dlerror` 自死锁；锁序断言/ABBA 用例可捕获反转；保存红证。
  - 依赖：`2.4`、`1.6`
  - 文件所有权：`tests/unit/runtime/test_context.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/runtime/test_fork.c`、`tests/unit/runtime/test_thread.c`、`tests/initial/suites/basic/**`（并发 unload/fini fixture，如需要）
  - TDD/实现要点：用线程 barrier/延迟回调稳定复现，不在测试中 sleep 依赖；用 fork 隔离可能崩溃用例；对锁序测试使用 debug 构建断言或 trace hook；记录 red 输出。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_context|bridge_callback|runtime_fork|runtime_thread'`（预期新增用例失败/超时并记录）

- [x] **2.6 实现活动引用/closing、锁序与锁外清理** — 验收：guest call/callback/signal/loader API 活动引用计数正确；有活动引用时最终 `weft_unload` 返回 `WEFT_ERR_BUSY` 且不释放状态；回调内重入 unload 返回 BUSY；静默后卸载按“阻止新调用→安全失效旧桩→清理 guest/回调→释放引擎”执行；guest fini/engine cleanup 在 `g_state_lock` 外；模块锁内不调用引擎 hook/guest/用户回调；锁序文档/断言生效；2.5 转绿，并发用例和 ASan/TSan 最小用例通过。
  - 依赖：`2.5`
  - 文件所有权：`src/runtime/context.c`、`src/runtime/weft_runtime.h`、`src/api/loader_api.c`、`src/api/callback_api.c`、`src/api/signature_api.c`、`src/api/runtime_api.c`、`src/signal/forward.c`、`tests/unit/runtime/test_context.c`、`tests/unit/bridge/test_callback.c`（不修改 `third_party/box64/**`；若确需引擎侧活动状态/cleanup 支持，在报告中列出需求，由 box64 串行链上的 2.8/2.10/3.5 实现）
  - TDD/实现要点：先运行 2.5 红测；实现原子 active count/generation/closing 状态与锁层次 helper；卸载锁内只转移状态、锁外 cleanup；在所有 API 入口校验 closing 并 pin；添加 debug 锁序断言/工具；跨模块 hook 调用改为锁外引用；锁序/生命周期文档由 2.11 统一更新。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_context|bridge_callback|runtime_fork|loader_dl_api' && tests/unit/runtime/test_context`（并发用例/ASan 压力按 1.6 入口运行）

- [x] **2.7 测试契约（红）：线程 TLS `x64emu_t` 跨卸载/重载与 key 泄漏** — 验收：新增测试验证当前失败：线程池线程调用 guest 后保持存活，另一线程最后一次 unload 再 load，旧线程再次调用 guest 使用已释放 context（UAF/崩溃）；重复 load/unload 后 pthread key/线程栈无界增长；线程退出时对已释放 context 执行清理。
  - 依赖：`2.4`、`2.6`、`1.6`
  - 文件所有权：`tests/unit/runtime/test_thread.c`、`tests/initial/suites/threads/**`（线程池重载/退出 fixture）
  - TDD/实现要点：先构造长生命周期线程池（初始化前/后）与重复 load/unload 循环；通过 ASan/崩溃/计数断言捕获旧 emu 复用与 key 泄漏；保存红证。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R runtime_thread`（预期新增用例失败）及 `tests/initial/suites/threads/run.sh --compile`

- [x] **2.8 实现每线程 emulator 生命周期与 context/generation 校验** — 验收：`ensure_emu` 校验 `emu->context`/引擎 generation，不匹配时销毁旧 TLS emu 并重建；引擎清理/卸载覆盖其它存活线程 emu 的失效或 detach，避免悬垂 context；`fini_pthread_helper` 删除/复位 pthread key；线程池重载、重复 load/unload、线程退出用例全绿，ASan 无 UAF/无报错，pthread key/栈不增长。
  - 依赖：`2.7`、`2.2`（box64 串行链前驱）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/libtools/threads.c`、`third_party/box64/src/box64context.c`（按需）、`tests/unit/runtime/test_thread.c`、`tests/initial/suites/threads/**`
  - TDD/实现要点：先确认 2.7 红测；实现 emu 与 generation/context 绑定、旧 emu 安全销毁或线程登记 cleanup、pthread key 生命周期；注意与 2.6 active pin 协议一致；运行 ASan/线程压力回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R runtime_thread && tests/initial/suites/threads/run.sh`

- [x] **2.9 测试契约（红）：atfork 单次注册、子进程锁复位与用户回调顺序** — 验收：新增测试验证当前失败/风险：多次 load/unload 后 `pthread_atfork` 回调累积并重复执行旧 context；fork 时另一线程正在注册 atexit，子进程清理锁死锁；用户 child 回调在内部锁未复位/仍持锁时执行；fork 非静默点子进程看到半更新链表；保存红/压力证据。
  - 依赖：`2.4`、`2.8`、`1.6`
  - 文件所有权：`tests/unit/runtime/test_fork.c`、`tests/initial/suites/fork/**`
  - TDD/实现要点：构造静默点 fork、并发 atexit fork、多次 load/unload 后 fork、用户 child 回调重入 API 等用例；在 fork 子进程内用超时/探针判断死锁/半状态；先确认当前红。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R runtime_fork && tests/initial/suites/fork/run.sh --compile`（预期新增用例失败/超时）

- [x] **2.10 实现 atfork 单例注册、prepare 静默与 child 锁/回调顺序** — 验收：atfork 只注册一次（动态读取 active engine/ctx），重复 load/unload 不再累积；prepare 按固定锁序 quiesce 或在活动操作时明确失败；child 先重置全部内部锁（含 `cleanup_mutex`、loader/registry/bridge/signal/dl_api/fork/engine op lock），再执行用户 child 回调；用户回调不在持内部锁时执行；2.9 用例全部通过，fork/zygote 回归与 exit suite 无回归。
  - 依赖：`2.9`、`2.8`（box64 串行链前驱）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/box64context.c`、`third_party/box64/src/tools/cleanup.c`、`third_party/box64/src/libtools/signals.c`（仅 atfork 单次注册）、`third_party/box64/src/custommem.c`（仅 atfork 单次注册）、`src/runtime/fork.c`、`src/runtime/context.c`、`src/api/runtime_api.c`、`src/api/loader_api.c`、`src/api/callback_api.c`、`src/loader/dl_api.c`、`tests/unit/runtime/test_fork.c`、`tests/initial/suites/fork/**`
  - TDD/实现要点：先确认 2.9 红测；实现全局 atfork 静默锁序/重入保护（与 2.6 锁序一致）、单一注册与 child 重置顺序；如需跨模块锁 list，提供统一 `weft_runtime_reset_locks_after_fork`；补 cleanup_mutex atfork 复位；运行 fork/exit/thread 压力回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_fork|runtime_context' && tests/initial/suites/fork/run.sh`

- [x] **2.11 文档：单例上下文、ABI 版本、活动调用/锁序/fork 契约** — 验收：`docs/api.md` 明确单例引用计数、配置冲突、BREAKING 迁移、活动调用 BUSY、错误存储/卸载限制；`docs/architecture.md` 记录锁序、活动 pin、线程 TLS、fork/atfork 契约；与实际实现/测试一致，无“多 ctx 独立配置”旧描述。
  - 依赖：`1.7`、`2.2`、`2.4`、`2.6`、`2.8`、`2.10`
  - 文件所有权：`docs/api.md`、`docs/architecture.md`
  - 实现要点：更新所有公开契约/示例/限制；review-findings 对应状态统一由 7.4 回写；不修改代码之外实现。
  - 验证命令：按文档中的单例/冲突/BUSY/fork 示例运行对应测试/示例，`openspec validate weft-runtime-hardening --strict`

## 3. Callback 注册表、bridge 与 stub 精确生命周期

- [x] **3.1 测试契约（红）：callback state/entry UAF、并发剪枝与 registry 生命周期** — 验收：新增/扩展并发测试可稳定触发当前缺陷：callback dispatch/foreach/resolver 解锁后访问被 `prune/destroy` 释放的 entry（ASan）；`weft_callback_ctx_destroy` 释放 state/registry 后引擎仍调用 resolver/dispatcher；并发注册/注销/分发/foreach 出现 UAF/崩溃；保存红证。
  - 依赖：`1.2`、`1.6`、`2.4`
  - 文件所有权：`tests/unit/registry/test_registry.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/bridge/test_callback_lifecycle.c`、`tests/stress/callback/**`（callback 并发 fixture）
  - TDD/实现要点：使用 barrier/延迟 dispatch + 并发 prune/unregister；在 ASan/TSan 下运行；测试应不依赖特定调度顺序；记录红输出/失败断言。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'registry_registry|bridge_callback'`（预期新增用例失败/ASan 报告）

- [x] **3.2 测试契约（红）：ABBA 死锁、精确失效、stub 泄漏与 bridge 清理** — 验收：新增测试/压力用例验证当前失败：并发 `dlopen`/符号解析与 `register_hostfunc` barrier 交错可死锁/超时；`dlclose` 关闭库 B 导致库 A stub 失效；卸载后旧 stub 进入已卸载代码；注销/卸载后 bridge 记录被释放仍可达；退役 stub/`x87_thunk` 反复创建内存增长；`dl_api` ops 并发 clear 无 pin UAF；注册冲突/vaargs/运行时 V/x87 失败行为按规格失败；保存红证。
  - 依赖：`3.1`、`2.6`
  - 文件所有权：`tests/unit/bridge/test_callback.c`、`tests/unit/loader/test_dlclose.c`、`tests/unit/api/test_method_stub.c`、`tests/unit/bridge/test_vaargs_policy.c`、`tests/initial/suites/registry/**`、`tests/initial/suites/callbacks/**`、`tests/stress/callback/**`
  - TDD/实现要点：分别构造 ABBA barrier 用例、stub 归属/卸载用例、retired 循环内存用例、registration TOCTOU/vaargs/V/x87 用例；在超时保护下确认死锁（红），不留下阻塞进程。
  - 验证命令：`cmake --build build -j && timeout 60s ctest --test-dir build --output-on-failure -R 'bridge_callback|loader_dlclose|method_stub|bridge_vaargs_policy'`（预期新增失败/超时/ASan 报告）

- [x] **3.3 实现 callback state/entry 引用计数/epoch 与安全销毁** — 验收：registry entry 与 callback state 使用引用/epoch 延迟回收；`find_by_*`、`foreach`、resolver、dispatch 解锁后持引用或不可变快照；`prune/destroy` 等最后引用释放后回收；state 销毁先阻断新分发并等待/延迟在途调用；3.1 用例在 ASan/TSan 下通过；不破坏既有注册查询语义。
  - 依赖：`3.2`（含 3.1 红测与 2.6 前置，串行共享 `src/api/callback_api.c` 与共享测试文件）
  - 文件所有权：`src/registry/registry.c`、`src/registry/weft_registry.h`、`src/api/callback_api.c`、`src/bridge/callback.c`、`src/bridge/vaargs.c`、`src/bridge/hostfunc.c`、`tests/unit/registry/test_registry.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/bridge/test_callback_lifecycle.c`、`tests/stress/callback/**`
  - TDD/实现要点：先确认 3.1 红；实现 lock-free/原子引用 helper 与 delayed reclaim（避免在锁内 callback/free）；统一 registry/callback 契约并文档化；运行并发/ASan 回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'registry_registry|bridge_callback'`（在 1.6 ASan 入口复跑）

- [x] **3.4 实现锁序消除 ABBA、精确 stub/handle 失效、stub 有界回收与 teardown 顺序** — 验收：持 `g_cb_lock` 时不调用引擎 hook；resolver 不在引擎 `op_lock` 内取 `g_cb_lock`；并发 dlopen/register barrier 用例有限时间完成；`dlclose` 仅失效对应库最后引用/stub，注销只失效匹配 bridge，其它库 stub 保持可用；卸载先阻断新调用/等待在途再关库/释放记录；`g_retired_stubs` 改为安全失败代码入口 + 引用/epoch 有界回收（或同等无泄漏设计）；`dl_api` ops 有 pin/锁保护；3.2 中对应用例转绿。
  - 依赖：`3.2`、`3.3`、`2.6`
  - 文件所有权：`src/api/callback_api.c`、`src/api/loader_api.c`、`src/api/signature_api.c`、`src/api/runtime_api.c`、`src/loader/dl_api.c`、`src/registry/registry.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/bridge/test_callback_lifecycle.c`、`tests/unit/loader/test_dlclose.c`、`tests/unit/api/test_method_stub.c`、`tests/initial/suites/registry/**`
  - TDD/实现要点：先确认 3.2 红测；实现锁外 hook 调用/快照 resolver、stub 记录所属 handle/entry、延迟回收与安全失败 trampoline、teardown 顺序、ops pin；不要把永久 quarantine 作为唯一防 UAF 手段；运行并发/超时/ASan 回归。
  - 验证命令：`timeout 120s ctest --test-dir build --output-on-failure -R 'bridge_callback|loader_dlclose|method_stub' && tests/initial/suites/registry/run.sh`

- [x] **3.5 实现通用 callback dispatcher、移除不安全 NBL→box64 wrapper fallback、注册原子性与 vaargs/x87 失败语义** — 验收：hostfunc callback bridge 必须安装通用 dispatcher；无 dispatcher 且不在显式安全白名单时返回 `WEFT_ERR_UNSUPPORTED`，`iFS`/`iFb`/`iFI` 不再错误调用 `io_convert`/XCB；registry 注册接口原子返回 `created`，hostfunc 绑定失败回滚只注销本次创建的条目；`registry.c` 与公共 callback 注册的别名/重复/tombstone/prune 契约统一（契约文字由 3.6 写入 `docs/api.md`）；`NULL_TERMINATED` 仅接受 `'p'` 在注册阶段报错；运行时签名拒绝尾部 `V`；callback 失败/注销路径 x87 返回值清零并更新栈；对应 3.2 用例全部转绿。
  - 依赖：`3.2`、`3.4`、box64 串行链前驱 `2.10`（本任务为链上任务，修改 `third_party/box64/libweft/weft_engine.c` 的 bridge/cleanup/dispatcher 相关部分）
  - 文件所有权：`src/bridge/**`、`src/registry/registry.c`、`src/registry/weft_registry.h`、`src/api/callback_api.c`、`third_party/box64/libweft/weft_engine.c`（相关 bridge/cleanup/fallback 部分）、`tests/unit/bridge/**`、`tests/unit/registry/test_registry.c`、`tests/initial/suites/callbacks/**`
  - TDD/实现要点：先确认 3.2 红测；实现 dispatcher 强制/安全白名单、删除危险 fallback、原子注册/回滚、vaargs 策略统一校验、运行时 V 拒绝、x87 失败零返回、registry/callback 契约统一；运行真实 engine/ASan 回归；文档契约由 3.6 统一写入。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'bridge_callback|bridge_vaargs_policy|registry_registry' && tests/initial/suites/callbacks/run.sh --compile`

- [x] **3.6 文档：callback/stub 生命周期与注册契约** — 验收：`docs/api.md`/`docs/architecture.md` 记录 callback 失效/卸载顺序、stub 归属失效、bridge tombstone/延迟回收、注册别名/冲突/vaargs 限制、x87 失败返回语义；与实际实现和测试一致。
  - 依赖：`2.11`、`3.5`
  - 文件所有权：`docs/api.md`、`docs/architecture.md`
  - 实现要点：更新所有公开契约/限制/示例；标注 NBL 签名字母与 box64 wrapper 不互换；review-findings 对应状态统一由 7.4 回写。
  - 验证命令：按文档示例运行对应单测/suite，`openspec validate weft-runtime-hardening --strict`

## 4. ABI、签名、调用帧与 x87

- [x] **4.1 测试契约（红）：签名 IR、布局/零宽位域、A/V 拒绝与 runtime V** — 验收：新增/扩展测试验证当前失败：union 零宽位域尺寸/对齐错误；顶层数组/非法位宽等错误行为；host→guest `A`/静态 `V` 未被拒绝而错误生成 stub；运行时签名接受尾部 `V`；`_Complex`/非法签名错误处理。保存红证。
  - 依赖：`3.6`（组间共享 bridge/API 与测试文件串行；同时覆盖 2.2 前置）
  - 文件所有权：`tests/unit/abi/test_layout.c`、`tests/unit/sig/test_sig.c`、`tests/unit/api/test_method_stub.c`、`tests/unit/abi/test_vaargs.c`
  - TDD/实现要点：只写测试与 GCC oracle 数据；覆盖 `union { char a; int :0; }` size/align=1、正确位域/数组、顶层数组拒绝、host→guest A/V 拒绝、runtime `V` 拒绝；保存红输出。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'abi_layout|sig_sig|method_stub|abi_vaargs'`（预期新增断言失败）

- [x] **4.2 实现结构化签名 IR 校验、零宽位域与不支持 A/V 拒绝** — 验收：公开 NBL 风格签名解析为结构化 IR 并用于后续布局/编组；修复 union 零宽位域布局；非法/顶层数组/非法位宽返回明确错误；host→guest `A` 与静态 `V` 在 stub 创建前返回 `WEFT_ERR_UNSUPPORTED`；运行时签名解析拒绝尾部 `V`；`NULL_TERMINATED` 与运行时校验共享规则；4.1 测试转绿。
  - 依赖：`4.1`
  - 文件所有权：`src/sig/sig_parse.c`、`src/sig/weft_sig.h`、`src/abi/layout.c`、`src/abi/weft_abi.h`、`src/api/signature_api.c`、`src/bridge/callback.c`、`src/bridge/vaargs.c`、`src/abi/vaargs.c`、`tests/unit/abi/test_layout.c`、`tests/unit/sig/test_sig.c`、`tests/unit/api/test_method_stub.c`、`tests/unit/abi/test_vaargs.c`
  - TDD/实现要点：先确认 4.1 红；集中类型校验 helper，修正布局顺序与边界；在 stub/vaargs 入口拒绝未支持能力并保留清晰错误；运行 GCC oracle/负向测试。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'abi_layout|sig_sig|method_stub|abi_vaargs'`

- [x] **4.3 测试契约（红）：统一 guest frame、mem_ops、va_list 与整数归一化一致性** — 验收：新增跨入口测试验证当前分歧：固定/变参/回调/返回解包对 negative int32 高 64 位不一致；A-tail 直接解引用 guest `va_list`/`overflow_arg_area` 绕过 `mem_ops` 与边界（伪造指针测试）；`mem.read` hook 下 A-tail 失败/越界；保存红证。
  - 依赖：`4.2`
  - 文件所有权：`tests/unit/abi/test_vaargs.c`、`tests/unit/abi/test_classify.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/bridge/test_vaargs_policy.c`、`tests/unit/stub/test_ffi_stub.c`
  - TDD/实现要点：建立跨入口一致性 matrix（int8/16/32/64、unsigned、pointer、struct 返回、va_list）；构造 guest 伪造 `va_list` 与自定义 `mem.read` 钩子测试；先确认当前错误/越界/崩溃红证。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'abi_vaargs|abi_classify|bridge_callback|bridge_vaargs_policy|stub_ffi_stub'`（预期新增用例失败）

- [x] **4.4 实现统一 guest frame reader/writer 与 va_list 边界** — 验收：实现统一 frame 访问器（寄存器游标、栈溢出、sret、返回、`mem_ops`、地址/长度溢出、guest 栈上下界）；替换 `x64_pack.c`/`va_pack.c`/`bridge/callback.c`/`bridge/vaargs.c` 的重复逻辑；A-tail 通过 `mem_ops` 校验并读取 `va_list` 结构与槽，不裸解引用/越界；子字宽整数归一化规则唯一并跨路径一致；4.3 测试全部转绿。
  - 依赖：`4.3`
  - 文件所有权：`src/abi/x64_pack.c`、`src/stub/va_pack.c`、`src/bridge/callback.c`、`src/bridge/vaargs.c`、`src/abi/vaargs.c`、`src/abi/layout.c`、`src/abi/weft_abi.h`、`src/abi/vaargs.h`、`src/bridge/weft_bridge.h`、`tests/unit/abi/**`、`tests/unit/bridge/**`、`tests/unit/stub/**`
  - TDD/实现要点：先确认 4.3 红测；新建/整理统一 reader/writer 模块并让四处调用；所有 guest 内存访问走带界线的 reader（直连快路径也要校验）；统一 normalize helper；保持 libffi 类型映射兼容；运行跨入口/ASan/负向回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'abi_|bridge_|stub_'`

- [x] **4.5 测试契约（红）：引擎拥有调用栈、大栈参数、seccomp 与固定 4096 窗口** — 验收：新增测试验证当前失败：宿主→guest 每次分配/清零 64KiB 伪栈；>4KiB 栈参数在 `weft_relocate_external_stack` 截断或错误；参数帧 <4096 时越界读宿主堆/Copy；`process_vm_readv` 被禁后回退到无 guard 宿主栈（大栈帧写穿/崩溃）；`prepare_x64_frame` 固定 4096 读取在页边界/小栈失败或 SIGSEGV；保存红证。
  - 依赖：`4.4`、`1.6`
  - 文件所有权：`tests/unit/api/test_method_stub.c`、`tests/unit/bridge/test_vaargs_policy.c`、`tests/initial/suites/abi/**`（大参数/大栈帧 guest fixture）、`tests/initial/suites/callbacks/**`（页边界/小栈 fixture）、`tests/stress/stack/**`
  - TDD/实现要点：写 9KB/16KB 栈参数 guest 函数、128KiB 以上栈帧、接近 guard/页边界调用点、seccomp/拦截 `process_vm_readv`（可注入 hook/包装）fixture；在 fork 隔离子进程中验证崩溃/错误；保存红证。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'method_stub|bridge_vaargs_policy' && tests/initial/suites/abi/run.sh --compile`

- [x] **4.6 实现引擎拥有 per-thread guest 栈与精确调用帧接口** — 验收：引擎提供栈参数缓冲区/长度接口并在受保护 per-thread guest 栈上构造调用帧；删除 stub `posix_memalign/memset` 64KiB 伪栈；删除 `weft_relocate_external_stack` 固定 4096 `process_vm_readv` 复制与失败回退；`prepare_x64_frame` 不再固定预读 4096，按实际 `mem_ops`/栈边界惰性读取；>4KiB 栈参数、大栈帧、页边界、seccomp 禁用 `process_vm_readv` 用例全绿，无宿主堆越界/无 guard 绕过；并修复 `weft_engine_call` 对未解析 lazy 符号失败（`emu->quit`/`emu->error`/`dl_has_error()`/`R_RIP` 等）的错误传播并设置 `weft_dlerror`、返回非 `WEFT_OK`，使 1.3 的 registry 正向 `case_lazy_unresolved_safe` 转绿。
  - 依赖：`4.5`、`3.5`（box64 串行链前驱）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/custommem.c`（如需要栈边界接口）、`src/api/signature_api.c`、`src/bridge/vaargs.c`、`src/bridge/vaargs.h`、`src/api/loader_api.c`、`tests/unit/api/test_method_stub.c`、`tests/unit/bridge/test_vaargs_policy.c`、`tests/initial/suites/abi/**`、`tests/initial/suites/callbacks/**`
  - TDD/实现要点：先确认 4.5 红测；设计 `weft_engine_call` 精确 stack-arg 传递/栈切换 API，stub 只准备参数；保留/加强 guard 与 `guest_stack_size`；删除 `__builtin`/固定复制；所有回退路径安全失败而非无 guard 执行 goroutine/guest；运行 ASan/压力/大参数回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'method_stub|bridge_vaargs_policy' && tests/initial/suites/abi/run.sh && tests/initial/suites/callbacks/run.sh`

- [x] **4.7 测试契约（红）：x87 返回值、thunk 删除、LD80BITS 精度与 NaN** — 验收：新增测试验证当前失败/风险：`D` 返回值依赖宿主堆生成 x86 thunk（可检查所有返回路径不执行堆机器码）；失败/注销 callback 的 `D` 返回未清 `st(0)`；`HAVE_LD80BITS` 路径 PC=24/53 精度控制错误；NaN quiet/signaling/payload 不对称；非 LA 平台 x87 10 字节 memcpy 错误；保存红证/当前行为证据。
  - 依赖：`4.6`、`1.6`
  - 文件所有权：`tests/unit/abi/test_layout.c`、`tests/unit/api/test_method_stub.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/runtime/test_thread.c`（x87 精度 fixture，如适用）、`tests/initial/suites/abi/**`
  - TDD/实现要点：写 `D` 返回 guest/宿主双向、失败回调读 `st(0)`、x87 CW=53/24-bit 对照、NaN payload 测试；用查询/断点/行为测试确认当前 thunk 路径与失败泄漏；保存红证。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'method_stub|bridge_callback|abi_layout'`（预期新增用例失败）

- [x] **4.8 实现 x87 返回值直出、删除 thunk、失败清零与精度/NaN 修复** — 验收：`weft_engine_call` 返回后从 `emu->x87`/`fpu_st_get_raw` 导出 `x87_ret`，`loader_sig_engine_call` 正确传递；删除 `build_x87_thunk`/返回地址改写/r14/r15 约定；失败/注销回调清理通用/SSE/x87 返回状态并保持栈；`HAVE_LD80BITS` 按 `C87_PC` 24/53-bit 舍入；NaN quiet/signaling 约定在 x87↔binary128 对称并测试；非 LA 平台按 `HAVE_LD80BITS` 转换替代裸 memcpy；4.7 用例全绿且无宿主可执行堆依赖。
  - 依赖：`4.7`、`4.6`（box64 串行链前驱）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/emu/x87emu_private.c`（PC/NaN 相关）、`src/api/signature_api.c`、`src/api/loader_api.c`、`src/abi/layout.c`、`tests/unit/abi/test_layout.c`、`tests/unit/api/test_method_stub.c`、`tests/unit/bridge/test_callback.c`、`tests/initial/suites/abi/**`
  - TDD/实现要点：先确认 4.7 红；删除 thunk 并扩展 engine call x87 返回；统一失败零返回 helper；修正 PC/NaN/可移植转换；运行 ABI/回调/精度回归与 ASan。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'abi_layout|method_stub|bridge_callback' && tests/initial/suites/abi/run.sh`

- [x] **4.9 测试契约（红）：重入保存/恢复、CIF 缓存与宿主 va_list 假设** — 验收：新增测试验证当前失败/性能缺陷：嵌套 guest→host→guest 内层修改 `FS`/TLS/段/延迟信号后外层被污染；`weft_engine_call` 未保存字段可被观测；每次固定回调重复构建 CIF/类型树（可用计数/分配 hook 断言）；宿主 `va_list` 构造越界读取/无平台断言；保存红证/基线数据。
  - 依赖：`4.4`、`4.8`、`1.6`
  - 文件所有权：`tests/unit/runtime/test_context.c`、`tests/unit/bridge/test_callback.c`、`tests/unit/bridge/test_vaargs_policy.c`、`tests/unit/stub/test_ffi_stub.c`、`tests/stress/abi/**`
  - TDD/实现要点：写嵌套回调修改 TLS/段/信号状态的 guest fixture；用 stub/libffi 计数或分配 hook 验证 CIF 每次重建；构造错误 runtime 签名多读一个 va_arg 的越界测试；保存红/基线与期望。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_context|bridge_callback|bridge_vaargs_policy|stub_ffi_stub'`（预期新增用例失败/基线超标）

- [x] **4.10 实现 `weft_engine_call` 重入状态完整保存/恢复与 context 校验** — 验收：嵌套调用保存/恢复段寄存器/基址、`tlsdata`、`critical_section`、延迟信号队列/计数等全部状态，并校验 `emu->context`/generation；内层修改 FS/TLS/段/信号状态不污染外层；4.9 中重入用例转绿，ASan/调试断言无回归。
  - 依赖：`4.9`、`4.8`（box64 串行链前驱）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/emu/x64emu_private.h`（如结构字段访问）、`tests/unit/runtime/test_context.c`、`tests/stress/abi/**`
  - TDD/实现要点：先确认 4.9 重入红测；扩展 `weft_saved_emu_t` 与保存/恢复序列，检查所有早期返回路径；对延迟信号/critical section 明确保存策略或拒绝；运行嵌套回调/TLS/信号回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_context|bridge_callback'`

- [x] **4.11 实现 CIF/签名缓存复用与宿主 `va_list` 边界保护** — 验收：固定签名/注册 entry 的 libffi CIF/类型树在 entry/context 生命周期内线程安全缓存，解析/闭包创建在锁外完成、锁内发布并 generation 复核；宿主 `va_list` 构造增加平台布局断言/对齐/哨兵/越界失败，错误 runtime 签名不越界读；高频回调分配/延迟稳定，4.9 相关用例转绿；同步 `docs/api.md` 签名/`A`/`V`/`long double` 限制说明。
  - 依赖：`4.9`、`4.4`
  - 文件所有权：`src/api/signature_api.c`、`src/stub/ffi_stub.c`、`src/stub/weft_stub.h`、`src/bridge/callback.c`、`src/bridge/vaargs.c`、`src/api/callback_api.c`、`tests/unit/bridge/**`、`tests/unit/stub/**`、`tests/unit/api/test_method_stub.c`、`docs/api.md`
  - TDD/实现要点：先确认 4.9 缓存/va_list 红测；设计有界/按 entry 生命周期的 CIF 缓存和线程安全发布；将解析/closure 创建移出全局锁；为宿主 va_list 构造加验证/哨兵/按需安全失败；补跨入口一致性与性能回归证据。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'bridge_|stub_|method_stub'`

## 5. Loader 策略、搜索隔离、IFUNC 与解析

- [x] **5.1 测试契约（红）：搜索路径隔离、wrapped/emulated 唯一策略与死代码合同** — 验收：新增真实/集成测试验证当前失败：显式 `library_paths` 仍从主机默认 x86 目录加载；`LD_LIBRARY_PATH`/`BOX64_*` 影响加载；全局 `prefer_emulated`/带 `/` 路径绕过 wrapped；`libstdc++`/`libgcc_s` 实际类别与策略不一致；`policy.c`/`dl_lifecycle.c` 未接入/死代码契约未被检测；保存红证。
  - 依赖：`1.6`、`2.2`、`2.4`（`1.6` 提供 `tests/stress/**` 骨架并串行该共享目录）
  - 文件所有权：`tests/unit/loader/test_policy.c`、`tests/initial/suites/loader/**`、`tests/stress/loader/**`
  - TDD/实现要点：构造受控目录 + 恶意 `LD_LIBRARY_PATH`/`BOX64_*` + 伪造依赖库；覆盖显式路径 libc wrapped、基础 C++ 运行时类别、默认配置；用静态/测试检查 policy/dl_lifecycle 未被生产引用；保存红。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R loader_policy`（预期新增失败/当前行为证明）及 `tests/initial/suites/loader/run.sh --compile`

- [x] **5.2 实现严格 `library_paths` 搜索隔离** — 验收：显式 `library_paths` 时引擎只使用显式路径+ELF RPATH/RUNPATH/$ORIGIN，不追加任何主机默认 x86 目录、不读宿主环境；未显式配置时按文档化默认集合解析；5.1 中路径/环境污染用例转绿且不破坏默认配置加载。
  - 依赖：`5.1`、`4.10`、`4.11`（4.10 为 box64 串行链前驱，4.11 串行共享 docs/api 与 API 实现）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/librarian/librarian.c`（如需路径解析 hook）、`src/api/loader_api.c`、`src/loader/policy.c`（仅路径解析必要部分）、`tests/unit/loader/test_policy.c`、`tests/initial/suites/loader/**`
  - TDD/实现要点：先确认 5.1 红；调整 `setup_library_paths` 只做显式/默认分支，移除无条件追加主机目录；确保 RPATH/$ORIGIN 搜索与配置不泄漏；运行真实 E2E 与环境回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R loader_policy && tests/initial/suites/loader/run.sh`

- [x] **5.3 实现 wrapped/emulated 单一真实策略、删除死代码并接入 `NewLibrary` 决策** — 验收：移除全局 `prefer_emulated=1` 与带 `/` 绕过 wrapped 的启发式；基础运行时/`libstdc++`/`libgcc_s` 实际类别与文档一致；删除死代码 `dl_lifecycle.c` 与 `policy.c` 中无公开入口/未参与真实加载的 forced/optional 分支；仅保留被真实 `weft_dlopen`/引擎加载调用的单一策略决策函数并通过 box64 `NewLibrary` hook/显式参数生效；文档删除未实现的强制策略承诺；5.1 策略用例转绿。
  - 依赖：`5.2`（同时为 box64 串行链前驱）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/include/box64context.h`、`third_party/box64/src/box64context.c`、`third_party/box64/src/librarian/library.c`、`third_party/box64/src/librarian/librarian.c`、`src/loader/policy.c`、`src/loader/weft_loader.h`、`src/loader/dl_lifecycle.c`（删除）、`src/loader/dl_lifecycle.h`（删除）、`src/api/loader_api.c`、`include/weft_engine.h`、`src/runtime/context.c`、`tests/unit/loader/test_policy.c`、`tests/unit/loader/test_dlclose.c`、`tests/initial/suites/loader/**`、`docs/architecture.md`
  - TDD/实现要点：先确认 5.1 红；实现单一策略入口并传入 box64，决定基础库/应用库/显式路径类别；删除未使用生命周期模块与死策略分支（同步测试 refactor，不保留“单测专用”断言）；运行策略/E2E/加载器回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'loader_policy|loader_dlclose' && tests/initial/suites/loader/run.sh`

- [x] **5.4 测试契约（红）：IFUNC、resolver 硬错误、ELF 元数据与 dlclose 引用** — 验收：新增测试验证当前失败/缺陷：相对 soname/系统目录依赖 IFUNC eager 未修补/残留 resolver；同名 IFUNC 冲突；>64/32 上限静默截断；跨页 GOT 写入失败/保护树不一致；resolver 重入锁死；resolver 硬错误被吞回退；UNKNOWN+hostdata 误套 alternate；sstrip 无节头 ELF 分析失败；版本 token 误匹配 `libfoo.so.1.bad`；依赖引用/NODELETE/dynarec 卸载缺失断言；保存红证。
  - 依赖：`5.3`、`1.3`
  - 文件所有权：`tests/unit/loader/test_policy.c`、`tests/unit/loader/test_dlclose.c`、`tests/initial/suites/loader/**`、`tests/initial/suites/registry/**`（符号 resolver fixture）、`tests/initial/suites/deps_check/**`
  - TDD/实现要点：构建专用 guest fixture（IFUNC 同名/相对路径/跨页、sstrip 库、版本冲突名、hostdata/unknown 冲突、依赖引用链）；用 fork/超时隔离，记录红输出。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'loader_policy|loader_dlclose' && tests/initial/suites/loader/run.sh --compile`（预期新增失败）

- [x] **5.5 实现 IFUNC eager fixup、搜索/键/上限/跨页/保护树与 resolver 重入修复** — 验收：IFUNC 收集使用与真实加载一致的搜索路径/已加载 link_map；按 `(base,name)`/`(base,resolver)` 建键；容量动态/超限明确错误；GOT 写入覆盖跨页并同步 box64 `memprot` 保护树；执行 guest resolver 时不持 loader 锁造成重入死锁；5.4 中 IFUNC 相关用例转绿。
  - 依赖：`5.4`、`5.3`（box64 串行链前驱）
  - 文件所有权：`src/api/loader_api.c`、`src/loader/dl_elf.c`、`src/loader/weft_loader.h`、`src/loader/policy.c`（仅共享搜索路径 helper）、`src/runtime/weft_runtime.h`、`src/runtime/context.c`、`include/weft_engine.h`（仅可选回调字段/无新增导出）、`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/custommem.c`、`third_party/box64/src/include/custommem.h`、`third_party/box64/src/wrapped/wrappedlibc.c`（受控 mprotect/保护树同步 hook，归 box64 串行链）、`tests/initial/suites/loader/**`、`tests/unit/loader/test_dlclose.c`（可新增 `tests/unit/loader/test_ifunc*.c`）
  - TDD/实现要点：先确认 5.4 IFUNC 红；重写收集/修补上下文，使用实际路径解析和 link_map 遍历；增加动态数组/错误返回；修正跨页写入与保护树同步；锁外调用 guest resolver 并复核 generation；运行 IFUNC/E2E/保护状态回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'loader_policy|loader_dlclose' && tests/initial/suites/loader/run.sh`

- [x] **5.6 实现 resolver 硬错误/kind 传播、ELF 元数据/版本与 dlclose 引用/清理修复** — 验收：resolver 硬错误立即终止重定位并保留 `weft_dlerror`；hostdata 不解析为函数，UNKNOWN+hostdata 不套 alternate；sstrip 无节头库的分析可用/安全降级；版本 token 严格 `.so.<digits>`；依赖循环/超限安全错误；`dlclose` 正确保留/卸载重复引用与依赖、NODELETE/NOLOAD/ctor/dtor/atexit/atfork/dynarec block 清理，旧 stub 仅按归属失效；5.4 相关用例全绿。
  - 依赖：`5.5`（同时为 box64 串行链前驱）
  - 文件所有权：`third_party/box64/src/librarian/librarian.c`、`third_party/box64/src/librarian/symbols.c`、`third_party/box64/src/librarian/library.c`、`third_party/box64/src/elfs/elfloader.c`（如元数据 hook 需要）、`third_party/box64/src/wrapped/wrappedlibc.c`、`third_party/box64/src/wrapped/wrappedlibpthread.c`、`third_party/box64/src/wrapped/wrappedlibdl.c`、`third_party/box64/src/include/box64context.h`、`third_party/box64/libweft/weft_engine.c`（仅 resolver kind/hard error hook，如需要）、`src/loader/dl_elf.c`、`src/loader/policy.c`、`src/api/loader_api.c`、`src/loader/dl_api.c`、`tests/unit/loader/**`、`tests/initial/suites/loader/**`、`tests/initial/suites/registry/**`、`tests/initial/suites/deps_check/**`
  - TDD/实现要点：先确认 5.4 红；区分 resolver not-found/hard error；严格 kind/alternate 规则；实现 dynamic section/PHDR 解析 fallback 与严格版本比较；检查 box64 dlclose 引用计数和清理顺序；运行 loader/registry/deps_check 全量与 dynarec 回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'loader_|dl_api|dlclose' && tests/initial/suites/loader/run.sh && tests/initial/suites/deps_check/run.sh`

- [x] **5.7 收敛 box64 嵌入式补丁边界与 patch series 记录** — 验收：本 change 涉及的 box64 修改按主题（信号/内存/exit/x87/loader/callback hook）整理为可审计 patch series/说明并写入 `docs/architecture.md`；优先将差异放入 `libweft/` 或明确 hook，不新增未记录的散落双语义分支或平行策略模块；`git diff --stat`/grep 审查报告与构建回归通过。
  - 依赖：`5.6`
  - 文件所有权：`docs/architecture.md`、`docs/review-findings.md`（ARC-07 状态）（只读审查 `third_party/box64` 已提交补丁，不写入子模块）
  - 实现要点：审查本 change 与既有 weft 分支补丁，记录每类 hook/宏/接口边界与升级注意；删除新增的重复策略代码；为后续上游化列出建议但不在本任务大规模重写 box64。
  - 验证命令：`git -C third_party/box64 diff --stat f9d704df5..HEAD`、`grep -R "weft_" -n third_party/box64/src | wc -l` 对照文档记录；完整构建/loader 回归通过

- [x] **5.8 文档：loader 搜索路径、策略与符号解析限制** — 验收：`docs/architecture.md`/`docs/api.md` 同步说明显式 `library_paths` 隔离、默认搜索集、实际 wrapped/emulated 类别、不提供未实现 forced 配置、IFUNC/ELF 版本/resolver 错误语义与 dlclose 限制；与测试/实际行为一致。
  - 依赖：`5.7`
  - 文件所有权：`docs/architecture.md`、`docs/api.md`
  - 实现要点：更新 loader 章节/API 限制/已知兼容性说明；清除 `prefer_emulated`/未接入 policy 旧承诺；review-findings 对应状态统一由 7.4 回写。
  - 验证命令：按文档执行 loader 示例/命令，`openspec validate weft-runtime-hardening --strict`

## 6. 信号、内存与 exit/线程约束

- [x] **6.1 测试契约（红）：宿主同步信号、SA_SIGINFO、host_dispatch 与 guest 异步 handler 恢复** — 验收：新增/扩展测试验证当前失败：宿主预装 `SA_SIGINFO` SIGSEGV handler 后 guest 未处理崩溃时 handler 收到 NULL ucontext/被绕过；`host_dispatch_signal=1` 下 `EmitSignal` 走 `SIG_DFL + raise` 绕过宿主 handler；guest 修改 SIGUSR1 handler 后卸载未恢复宿主原 handler；未涉及的 SIGTERM 被改 `SIG_DFL`；保存红证。
  - 依赖：`1.3`、`2.10`、`1.6`（串行共享 `tests/stress/**` 骨架）
  - 文件所有权：`tests/unit/signal/test_forward.c`、`tests/initial/suites/signals/**`、`tests/stress/signal/**`
  - TDD/实现要点：写宿主 handler 记录 ucontext/信号参数、host_dispatch 转发、guest sigaction 修改/卸载恢复、fork 隔离 crash 等用例；用信号屏障稳定触发，先确认当前红。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R signal_forward && tests/initial/suites/signals/run.sh --compile`（预期新增失败）

- [x] **6.2 实现同步异常信号保存/链式转发/恢复、host_dispatch 正确回退与 guest 异步 handler 恢复** — 验收：保存宿主同步异常及被 guest 首次覆盖的异步信号原 handler；无法处理时向宿主原 handler 传合法 `siginfo_t`/`ucontext_t`（SA_SIGINFO 不传 NULL），host_dispatch 不绕过宿主 handler；卸载仅恢复当前仍由 Weft 安装/修改的 handler 并覆盖所有被修改信号；未涉及信号保持原 disposition；6.1 用例全绿。
  - 依赖：`6.1`、`5.6`（box64 串行链前驱）
  - 文件所有权：`third_party/box64/src/libtools/signals.c`、`third_party/box64/src/os/emit_signals_linux.c`、`third_party/box64/src/box64context.c`、`third_party/box64/libweft/weft_engine.c`、`src/signal/forward.c`、`tests/unit/signal/test_forward.c`、`tests/initial/suites/signals/**`
  - TDD/实现要点：先确认 6.1 红；扩展保存表/首次覆盖保存/恢复逻辑，修正 EmitSignal/chain_host 的宿主 handler 调用和 ucontext，host_dispatch 模式读取当前宿主 handler；运行 signal/exit/fork 回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'signal_forward|runtime_fork' && tests/initial/suites/signals/run.sh`

- [x] **6.3 测试契约（红）：信号转发快路径异步安全、预解析与卸载竞态** — 验收：新增测试验证当前风险：首次 `weft_handle_signal` 在 handler 路径取锁/dlopen（可检测/超时）；信号打断错误设置线程持 `g_registry_lock` 时自死锁；卸载与信号并发释放引擎；解析失败每次重试加载；保存红证/死锁复现证据。
  - 依赖：`6.2`、`1.6`
  - 文件所有权：`tests/unit/signal/test_forward.c`、`tests/stress/signal/**`、`tests/initial/suites/signals/**`
  - TDD/实现要点：用 fork 子进程 + 定时信号/锁持有线程构造自死锁/竞态；在超时保护下记录红；检查 `weft_load` 后预解析函数非空；验证错误路径不获普通全局锁。
  - 验证命令：`cmake --build build -j && timeout 60s ctest --test-dir build --output-on-failure -R signal_forward`（预期新增失败/超时）

- [x] **6.4 实现信号快路径无锁/预解析、TLS 错误存储与生命周期保护** — 验收：`weft_load` 预解析并缓存引擎转发函数/失败状态；`weft_handle_signal` 有效快路径不堆分配、不取普通互斥锁、不 dlopen；错误/诊断路径使用不与普通 API 自锁的 TLS 存储；信号转发活动引用保护卸载并发；6.3 用例转绿；更新 `docs/api.md` async-signal-safe 边界。
  - 依赖：`6.3`、`5.8`（串行共享 docs/api 与 Dl API 文件）
  - 文件所有权：`src/signal/forward.c`、`src/signal/forward.h`、`src/runtime/error.c`、`src/loader/dl_api.c`、`tests/unit/signal/test_forward.c`、`tests/stress/signal/**`、`docs/api.md`
  - TDD/实现要点：先确认 6.3 红；将引擎解析移到 `weft_load`，失败缓存；把错误写入改 TLS 固定槽；引入原子/生命周期 pin 与卸载关闭检查；不将 `dlopen`/通用锁带入 signal handler；同步文档边界与限制。
  - 验证命令：`cmake --build build -j && timeout 120s ctest --test-dir build --output-on-failure -R 'signal_forward|runtime_context' && tests/initial/suites/signals/run.sh`

- [x] **6.5 测试契约（红）：madvise/mmap 固定映射/brk 越界与 pthread 超大栈** — 验收：新增测试验证当前失败：guest 对宿主栈/libc/堆 `madvise(MADV_DONTNEED/FREE/REMOVE)`/`posix_madvise` 成功破坏宿主数据；`MAP_FIXED` 覆盖宿主映射；brk 当前末端之外 1GiB 范围仍可读写；`pthread_create` 超大 stacksize 被截断后创建错误/崩溃；保存红证。
  - 依赖：`6.2`、`1.3`
  - 文件所有权：`tests/unit/runtime/test_memory.c`、`tests/initial/suites/memory/**`、`tests/unit/runtime/test_thread.c`、`tests/initial/suites/threads/**`
  - TDD/实现要点：guest fixture 记录宿主预映射内存内容/权限，调用 madvise/posix_madvise/MAP_FIXED/越界 brk 后断言宿主内容不变或调用明确失败；pthread stacksize 边界测试；fork 隔离保存红证。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_memory|runtime_thread' && tests/initial/suites/memory/run.sh --compile`（预期新增失败）

- [x] **6.6 实现 madvise/posix_madvise 边界校验与 brk 按页保护** — 验收：`my_madvise`/`my_posix_madvise` 走 guest 允许区/保护校验，对宿主/MEM_* 区域返回 `EPERM`/`EINVAL`，非 4K DONTNEED 不直接清空任意区；brk arena 按当前 brk 页边界维护 `PROT_NONE`/RW，增长/收缩正确调整保护，越界访问受控故障；6.5 内存用例转绿。
  - 依赖：`6.5`、`6.2`（box64 串行链前驱）
  - 文件所有权：`third_party/box64/src/wrapped/wrappedlibc.c`、`third_party/box64/src/custommem.c`、`src/runtime/memory.c`、`src/runtime/memory.h`、`tests/unit/runtime/test_memory.c`、`tests/initial/suites/memory/**`
  - TDD/实现要点：先确认 6.5 红；复用/扩展现有 guestmem 检查 helper；为 brk 实现页保护状态转换（注意 4K/非 4K 宿主页、MAP_FIXED、munmap 交互）；运行内存 suite/ASan/多线程回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R runtime_memory && tests/initial/suites/memory/run.sh`

- [x] **6.7 实现 pthread 超大 guest 栈属性校验与退出清理顺序修复** — 验收：`my_pthread_create` 在转换成 `int` 前校验栈上限，超限返回明确错误且不截断；guest 线程栈保持 guard；`weft_engine_cleanup` 顺序改为先当前线程 TLS cleanup、再关闭 DSO，并处理多线程退出安全；6.5 线程相关用例转绿。
  - 依赖：`6.6`（同时为 box64 串行链前驱）
  - 文件所有权：`third_party/box64/src/libtools/threads.c`、`third_party/box64/libweft/weft_engine.c`、`src/runtime/thread.c`、`tests/unit/runtime/test_thread.c`、`tests/initial/suites/threads/**`
  - TDD/实现要点：先确认 6.5 超大栈红测；增加上限校验/错误返回；调整 cleanup 顺序与 TLS 析构 DSO 生命周期；运行 threads/memory/exit 回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_thread|runtime_memory' && tests/initial/suites/threads/run.sh`

- [x] **6.8 测试契约（红）：多线程 exit/atexit、cleanup 竞争与退出策略语义** — 验收：新增测试验证当前失败：多线程同时 exit/注册 atexit 导致重复执行/下标越界/UAF；per-ELF cleanup 列表并发修改；`CallAllCleanup` 多线程重入；`_exit`/`_Exit` 与 `PARK`/`RETURN_ERROR` 文档/实现不一致；TLS 析构在 DSO 卸载后执行；保存红证。
  - 依赖：`6.7`、`1.6`
  - 文件所有权：`tests/initial/suites/exit/**`、`tests/unit/runtime/test_thread.c`、`tests/stress/exit/**`、`docs/exit.md`（测试需求记录）
  - TDD/实现要点：多线程 barrier 同时 exit/atexit 注册；TLS 析构函数引用 DSO 代码的 guest fixture；策略退出用例（PARK/RETURN_ERROR 明确限制）；ASan/超时隔离保存红证。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'exit|runtime_thread'`（按实际测试名）与 `tests/initial/suites/exit/run.sh --compile`（预期新增失败）

- [x] **6.9 实现 cleanup 并发同步、全局 gate、退出策略统一与文档** — 验收：per-ELF cleanup 列表使用一致锁/原子状态（逐项弹出后回调外执行）；全局 `CallAllCleanup` 使用进程级原子 gate/单线程执行；多线程 exit/atexit 不重复/不 UAF；`_exit`/`_Exit` 与 `PARK`/`RETURN_ERROR` 语义在实现/`docs/exit.md` 一致；6.8 用例全绿。
  - 依赖：`6.8`、`6.7`（box64 串行链前驱）
  - 文件所有权：`third_party/box64/src/tools/cleanup.c`、`third_party/box64/src/wrapped/wrappedlibc.c`、`third_party/box64/libweft/weft_engine.c`、`tests/initial/suites/exit/**`、`tests/stress/exit/**`、`docs/exit.md`
  - TDD/实现要点：先确认 6.8 红；给 per-ELF 列表加锁/原子状态并避免持锁执行 guest cleanup；全局 gate 与重入策略；明确并测试 `_exit`/PARK/RETURN_ERROR，更新文档；运行 exit/threads/fork/ASan 回归。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'runtime_thread|signal_forward' && tests/initial/suites/exit/run.sh && tests/initial/suites/fork/run.sh`

- [x] **6.10 文档：信号/内存/exit 安全边界与已知限制** — 验收：`docs/architecture.md`/`docs/api.md` 明确共享地址空间非安全沙箱、mmap/madvise 检查 TOCTOU 限制、需要进程隔离的场景、信号 async-safe 边界、host_dispatch/guest handler 语义与 `_exit`/调试退出策略；与实际测试一致。
  - 依赖：`6.4`、`6.6`、`6.7`、`6.9`
  - 文件所有权：`docs/architecture.md`、`docs/api.md`、`docs/exit.md`
  - 实现要点：同步更新所有文档/示例/限制，删除旧的“防恶意 guest/全覆盖”表述；记录平台限制与验证命令；review-findings 对应状态统一由 7.4 回写。
  - 验证命令：按文档执行信号/内存/exit 示例与测试，`openspec validate weft-runtime-hardening --strict`

## 7. 端到端覆盖、消毒器、真实库与发现闭环

- [x] **7.1 复核并补齐关键端到端覆盖矩阵** — 验收：真实引擎/真实路径覆盖至少包括：`register_hostfunc_with_callback_arg` 实际调用与返回值；显式 `library_paths` 下环境污染隔离；默认 wrapped/emulated 策略（含基础运行时）真实生效；`dlclose`/`weft_unload` 后真实旧 stub 安全失败；依赖引用/NODELETE/NOLOAD 组合；dynarec=1 卸载/JIT；`host_dispatch_signal=1` 宿主链；大栈参数/seccomp；多线程 callback 注册/分发/注销压力；多线程 exit/atexit；逐项运行并纳入 `tests/initial`/CTest，更新 `docs/testing.md` 覆盖矩阵。
  - 依赖：`2.11`、`3.6`、`4.11`、`5.8`、`6.10`
  - 文件所有权：`tests/initial/**`、`tests/unit/**`（仅补缺口）、`docs/testing.md`
  - TDD/实现要点：为缺失项先写失败/负向测试或确认现有测试确实覆盖真实路径（非 mock-only）；不得把纯单测通过当作 E2E 证据；对真实库/环境缺失情况明确 SKIP 并单列。
  - 验证命令：`tests/initial/run_all.sh --all` 与完整 `ctest --test-dir build --output-on-failure`；逐项核对新测试名称/结果并在 `docs/testing.md` 记录

- [x] **7.2 运行 ASan+UBSan 与 TSan 压力验证并修复问题** — 验收：在消毒器构建下运行并发 hostfunc 注册/注销/分发、线程池卸载重载、fork/atexit、信号/栈压力、旧 stub、大栈参数用例；无 heap-use-after-free/buffer-overflow/UB/数据竞争报告（平台不支持项有明确记录/替代验证）；结果摘要/命令写入 `docs/testing.md` 或 `docs/perf.md`。
  - 依赖：`7.1`、`1.6`
  - 文件所有权：`tests/stress/**`、`tests/initial/**`（仅修复测试）、`docs/testing.md`、`docs/perf.md`
  - TDD/实现要点：先用消毒器复现/确认先前红证，再运行完整压力矩阵；发现的真实问题回到对应实现任务修复（本任务只汇总/补测，不越权改其它模块，跨模块问题记录并报告）；保存通过结果与 SKIP 说明。
  - 验证命令：按 `docs/testing.md` 的 ASan/UBSan 与 TSan 入口执行，记录返回码/无错误报告摘要

- [x] **7.3 真实 `libbrowserengine-x86_64.so` smoke/soak 回归** — 验收：环境具备 `/opt/baidunetdisk/libbrowserengine-x86_64.so` 时运行 `tests/real/run_browser_engine.sh --smoke` 与 `--soak --duration 30`（`dynarec=0/1`，Xvfb/临时 HOME），无 SIGSEGV/超时/回归；环境缺失时记录明确 SKIP 原因，不将 SKIP 计为通过；更新 `docs/real-browserengine.md`。
  - 依赖：`7.2`
  - 文件所有权：`tests/real/**`（仅必要适配/修复）、`docs/real-browserengine.md`
  - TDD/实现要点：先跑旧版本基线/记录环境，再跑修改后的 smoke/soak；对崩溃/回归用 guest PC→ELF 诊断定位并返回对应实现任务修复；保存命令/结果/SKIP 证据。
  - 验证命令：`tests/real/run_browser_engine.sh --smoke` 与（环境具备时）`tests/real/run_browser_engine.sh --soak --duration 30`

- [x] **7.4 更新 `docs/review-findings.md` 状态与全部文档一致性检查** — 验收：74 个编号条目逐一写入最终状态（修复/删除/明确不支持/延后+理由）与关联代码/测试/验证证据，确认不存在仍为 `待讨论` 的发布条目；同步更新 `docs/architecture.md`、`docs/api.md`、`docs/testing.md`、`docs/exit.md`、`docs/packaging.md` 的单例、ABI、信号/内存、构建/验收描述，删除未实现/已删除能力承诺。
  - 依赖：`7.1`、`7.2`、`7.3`
  - 文件所有权：`docs/review-findings.md`、`docs/architecture.md`、`docs/api.md`、`docs/testing.md`、`docs/exit.md`、`docs/packaging.md`
  - 实现要点：对照 `design.md` Finding Traceability 逐项回写；记录每项采用的具体测试/suite/命令；标记明确不支持项及理由（如 host→guest A/V、memory sandbox 边界）；不得把延后项写成已修复。
  - 验证命令：脚本检查 74 个标题均无 `待讨论` 状态；运行 `openspec validate weft-runtime-hardening --strict`；按文档抽查关键命令/示例

- [x] **7.5 最终集成验证** — 验收：从干净 build 目录按 `docs/testing.md` 执行完整构建、`ctest --output-on-failure`、`tests/initial/run_all.sh --all`、打包验证脚本与 `openspec validate weft-runtime-hardening --strict`；必要 SKIP 单列有原因、无 FAIL/超时/孤儿进程；最终输出写入 `docs/acceptance.md`（或现有报告）并保留红→绿证据索引。
  - 依赖：`7.4`
  - 文件所有权：`docs/acceptance.md`（或既有验收报告）、`tests/initial/run_all.sh`（仅集成验证所需修复）
  - TDD/实现要点：先核对各任务红→绿证据存在；执行干净构建与全量验证，发现回归返回对应任务修复后重跑；不跳过关键失败，不把 SKIP 计为通过。
  - 验证命令：`rm -rf build-clean && cmake -S . -B build-clean -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build-clean -j && ctest --test-dir build-clean --output-on-failure && tests/initial/run_all.sh --all && packaging/verify_package.sh && openspec validate weft-runtime-hardening --strict`

## Workflow follow-up

- 所有任务完成且验收通过后，按项目评审要求归档 `weft-runtime-hardening`。
- 将实现阶段发现的 API/行为决策回写 specs/design，并保留全部红→绿证据、ASan/TSan/真实库回归记录与逐项发现闭环。
