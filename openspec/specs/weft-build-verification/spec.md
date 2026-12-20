# weft-build-verification Specification

## Purpose

定义 Weft 从干净源码构建真实产物、测试/验收不产生虚假绿色、压力/消毒器验证以及打包符号与依赖检查的可审计契约，使实现质量与文档/规格一致。

## Requirements

### Requirement: 根构建生成并依赖引擎库

仓库根目录的标准 CMake 配置/构建 MUST 同时生成 `build/libweft.so`、`build/libweft-engine.so`（或明确配置的等价输出目录）并建立 Weft/测试/打包对引擎的显式依赖；不得要求用户另行手工配置 `build/box64/` 才能得到引擎库。文档中的构建命令 MUST 可从干净构建目录复现全部产物和测试依赖。

#### Scenario: 干净目录标准构建
- **WHEN** 在全新检出的仓库执行文档规定的 `cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build -j`
- **THEN** 构建成功并同时产生 `libweft.so` 与 `libweft-engine.so`，随后端到端测试能加载引擎运行

#### Scenario: 构建引擎失败必须显式失败
- **WHEN** box64 子模块缺失、配置失败或引擎 target 编译失败
- **THEN** 根构建返回非零失败并给出明确诊断，不静默只产出 `libweft.so`

### Requirement: 测试缺依赖可审计且不可静默通过

CTest 与端到端 runner SHALL 设置合理超时并明确区分 PASS/SKIP/FAIL；缺少 `libweft-engine.so`、`zig`、真实浏览器引擎等依赖时 MUST 输出可审计 SKIP 或失败，不得计入通过数、不得以 `return g_fail==0` 伪装全绿；验收摘要 MUST 单列关键 SKIP，真实引擎/Electron 覆盖缺失不得被报告为完整通过。

#### Scenario: CTest 缺 zig/引擎
- **WHEN** 在未安装 `zig` 或未构建引擎的机器上执行 `ctest`
- **THEN** 对应测试显示明确 SKIP/失败原因（或按项目策略失败），PASS 计数不包含被跳过的真实集成检查

#### Scenario: 测试死锁超时
- **WHEN** 某个 CTest/端到端 case 中 guest 或回调死锁
- **THEN** 在配置超时内被终止并报告 FAIL/TIMEOUT，不拖死整个 CI 到默认千秒级

### Requirement: 断言强度与失败路径真实性

测试 MUST 对规格承诺做强断言：未解析 lazy 符号的调用必须明确失败并给出诊断，不得以“返回值未变”直接 PASS；VFORK/CLONE 子进程被任意信号杀死 MUST 视为失败而非 SKIP（仅明确环境不支持返回值可 SKIP）；崩溃诊断 MUST 同时检查 guest PC、ELF 路径与符号/偏移；exit 基线红证 MUST 精确匹配预期崩溃/退出行为；raw `weft_dlsym` 地址 MUST 被验证不是可直接调用的宿主函数指针；负向自检 MUST 覆盖真实 suite 的 `--tamper`，而不只是 dummy suite；`run_all.sh --dynarec` 拦截器 MUST 不绕过显式设置 `cfg.dynarec` 的公共 API 用例，`--dynarec 1` 下相关公共路径 MUST 实际使用 dynarec。

#### Scenario: lazy 未解析符号静默成功被判失败
- **WHEN** 运行 `registry_runner` 的 `case_lazy_unresolved_safe`，而引擎对缺失符号调用返回成功且未调用宿主函数
- **THEN** 该 case 输出明确 FAIL 并以非零退出码结束，不再继续返回 pass

#### Scenario: vfork 子进程真实崩溃
- **WHEN** `fork.guest_vfork_child_call` 或 `guest_clone_child_call` 子进程因 SIGSEGV 等信号终止
- **THEN** suite 报告 FAIL，不因为 `allow_signal_skip` 被当作 SKIP/通过

#### Scenario: 真实 suite 篡改自检
- **WHEN** 运行 `run_all.sh --self-check` 或真实 suite 的 `--tamper`
- **THEN** 被篡改的 ABI/回调/loader/deps 期望产生非零失败，验证 harness 能报 FAIL

### Requirement: 超时、隔离与清理一致性

每个测试/suite MUST 具备自包含的 per-case 超时与进程组/子进程清理；直接运行单 suite（不经 `run_all.sh`）也不得因 guest 死循环无限挂起；超时后 MUST 终止整个进程组并清理临时目录，不留下孤儿进程；临时文件/目录 MUST 遵循 `TMPDIR` 或受控测试临时根，失败/崩溃路径也 MUST 清理或可诊断回收。

#### Scenario: 直接运行 suite 遇到 guest 死循环
- **WHEN** 直接执行单个 suite 的 `run.sh` 且某 guest case 不返回
- **THEN** 在 suite 自身超时内终止该 case 及其子进程，输出 FAIL/TIMEOUT 并返回非零

#### Scenario: 超时后无孤儿进程
- **WHEN** `run_all.sh --all` 的某个被超时终止 suite 曾 fork guest/辅助进程
- **THEN** 超时终止整个进程组，不留下继续引用临时目录的孤儿进程

#### Scenario: 临时目录不依赖预置路径
- **WHEN** 在干净环境设置 `TMPDIR=/some/empty/tmp` 运行单元测试与 suite
- **THEN** 测试不在 `/tmp/opencode` 等硬编码路径失败，临时文件在结束/失败后被清理

### Requirement: 关键端到端覆盖矩阵

测试套件 SHALL 为规格关键承诺提供真实引擎/真实路径覆盖，至少包括：`register_hostfunc_with_callback_arg` 实际调用与返回值；显式 `library_paths` 下 `LD_LIBRARY_PATH` 污染隔离；强制 wrapped/emulated 策略生效；bridge 透明性（经 bridge 调用与直接调用宿主函数一致）；`dlclose` 失败时有效调用桩保持可用（无法在真实引擎自然触发的故障路径可用 mock engine/故障夹具覆盖该 API 逻辑）；依赖引用与 `RTLD_NODELETE`/NOLOAD 组合；dynarec=1 下卸载/JIT 清理；多线程 callback 不同条目的合法注册/分发/注销压力；`host_dispatch_signal=1` 宿主 handler 链；大栈参数/seccomp 类栈切换；多线程 exit/atexit。除明确允许的故障注入路径外，纯 mock 或策略纯函数测试不得单独作为这些承诺的唯一证据。

#### Scenario: callback_arg 端到端
- **WHEN** guest 调用通过 `weft_register_hostfunc_with_callback_arg` 注册的变参宿主函数
- **THEN** 真实引擎调用签名回调、编组变参并返回预期结果，initial suite 中有可执行断言

#### Scenario: bridge 透明性真实路径
- **WHEN** 在真实引擎中比较 guest 经 bridge 调用宿主函数与宿主直接按同签名调用
- **THEN** 标量、结构体、浮点、`long double`、`inout` 与错误返回结果一致，不出现 bridge 特有效果

#### Scenario: 卸载后真实旧 stub
- **WHEN** 目标库/上下文真实 final close/unload 成功后，旧 `weft_method_stub` 指针不再被使用，并重新获取新桩验证 reload
- **THEN** 测试验证资源释放与新桩可调用，不断言旧指针安全失败/不崩溃；旧指针误用仅作为调用方 UB 文档说明

#### Scenario: 关闭失败保留有效调用桩
- **WHEN** 通过 mock engine 或故障夹具使最终 `dlclose` 返回失败且目标 handle/库仍有效，宿主继续调用此前获取的调用桩
- **THEN** 真实 loader API 路径下调用成功且结果正确，handle 解析可见性与既有调用桩不因失败尝试而永久失效

#### Scenario: 环境变量污染隔离
- **WHEN** 宿主在真实 `weft_dlopen` 场景设置恶意 `LD_LIBRARY_PATH`/`BOX64_*` 并使用受控 `library_paths`
- **THEN** 加载决策和依赖路径不受这些环境影响，E2E 断言可观察到正确库被加载

### Requirement: 消毒器与并发压力验证

项目 MUST 提供并执行至少 ASan+UBSan 与 TSan（或平台等价工具）可运行的验证目标/脚本，覆盖 callback 注册/分发/注销的合法并发、线程池跨卸载重载、fork/atexit、信号/栈压力、多线程 exit、调用桩/回调资源回收与 bridge 透明性；验证结果 MUST 在实现修复验收中作为通过条件之一，不能仅依赖普通断言。依赖未插桩引擎的 TSan 用例应以 mock engine 或拆分纯 Weft 路径尽量覆盖，不能以 SKIP 冒充 PASS。

#### Scenario: TSan 并发注册与调用
- **WHEN** 在 TSan 构建下运行合法并发 hostfunc 注册/注销不同条目、guest 调用与 callback 分发压力用例
- **THEN** 不报告数据竞争/锁序问题，进程正常退出

#### Scenario: ASan/UBSan 生命周期压力
- **WHEN** 在 ASan+UBSan 构建下运行卸载/重载线程池、合法顺序关闭、fork/atexit 与栈边界用例
- **THEN** 无 heap-use-after-free、buffer-overflow、未定义行为报告

#### Scenario: 纯 Weft TSan 覆盖
- **WHEN** 真实引擎路径因未插桩无法运行 TSan
- **THEN** 使用 mock engine 或纯 Weft 压力夹具覆盖对应生命周期并被计入实际 PASS/SKIP 摘要

### Requirement: 打包符号与依赖精确验收

打包验证脚本 MUST 精确校验 `libweft.so` 的 16 个公开 `weft_*` 导出；`libweft-engine.so` 为内部实现库，MUST 校验其导出属于显式允许列表（允许内部接口随私有协议演进，但必须同步更新列表与文档），并显式拒绝未授权全局/本地内部符号（含 `my_*`/`my32_*` 及非预期 LOCAL 条目）；MUST 检查 `DT_NEEDED`/`ldd` 不含 `libbox64`、`libbox64-shared`、`libnbl`、`libpython3`；version script/导出机制 MUST 与文档核验命令一致，不允许新增任意 `weft_*` 自动泄漏。

#### Scenario: 缺失引擎导出被拦截
- **WHEN** `libweft-engine.so` 缺少显式允许列表要求的内部导出符号
- **THEN** `packaging/verify_package.sh` 失败并指出缺失符号

#### Scenario: 内部符号泄漏被拦截
- **WHEN** 产物动态符号表出现 `my_exit` 等 `my_*` 内部符号或额外未授权 `weft_*`/`weft_engine_*`
- **THEN** 验收脚本返回非零失败，不仅打印 local 列表

#### Scenario: 禁止依赖检查
- **WHEN** 产物 `DT_NEEDED` 或 `ldd` 出现 `libpython3.so`、`libbox64.so`、`libnbl.so` 之一
- **THEN** 打包验收失败

### Requirement: 审查发现闭环与文档一致性

`docs/review-findings.md` 中全部编号条目 MUST 在实现完成时获得明确处置状态（修复/删除/明确不支持/延后及理由）与对应验证证据，并反映新的 bridge 透明与 Linux 生命周期契约；`docs/architecture.md`、`docs/api.md`、`docs/testing.md`、`docs/exit.md`、`docs/packaging.md` MUST 同步描述当前上下文生命周期、ABI/调用桩限制、信号/内存边界、构建流程和验收标准，不得保留已删除的永久安全失败承诺或未实现能力描述；公开契约与内部设计/历史记录 MUST 分层，避免内部魔数与状态机细节污染公开文档。

#### Scenario: 发现项逐条可追溯
- **WHEN** 审查者查看 `docs/review-findings.md` 中任一编号条目
- **THEN** 能看到最终处置、关联代码/测试或明确延后理由，不存在仍标为“待讨论”的已发布条目，也不存在过时的永久 safe-fail 结论

#### Scenario: 文档与实际行为一致
- **WHEN** 按文档执行构建、调用、错误处理和验收命令
- **THEN** 实际行为、产物符号、通过/跳过语义与文档描述一致，不出现“文档承诺但生产路径未接入”的模块

### Requirement: 透明性与生命周期测试契约

测试 MUST 按桥接透明与 Linux 生命周期验证合法行为：bridge 经 guest 调用的参数/返回值/错误与直接宿主调用一致；`weft_unregister_hostfunc` 后新符号解析失败；最终 `dlclose`/`weft_unload` 在调用方静默条件下释放资源并可重新加载；关闭失败且库仍有效时既有调用桩保持有效。测试 MUST NOT 把卸载/注销后调用旧指针的 UB 行为断言为安全返回、零值或必须不崩溃；此类误用只作为文档边界说明。

#### Scenario: 不再断言旧指针安全失败
- **WHEN** 审查或运行针对最终卸载/注销后旧 stub、旧 callback 的测试
- **THEN** 不存在要求其返回安全错误/零值或保证不崩溃的断言；旧指针误用仅按 UB 记录

#### Scenario: bridge 透明性端到端
- **WHEN** 运行真实引擎测试经 bridge 调用不同标量/结构体/浮点/`long double` 签名宿主函数
- **THEN** 结果、错误传播与回调重入行为与直接宿主调用一致

#### Scenario: 合法并发与关闭失败
- **WHEN** 多线程合法调用/注册不同条目，或最终 `dlclose` 失败后继续使用原 handle
- **THEN** 无数据竞争/UAF，失败后该有效库的既有调用桩仍可正常调用
