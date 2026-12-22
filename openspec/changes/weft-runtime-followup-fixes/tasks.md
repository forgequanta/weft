# Tasks

## 执行规则与 subagent 自包含上下文

### 1. 必读文件（任何任务开始前先读）

所有路径相对仓库根 `/home/wgq/workspace/weft`：

- 动机与范围：`openspec/changes/weft-runtime-followup-fixes/proposal.md`
- 技术决策与接口契约：`openspec/changes/weft-runtime-followup-fixes/design.md`
- 能力行为规格：`openspec/changes/weft-runtime-followup-fixes/specs/weft-runtime/spec.md`、`weft-guest-exec/spec.md`、`weft-host-bridge-safety/spec.md`、`weft-signal-memory-safety/spec.md`、`weft-loader-policy/spec.md`、`weft-build-verification/spec.md`
- 本任务完整任务块（依赖/文件所有权/测试契约/TDD 要点/验收命令）
- 相关既有文档：`docs/architecture.md`、`docs/api.md`、`docs/exit.md`、`docs/testing.md`、`docs/packaging.md`、`docs/review-findings.md`

### 2. 环境与固定事实

- 机器：LoongArch64（LA64）、Linux；标准工具 gcc/CMake/zig 以 `docs/testing.md` 为准；真实库参考 `/opt/baidunetdisk/libbrowserengine-x86_64.so`。
- box64：git submodule `third_party/box64`，Weft 补丁沿 `weft` 分支线性维护；`third_party/box64/**` 为单写者串行链，只有声明拥有 box64 修改权的任务可写入，修改后必须在子模块提交并报告 commit。
- 公开产物：`build/libweft.so`（16 个公开 `weft_*` 导出）、`build/libweft-engine.so`（当前 14 个 `weft_engine_*` 允许接口）、`build/weft-exec`（guest helper launcher）。
- 明确不做：恢复 unload BUSY/活动 pin 协议；为不可信 guest 新增进程隔离/沙箱模式；未列出的更大范围 ABI fuzz/加载策略覆盖/性能重构。

### 3. 构建与测试约定

- 标准命令：`cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo`；`cmake --build build -j`；`ctest --test-dir build --output-on-failure -R <正则>`；`tests/initial/run_all.sh`（单 suite `tests/initial/suites/<name>/run.sh`，支持 `--compile`/`--self-check`/`--tamper`）；`tests/sanitizer/run_sanitizers.sh`；`packaging/verify_package.sh`；`openspec validate --all --strict`。
- 端到端 guest `.so` 用 `tests/initial/build_guest.sh` 编译；每个 case 使用独立进程/fork 与超时隔离；缺环境只能显式 SKIP/FAIL 并给原因，不得计为真实 PASS。
- 新增/修改 C 代码需通过 `-Wall -Wextra`；符号/依赖/RPATH 检查使用 `nm -D --defined-only`、`readelf -d`、`ldd`。
- 文档中的命令与行为必须同步实际实现；测试不得通过修改真实宿主环境变量/复制旧产物绕过配置验证。

### 4. 任务执行、TDD 与回报

- **TDD 强制流程**：涉及行为修复的实现任务先运行对应“测试契约（红）”用例确认因目标缺陷失败（允许新测试源文件先提交导致编译失败作为红证），再写最小实现转绿，最后重构并运行相关回归；纯文档/包配置任务可无红测但必须给出可观察验收命令。
- **测试保证**：每个任务“测试用例保证”中列出的 cases 必须落实为可重复运行的自动化测试（新增或扩展已有 suite/unit/stress），失败/超时不得伪装为 PASS；关键场景必须使用强断言，不得仅检查退出码 0 或 SKIP。
- **文件所有权**：只修改本任务列出的路径；并行任务不得同时写同一文件；共享头文件/CMake/公共实现由对应任务拥有，跨文件改动需登记依赖或串行执行。
- **box64 串行链**：`1.1 → 1.2 → 1.3 → 2.1 → 2.2 → 2.3 → 3.1 → 3.2 → 4.1 → 4.3 → 4.4 → 4.5 → 4.6 → 4.7`；其余任务不触碰 `third_party/box64/**`，可与该链并行。
- **无上下文 subagent 交付要求**：完成后报告任务 ID、修改文件、运行命令与完整结果（PASS/FAIL/红→绿证据）、新增接口/假设、未解决阻塞；若任务要求更新文档/测试必须实际写入文件。

## 1. Guest pthread_once 与 errno 边界

- [x] **1.1 用 glibc 兼容状态机 + 每线程回调帧指针链重写 guest `pthread_once`/`call_once`** — 验收：64/32 位共用实现，嵌套回调不覆盖外层上下文，支持 errno 保存恢复、非对齐/非法控制块明确处理；新增 `tests/initial/suites/pthread_once/` 的并发慢回调、`pthread_exit`/取消、嵌套 once、状态编码、errno 哨兵、非法控制块用例全部通过，回调恰好执行一次且副作用对等待者可见。
  - 依赖：无
  - 文件所有权：`third_party/box64/src/libtools/threads.c`、`third_party/box64/src/libtools/threads32.c`、`tests/initial/suites/pthread_once/**`、相关构建注册（如 `tests/initial/run_all.sh` 自动发现则无需改）
  - 测试用例保证（红→绿）：`tests/initial/suites/pthread_once/` 新增 `concurrent_slow_once`（N 线程竞争，回调延迟写标志，断言调用次数=1 且全部线程看到副作用）、`pthread_exit_unblocks`、`pthread_cancel_unblocks`、`nested_once`、`state_done_is_2`、`errno_preserved`、`invalid_once_rejected`；每 case 独立超时，当前实现应在异常退出/嵌套覆盖等 case 上红。
  - TDD/实现要点：用 glibc 兼容 `0/1/2` 状态 + futex 等待/重试状态机替换原实现；`my_pthread_once` 保存 errno，TLS 局部帧 `{emu, cb, once_addr}` 以指针链保存/恢复上一层；回调使用 `Push64/R_RBP/DynaCall`；`pthread_cleanup_push` 处理 pthread_exit/取消，`my_longjmp`/fork atfork 处理异常与子进程恢复；32 位同样按 4 字节控制块适配；`call_once` 保持委托。
  - 验证命令：`cmake --build build -j && tests/initial/suites/pthread_once/run.sh`

- [x] **1.2 增加活动 once 表、fork child 恢复与 guest longjmp 中止** — 验收：fork 时另一线程在回调中阻塞，子进程后续调用同一 once 在超时内恢复/重新执行；回调中 guest `longjmp` 跳过后控制块不再永久 in-progress；cleanup 正常移除活动项与帧链。
  - 依赖：`1.1`
  - 文件所有权：`third_party/box64/src/libtools/threads.c`、`threads32.c`、`third_party/box64/src/wrapped/wrappedlibc.c`（`my_longjmp`）、`third_party/box64/libweft/weft_engine.c`（atfork 接线）、`tests/initial/suites/pthread_once/**`
  - 测试用例保证（红→绿）：扩展 `pthread_once` suite：`fork_inprogress_child_recovers`（回调阻塞时 fork，子进程调用同一 once，5s 超时内完成且回调在子进程重新执行）、`guest_longjmp_recovers`（回调 `longjmp` 后其它线程/后续调用不挂死且控制块可重试）、`callback_cleanup_removes_active`；超时用外部 runner 强杀并判 FAIL。
  - TDD/实现要点：活动表用互斥锁保护慢路径登记/移除，记录 `once_addr` 与 owner tid；fork child 遍历表把消失线程拥有的 once 原子恢复 0 并重置表锁；`my_longjmp` 在改 guest 寄存器前调用 helper 把当前线程活动 once 恢复 0（Linux futex wake 条件编译）并清理回调帧链。
  - 验证命令：`cmake --build build -j && tests/initial/suites/pthread_once/run.sh`

- [x] **1.3 在 host↔guest 调用边界建立每线程 errno 帧栈** — 验收：宿主哨兵 errno 跨 `weft_engine_call`/stub 调用 guest 后保持；guest 哨兵 errno 跨 callback bridge 调用失败宿主函数后保持；嵌套 host→guest→host 与 `pthread_once` 竞争均不泄漏 errno。
  - 依赖：`1.1`
  - 文件所有权：`src/stub/ffi_stub.c` 或 `src/api/signature_api.c`、`src/api/loader_api.c`、`src/api/callback_api.c`、`src/bridge/callback.c`、`src/bridge/hostfunc.c`、`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/libtools/threads.c`（内部保存恢复）、`tests/initial/suites/errno/**`
  - 测试用例保证（红→绿）：新增 `tests/initial/suites/errno/`：`host_errno_roundtrip`（宿主设哨兵，guest 调失败 libc 写 errno，返回后宿主仍为哨兵）、`guest_errno_across_hostfunc`（guest 设哨兵经 bridge 调会失败并改 errno 的宿主函数，返回后 guest 仍见哨兵）、`nested_host_guest_host_errno`、`pthread_once_contention_preserves_errno`；当前实现应在 host/guest 交叉 case 上红。
  - TDD/实现要点：每线程边界帧栈保存 host/guest errno 快照；host→guest 入口保存宿主 errno，返回/错误路径恢复；guest→host callback 前保存 guest errno 并恢复宿主调用帧 errno，回调后恢复 guest errno；内部 futex/同步 helper 自行保存恢复 errno。
  - 验证命令：`cmake --build build -j && tests/initial/suites/errno/run.sh && tests/initial/suites/pthread_once/run.sh`

- [x] **1.4 更新 guest `pthread_once`/errno 文档与审查发现记录** — 验收：`docs/architecture.md`、`docs/api.md` 描述新 `pthread_once` 状态编码/异常恢复与 host↔guest errno 边界，不再出现旧裸 futex/共享 errno 行为描述；`docs/review-findings.md` 相关条目记录处置、代码与测试证据。
  - 依赖：`1.1`、`1.2`、`1.3`
  - 文件所有权：`docs/architecture.md`、`docs/api.md`、`docs/review-findings.md`
  - 测试用例保证：文档校验命令 `grep -n 'pthread_once\|errno' docs/architecture.md docs/api.md docs/review-findings.md` 能定位新约定且无旧实现承诺；`openspec validate --all --strict` 返回 0。
  - 实现要点：只同步公开/内部契约与实现事实，不复制内部代码细节；审查发现条目引用 `tests/initial/suites/pthread_once/` 与 `tests/initial/suites/errno/`。
  - 验证命令：`openspec validate --all --strict && git diff --check`

## 2. LA64 信号帧与 dynarec 溢出

- [x] **2.1 抽取 LA64 共享 guest spill/load 宏并正确合并 LBT 标志，增加布局编译期断言** — 验收：`la64_next`/`la64_next_invalid`/`la64_epilog` 复用共享宏；写 `emu->eflags` 前在 LBT 开启时合并 CF/PF/AF/ZF/SF/OF；C 侧对 `regs`/`eflags`/`ip` 偏移加 `static_assert` 或共享常量校验；LBT 信号帧 EFLAGS 正确且篡改偏移负向构建失败。
  - 依赖：无
  - 文件所有权：`third_party/box64/src/dynarec/la64/la64_next.S`、`la64_epilog.S`、`la64_mapping.h`（或新增共享 `.S` include）、`src/emu/x64emu_private.h`/相关 C 断言文件、`tests/initial/suites/signals/**`、`tests/spikes/check_la64_offsets.sh`
  - 测试用例保证（红→绿）：新增 signals suite case `la64_lbt_flags_signal`（在支持 LBT 环境/模拟条件下 guest 改 EFLAGS 后进入未链接块并触发信号，断言 guest 信号帧六标志正确；不支持 LBT 时显式诊断而非假通过）；新增 `tests/spikes/check_la64_offsets.sh` 临时篡改偏移常量应使构建失败（负向自检），正常构建通过。
  - TDD/实现要点：共享宏包含 LBT 合并 scratch 寄存器逻辑（参考 `la64_epilog.S:35-46`），不破坏 guest 寄存器映射；偏移常量集中定义并由 C 断言校验；先确认现有实现 LBT case 红。
  - 验证命令：`cmake --build build -j && tests/initial/suites/signals/run.sh && tests/spikes/check_la64_offsets.sh`

- [x] **2.2 使 spill 指令窗口信号一致性恢复并同步 LinkNext 返回 RIP** — 验收：`la64_next`/`la64_next_invalid` 先保存 RSP/RIP/Flags 再保存其余 GPR，并提供 spill 起止标签；`signals.c` 构帧在 PC 位于 spill 指令窗口时从宿主 `ucontext` 按 LA64 映射恢复完整 guest 状态；`LinkNext` 改写返回槽后 `emu->ip` 同步，后续窗口信号帧 RIP 一致。
  - 依赖：`2.1`
  - 文件所有权：`third_party/box64/src/dynarec/la64/la64_next.S`、`third_party/box64/src/libtools/signals.c`、`src/libtools/sigtools.c`（如需）、`tests/initial/suites/signals/**`
  - 测试用例保证（红→绿）：扩展 signals suite：`la64_spill_window_consistent`（测试 hook/受控信号精确落在溢出指令序列中间，guest handler 观察全部 GPR/RSP/RIP/EFLAGS 一致，handler 返回后原 guest 恢复正确）、`la64_linknext_rip_updated`（LinkNext 改写目标后信号帧与恢复 RIP 为新值）；两 case 带超时与前后执行标记断言。
  - TDD/实现要点：先确认当前溢出窗口 case 红；窗口识别用导出标签/PC 区间或等效无锁机制，保证 `$a0` 覆盖前的宿主寄存器恢复完整；`bl LinkNext` 返回后从 `$sp+80` 读回 RIP 写回 `emu->ip`（或让 LinkNext 同步）。
  - 验证命令：`cmake --build build -j && tests/initial/suites/signals/run.sh`

- [x] **2.3 将 `call_c`/`call_n` 等 dynarec 宿主 C 调用入口纳入完整 spill/窗口恢复** — 验收：信号落在 dynarec 主动调用宿主 C/helper 的无 dynablock 窗口时，信号帧包含完整 guest GPR/EFLAGS/RSP/RIP，而非仅部分保存寄存器。
  - 依赖：`2.2`
  - 文件所有权：`third_party/box64/src/dynarec/la64/dynarec_la64_helper.c`、`dynarec_la64_private.h`（如需）、`la64_next.S` 共享宏、`src/libtools/signals.c`、`tests/initial/suites/signals/**`
  - 测试用例保证（红→绿）：新增 `la64_hostcall_window_signal`（在 `call_c`/`call_n` 宿主 C 调用窗口注入信号，断言全部 GPR/EFLAGS/RSP/RIP 完整且恢复后继续正确执行）与 `la64_call_c_call_n_parity`；当前部分保存实现在该 case 上红。
  - TDD/实现要点：统一复用 2.1 宏保存策略，或通过 `call_window`/`ARCH_HOST_CALL` 让信号 handler 识别并恢复；保证性能敏感路径正确性优先并记录额外开销。
  - 验证命令：`cmake --build build -j && tests/initial/suites/signals/run.sh`

- [x] **2.4 重测修复后真实库 dynarec 性能并更新信号边界/性能文档** — 验收：`tests/perf/bench_calls.sh`（自动包含真实库 `bench_real`）记录修复前后真实库/调用延迟对比并更新 `docs/perf.md`；`docs/architecture.md`/`docs/api.md` 信号边界说明与实现一致，不再保留旧 LBT/spill 限制承诺。
  - 依赖：`2.1`、`2.2`、`2.3`
  - 文件所有权：`docs/perf.md`、`docs/architecture.md`、`docs/api.md`
  - 测试用例保证：运行 `tests/perf/bench_calls.sh` 保存日志/表格验证修复后数据可复现；`grep` 确认新数据与 `la64` 信号说明已写入；`openspec validate --all --strict` 通过。
  - 实现要点：记录命令、日期、dynarec=0/1 与是否 LBT 环境；只更新基于本次修复后构建的数据，不沿用旧结论。
  - 验证命令：`tests/perf/bench_calls.sh && openspec validate --all --strict`

## 3. Callback bridge 与 alternate 映射

- [x] **3.1 将 callback record/bridge 生命周期改为稳定保留到 engine cleanup** — 验收：`invalidate_callback_bridge` 不再释放记录而仅置 inactive；同一 `host_entry+signature` 重新注册复用稳定桥并更新 token/活跃信息；不同签名注册返回冲突；engine cleanup 统一回收稳定记录且不留下跨代悬垂。
  - 依赖：`2.3`（box64 串行链，修改 `libweft/weft_engine.c`）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`src/api/callback_api.c`、`src/api/callback_api.h`（如需）、`src/registry/registry.c`（如需）、`tests/unit/bridge/test_callback_lifecycle.c`、`tests/initial/suites/callbacks/**`
  - 测试用例保证（红→绿）：扩展 `tests/unit/bridge/test_callback_lifecycle.c` 与 `callbacks` suite：`reregister_same_signature_hits_new_cb`（注册 A→注销 A→同签名注册 B→guest 经 raw host_entry 解析/调用命中 B，不访问已释放 A）、`reregister_diff_signature_conflict`、`inactive_old_bridge_no_uaf`（注销后不合法触发不复用已释放内存）、`engine_cleanup_retires_records`；当前实现应在重新注册 case 上红/ASan 报 UAF。
  - TDD/实现要点：保留稳定 record 到引擎清理，invalidate 标记 inactive 并从活动可见表摘除；重新注册按 `host_entry+signature` 查找稳定记录复用同一 bridge 并更新活跃信息；不同签名明确冲突；wrapper 对 inactive 安全拒绝分发但不解引用已释放指针；`free_callback_entries` 统一释放。
  - 验证命令：`cmake --build build -j && ctest --test-dir build --output-on-failure -R 'callback' && tests/initial/suites/callbacks/run.sh`

- [x] **3.2 将 alternate 全局映射改为写入串行化 + 原子不可变快照** — 验收：guest 并发执行高频 `getAlternate`/`hasAlternate`/`getAlternateJump`/`getAlternateData` 与宿主并发注册/注销 hostfunc 无数据竞争、rehash 破坏或 UAF；`cleanAlternate` 正确回收旧快照；重复注册/注销不造成无界记录泄漏。
  - 依赖：`3.1`
  - 文件所有权：`third_party/box64/src/tools/alternate.c`、`third_party/box64/src/include/alternate.h`（如需）、`third_party/box64/src/tools/bridge.c`（如需）、`tests/stress/bridge/**`、`tests/sanitizer/**`
  - 测试用例保证（红→绿）：新增 `tests/stress/bridge/stress_alternate_concurrent.c`（多线程 guest 高频查询 + 宿主注册/注销/重新注册 hostfunc，循环压力）与 `stress_alternate_reregister_loop`；纳入 `tests/sanitizer/run_sanitizers.sh` 的 ASan/UBSan 与项目支持的 TSan 用例，必须真实执行并断言无并发报告/UAF（不用 SKIP 冒充 PASS）；旧实现应红/杀进程。
  - TDD/实现要点：写路径使用互斥锁串行化并复制 khash/结构后原子发布新快照；读热路径读取原子快照指针；旧快照在 `cleanAlternate`/引擎清理静默时统一释放；若实现改用 rwlock 需记录性能测量但需满足并发测试。
  - 验证命令：`cmake --build build -j && tests/sanitizer/run_sanitizers.sh`

- [x] **3.3 更新 callback/alternate 生命周期与并发安全文档承诺** — 验收：`docs/architecture.md`、`docs/api.md` 与 `docs/review-findings.md` 描述稳定记录/重新注册、alternate 并发安全及旧桥调用仍属 UB 的边界，不再声称残留映射一定悬垂或合法序列必然 UAF。
  - 依赖：`3.1`、`3.2`
  - 文件所有权：`docs/architecture.md`、`docs/api.md`、`docs/review-findings.md`
  - 测试用例保证：`grep -n 'alternate\|重新注册\|reregister' docs/architecture.md docs/api.md docs/review-findings.md` 与实现/测试引用一致；`openspec validate --all --strict` 通过。
  - 实现要点：同步文档中的 `addAlternate` 限制说明（稳定记录/重新注册安全，但已注销旧 bridge 指针直接调用仍为调用方 UB），引用 `callback_lifecycle` 与 `stress_alternate_concurrent` 证据。
  - 验证命令：`openspec validate --all --strict && git diff --check`

## 4. Embedded guest exec 与 weft-exec

- [x] **4.1 重构 `weft_exec_helper_path()` 为绝对路径缓存与 fail-closed 解析** — 验收：使用内部 static 函数地址 `dladdr` + `realpath` + `access(X_OK)` 解析同目录 `weft-exec`，以 `pthread_once`/受锁缓存绝对路径；解析失败返回明确 Weft 错误（`ENOENT`），不再回退裸 `"weft-exec"` 或 PATH 搜索。
  - 依赖：`3.2`（box64 串行链，修改 `weft_engine.c`）
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`tests/initial/suites/guest_exec/**`
  - 测试用例保证（红→绿）：新增 `tests/initial/suites/guest_exec/`：`helper_missing_fails_enoent`（临时移走/隐藏 sibling `weft-exec`）、`helper_symlink_moved_fails_closed`（引擎库经 symlink/移动目录无 sibling）、`fake_path_weft_exec_ignored`（PATH 放伪造 `weft-exec` 不被执行）；断言返回 `-1`/对应 errno 且伪造程序未运行标记不存在。
  - TDD/实现要点：当前实现在 sibling 缺失时回退裸名称，红测应失败/命中伪造程序；使用 `dladdr((void*)&内部 static 函数)` 避免导出符号 interposition；失败写明确错误上下文。
  - 验证命令：`cmake --build build -j && tests/initial/suites/guest_exec/run.sh`

- [x] **4.2 修正 `weft-exec` 链接 RPATH 并纳入打包验收** — 验收：`build/weft-exec` 与打包后 `weft-exec` 的 `DT_NEEDED` 仅 `libc` 与 `libweft-engine.so`，RPATH/RUNPATH 仅 `$ORIGIN`（无构建目录、`DT_RPATH` 优先于 `LD_LIBRARY_PATH` 或等效 `$ORIGIN` 绝对加载）；`verify_package.sh` 校验 ELF 可执行/依赖/RPATH/字节一致/payload 清单；负向 selftest 能拦截篡改。
  - 依赖：`4.1`
  - 文件所有权：`CMakeLists.txt`、`packaging/build_package.sh`、`packaging/verify_package.sh`、`tests/packaging/verify_package_selftest.sh`、`packaging/Weft-NOTICE.txt`
  - 测试用例保证（红→绿）：扩展 `tests/packaging/verify_package_selftest.sh`：`weft_exec_build_rpath_rejected`（伪造含构建目录 RUNPATH 的产物被拒）、`weft_exec_missing_payload_rejected`（从 payload 去掉 weft-exec 被拒）、`weft_exec_bad_needed_rejected`（引入禁止/多余 NEEDED 被拒）；当前脚本未校验 `weft-exec` 应红。
  - TDD/实现要点：CMake 使用实际 engine target 输出而非硬编码 `${CMAKE_BINARY_DIR}/...`，设置 `SKIP_BUILD_RPATH`/仅 `$ORIGIN` 与 `-Wl,--disable-new-dtags,-rpath,'$ORIGIN'` 或改用绝对 `$ORIGIN` `dlopen`；`verify_package.sh` 检查 HELP/`--check-artifacts` 路径与完整 payload；同步 NOTICE 文件清单。
  - 验证命令：`readelf -d build/weft-exec && bash packaging/verify_package.sh && bash tests/packaging/verify_package_selftest.sh`

- [x] **4.3 实现 guest exec 私有结构化配置通道与最小环境 helper 启动** — 验收：父进程通过带版本/长度上限的私有 fd/管道传递引擎配置与 guest argv/envp/argv0；`weft-exec` 以最小环境启动，读取配置后关闭内部 fd 并构造与调用者精确一致的 guest `environ`；移除 `WEFT_EXEC_*`/`BOX64_ARG0` 环境依赖，guest 环境不含内部变量。
  - 依赖：`4.1`
  - 文件所有权：`tools/weft-exec.c`、`third_party/box64/src/wrapped/wrappedlibc.c`、`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/core.c`（如需 guest argv0/env 注入）、`include/weft_engine.h`（如需内部入口）、`tests/initial/suites/guest_exec/**`
  - 测试用例保证（红→绿）：guest_exec suite：`envp_exact_inheritance`（自定义 envp 如仅 `FOO=bar`，helper 内 `environ` 精确相等且无 `WEFT_EXEC_*`/`BOX64_ARG0`/宿主注入变量）、`host_env_poison_ignored`（宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD`/`BOX64_VERSION` 不影响 helper 启动与结果）、`bad_config_truncated_rejected`、`bad_config_version_rejected`、`bad_config_oversize_e2big`；当前实现应因环境泄漏/配置读取失败红。
  - TDD/实现要点：父侧 `pipe2(O_CLOEXEC)` 创建配置通道，子端 `F_DUPFD_CLOEXEC` 到高编号并清 `FD_CLOEXEC`，通过 helper 内部参数传 fd 号/协议版本，不进入 guest argv；协议含 magic/version/长度上限与逐项长度前缀字符串；helper 先解析自身内部参数，读取并校验配置、关闭 fd，再造 guest argv/envp/argv0；移除 `weft_child_env_build` 及 `GatherEnv` 前的内部变量泄漏。
  - 验证命令：`cmake --build build -j && tests/initial/suites/guest_exec/run.sh`

- [x] **4.4 修复 `weft_engine_exec_main` 生命周期、信号配置与退出语义** — 验收：一次性入口原子拒绝并发/重复初始化；校验不支持配置字段并失败关闭；失败时回滚 `box64env`/exit policy/`box64_guest_name`/`box64_weft_embedded_exec`/`my_context` 并释放半初始化资源；成功路径配置信号协作；`WEFT_EXIT_LINUX` 下不重复注册/执行 `atexit(endBox64)`；helper 退出码 125/126/127 与 stderr 诊断正确。
  - 依赖：`4.3`
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/core.c`、`tools/weft-exec.c`、`include/weft_engine.h`（如需）、`tests/initial/suites/guest_exec/**`
  - 测试用例保证（红→绿）：guest_exec suite：`exec_main_double_init_rejected`、`exec_main_invalid_cfg_rolls_back`、`guest_exit_42_cleanups_once`（guest atexit 恰好执行一次、退出码 42、无重复 endBox64 清理迹象）、`guest__exit_43_skips_cleanup`、`helper_load_fail_exit_126_diag`（stderr 含目标/依赖诊断）、`helper_missing_exit_127_diag`。
  - TDD/实现要点：原子 busy/状态机保护检查+初始化；保存所有被改全局并在失败路径恢复/释放；helper 启动前调用信号协作配置（与独立 helper 匹配，不污染宿主）；`emulate()` 为 embedded exec/独立 helper 提供不注册 `endBox64` atexit 的模式；`weft-exec` 映射退出码并输出来自 `weft_engine_dlerror`/诊断的 stderr 文本。
  - 验证命令：`cmake --build build -j && tests/initial/suites/guest_exec/run.sh`

- [x] **4.5 实现统一 exec 目标解析、预检与 Linux 兼容失败语义** — 验收：`execv/execve/execvp/execvpe/execl*/posix_spawn*` 共用目标解析；权限/类型/ELF 架构/坏 ELF、setuid/setgid 拒绝、shebang 递归（宿主/x86 解释器/环路/缺失）、原生 ELF 直接宿主 exec、`/proc/self/exe` 嵌入语义、前导短横线/argv0、缺失直接依赖、`E2BIG`、内部 fd `CLOEXEC`/guest fd 继承均有明确行为；可预检失败在 `exec*` 调用进程返回 `-1`/errno 而不替换进程。
  - 依赖：`4.4`
  - 文件所有权：`third_party/box64/src/wrapped/wrappedlibc.c`、`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/core.c`、`tools/weft-exec.c`、`tests/initial/suites/guest_exec/**`
  - 测试用例保证（红→绿）：guest_exec suite：`execve_preflight_errno_cases`（不存在 `ENOENT`、无权限 `EACCES`、坏 ELF/非目标架构 `ENOEXEC`、目录 `EACCES`（Linux execve 语义），且原进程继续运行标记写入）、`setuid_rejected_eperm`、`shebang_host_interpreter`、`shebang_x86_interpreter`、`shebang_loop_eloop`、`shebang_missing_interpreter_enoent`、`native_loongarch_exec`、`proc_self_exe_embedded_fails`、`proc_self_exe_in_helper`、`leading_dash_argv0_preserved`、`missing_direct_dep_enoent`、`argv_env_ebig`、`internal_fd_not_inherited`、`guest_fd_cloexec_semantics`；当前 `execve` 失败被 helper 退出码吞掉等 case 应红。
  - TDD/实现要点：抽出 `weft_exec_resolve_target`（权限/ELF/shebang 递归深度上限/`/proc/self/exe`/PATH 预检/直接依赖存在性）；脚本解释器为宿主环境则直接宿主 execve，为 x86_64 ELF 则替换为解释器+脚本参数走 guest 通道；不能处理的 x86/32 位按 `ENOEXEC`；setuid/setgid 显式 `EPERM`；内部日志/配置文件统一 `O_CLOEXEC`；guest argv0 通过配置传递不依赖 `BOX64_ARG0`。
  - 验证命令：`cmake --build build -j && tests/initial/suites/guest_exec/run.sh`

- [x] **4.6 统一 PATH 搜索并实现 `posix_spawn*` 同步错误握手与失败回收** — 验收：`execvp/execvpe/posix_spawnp` 按 guest `PATH`（envp/guest environ）逐项搜索，跳过 `EACCES` 并保留最后错误；嵌入式 x86 helper 的 `posix_spawn*` 在 helper 完成加载后通过状态通道握手，加载失败返回同步 errno 并 `waitpid` 回收失败子进程，无孤儿/僵尸。
  - 依赖：`4.5`
  - 文件所有权：`third_party/box64/src/wrapped/wrappedlibc.c`、`tools/weft-exec.c`、`tests/initial/suites/guest_exec/**`
  - 测试用例保证（红→绿）：guest_exec suite：`execvp_skips_eacces`（PATH 第一项存在但无权限、第二项可执行，命中第二项）、`execvpe_env_path_used`（忽略宿主 PATH 使用传入 envp PATH）、`execvp_all_eacces_last_error`（全部无权限最终返回 `EACCES`）、`posix_spawn_dep_missing_returns_errno_reaped`（返回非零 errno、子进程已回收、无存活 pid）、`posix_spawn_success_handshake`（成功返回 0 且子进程退出码正确）；当前实现应红。
  - TDD/实现要点：PATH 解析读取 guest envp/context PATH，逐项 stat/access 并记录最后错误；`posix_spawn` 在私有配置通道外增加状态管道（高编号继承 fd，保留原 attrp/文件动作），helper 加载成功后写状态，父侧阻塞握手，失败路径 waitpid 回收并返回 errno；如 guest 文件动作关闭内部 fd 返回 `EIO` 并诊断。
  - 验证命令：`cmake --build build -j && tests/initial/suites/guest_exec/run.sh`

- [x] **4.7 helper 复用显式 `library_paths`/默认策略并隔离宿主环境，自定义策略 fail-closed** — 验收：helper 不读取宿主 `PATH`/`LD_LIBRARY_PATH`/`LD_PRELOAD`/`BOX64_*`/`BOX64_VERSION` 或默认 `.:lib:...`/主机 x86 目录；显式 `library_paths` 为唯一非 ELF 搜索源，未配置时使用与父引擎相同的共享默认策略；父引擎配置自定义 `library_policy` hook 时 exec 返回 `ENOTSUP` 或携带等价策略，不静默回退。
  - 依赖：`4.6`
  - 文件所有权：`third_party/box64/libweft/weft_engine.c`、`third_party/box64/src/core.c`、`third_party/box64/src/wrapped/wrappedlibc.c`、`tests/initial/suites/guest_exec/**`
  - 测试用例保证（红→绿）：guest_exec suite：`helper_explicit_path_blocks_host_hijack`（当前目录与宿主 `LD_LIBRARY_PATH` 放置伪造同名依赖库，helper 只从显式路径及目标 ELF RPATH/RUNPATH 加载，断言命中受控库标记）、`helper_default_policy_ignores_env`（无显式路径时宿主污染变量不影响默认搜索/分类）、`helper_custom_policy_enotsup`（父引擎设置自定义策略 hook 后 exec 返回明确不支持而非默认策略继续）。
  - TDD/实现要点：`weft_engine_exec_main` 不再走普通 `LoadEnvVariables`/`addLibPaths`/`LoadLDPath` 的宿主路径，改调用 `setup_library_paths` 等价显式逻辑；helper 跳过 `core.c` 中直接 `getenv` 的 `BOX64_VERSION`/`LD_PRELOAD`/`PATH` 分支；父引擎记录是否自定义 policy，exec 路径检查并 fail-closed。
  - 验证命令：`cmake --build build -j && tests/initial/suites/guest_exec/run.sh`

- [x] **4.8 同步 guest exec 相关文档、打包说明与旧测试注释** — 验收：`packaging/Weft-NOTICE.txt`、`docs/packaging.md`、`docs/api.md`、`docs/architecture.md`、`docs/real-browserengine.md`、`docs/testing.md`、`docs/acceptance.md` 及相关测试注释统一为 14 个引擎导出、12 个 payload、`weft-exec` 部署/限制与 guest exec 语义，删除旧“13 导出/11 payload/不支持 x86 exe CLI/宿主 re-exec 返回 126”等过时描述。
  - 依赖：`4.1`、`4.2`、`4.3`、`4.4`、`4.5`、`4.6`、`4.7`
  - 文件所有权：`packaging/Weft-NOTICE.txt`、`docs/packaging.md`、`docs/api.md`、`docs/architecture.md`、`docs/real-browserengine.md`、`docs/testing.md`、`docs/acceptance.md`、`tests/real/runner_browser_engine.c`、`tests/perf/bench_real.c`、`docs/review-findings.md`
  - 测试用例保证：文档/注释校验脚本检查旧描述不存在：`grep -rnE '13 个.*weft_engine|allowed 11|不支持 x86.*CLI|返回 126' docs packaging tests/real tests/perf` 无过时命中（明确历史说明除外）；`openspec validate --all --strict`、`git diff --check` 通过；真实库 smoke/helper 测试注释与实际行为一致。
  - 实现要点：同步导出列表（含 `weft_engine_exec_main`）、payload 清单（含 `usr/local/lib/weft-exec`）、RPATH/依赖要求、`weft-exec` 位置与限制、guest exec 失败/隔离边界；更新 `docs/review-findings.md` 本次问题项处置与测试引用。
  - 验证命令：`bash packaging/verify_package.sh && openspec validate --all --strict && git diff --check`

## 5. 集成验证

- [x] **5.1 干净构建与全量单元/初始/消毒器/真实库与 helper 回归** — 验收：标准干净构建产出 `libweft.so`/`libweft-engine.so`/`weft-exec`；`ctest`、`tests/initial/run_all.sh --self-check`、`run_all.sh`、`tests/sanitizer/run_sanitizers.sh`、`tests/real/run_browser_engine.sh` 与新增 guest_exec 真实 helper 用例全部 PASS/显式可审计 SKIP，关键用例无 SKIP 且无失败/超时。
  - 依赖：全部实现任务 `1.1`–`4.8`
  - 文件所有权：不新增源码修改（若发现回归需回到对应任务修复并重跑）
  - 测试用例保证：上述全部命令返回 0；记录 PASS/FAIL/SKIP 计数与关键 suite 日志，验证 `pthread_once`/`errno`/`signals`/`callbacks`/`guest_exec` 新 cases 真实执行。
  - 验证命令：`rm -rf build && cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build -j && ctest --test-dir build --output-on-failure && tests/initial/run_all.sh --self-check && tests/initial/run_all.sh && tests/sanitizer/run_sanitizers.sh && tests/real/run_browser_engine.sh`
- [x] **5.2 打包、OpenSpec 与仓库卫生最终校验** — 验收：`packaging/verify_package.sh` 与 `tests/packaging/verify_package_selftest.sh` 全通过；`nm -D` 核对 `libweft.so` 16 公开导出、`libweft-engine.so` 14 引擎接口；payload 为 12 文件且含 `weft-exec`；`openspec validate --all --strict`、`git diff --check` 通过。
  - 依赖：`5.1`
  - 文件所有权：无新增源码修改（仅修复发现的文档/脚本问题）
  - 测试用例保证：执行 `nm -D --defined-only build/libweft.so` 计数 16、`nm -D --defined-only build/libweft-engine.so` 校验允许列表 14、`readelf -d build/weft-exec` 检查 `$ORIGIN` RPATH、`verify_package_selftest.sh` 负向用例全部失败即预期通过。
  - 验证命令：`bash packaging/verify_package.sh && bash tests/packaging/verify_package_selftest.sh && openspec validate --all --strict && git diff --check`

## Workflow follow-up

- 在评审通过后归档本 change，并运行归档后的 OpenSpec 校验与最终构建/打包确认。
