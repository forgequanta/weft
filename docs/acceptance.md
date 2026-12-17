# Weft 最终集成验收报告（任务 7.5）

日期：2026-12-17  
宿主机：LoongArch64（Loongson-3A6000，8 vCPU），Loongnix 25（Linux 6.6.52-loong64），
gcc 14.2.0，glibc 2.43，zig 0.17.1，openspec 2.4.1  
Weft 构建产物：已有 `build/libweft.so` + `build/libweft-engine.so`（`RelWithDebInfo`；
本任务未重建 box64/libbox64、未修改引擎/系统库/legacy 基线）。  
box64 submodule：`third_party/box64` HEAD `e135e59fe`
（`weft-loader: prefer emulated GTK stack and skip wrapped GTK globals`，基于基线
`f9d704df57af33b0c4409cb00e9ef4cb46a2e648`；`git -C third_party/box64 status` 干净）。  
legacy 基线：`build/box64/libbox64.so`，大小 107,107,904 bytes，mtime
`2026-12-17 01:38:52.157161880 +0800`，sha256
`a6721cc844887b1d589cfe7401d34b1ad57ac66805e1048db150f2e1cd925bc1`
（验收前后保持不变）。

本任务仅修改/新增：
- `tests/initial/run_all.sh`
- `docs/acceptance.md`

## 1. `run_all.sh` 增强与接口兼容

保留原有 `--self-check`、`--no-fork`、`--compile-only`、单 suite / 默认自动发现行为；
新增：

- `--dynarec 0|1|both`：在 mktemp 目录临时编译并仅在运行每个 suite 时通过
  `env LD_PRELOAD=...` 注入 `weft_load` interposer（退出清理，不污染仓库、不导出到
  宿主环境或其它工具进程）。interposer 仅在参数 `cfg == NULL` 或
  `cfg->dynarec == -1` 时复制配置并写入强制值，然后经 `dlsym(RTLD_NEXT,"weft_load")`
  调用真实 `libweft.so`；显式 config（包括 `negative` suite 测试的非法 dynarec=99）
  原样透传。由于 `libweft` 内部通过 `dladdr(&weft_load)` 定位同目录
  `libweft-engine.so`，脚本在临时 interposer 同目录创建指向
  `$WEFT_BUILD_DIR/libweft-engine.so` 的符号链接，保证引擎解析正常。
  `both` 依次运行 dynarec=0 与 dynarec=1 全套 suites，分别打印
  `Summary[dynarec=0/1]` 与总计 `Summary: ... suite-runs ...`。
- `--all`：最终验收模式：运行全部 suites（按 `--dynarec` 选择模式），随后顺序执行
  并汇总 extras：compat（随模式）、真实库 smoke（随模式）、可选 `--with-soak`
  30s soak、perf（`--skip-suites --no-real-engine`，输出到
  `$WEFT_BUILD_DIR/acceptance/perf*`）、`packaging/verify_package.sh`、
  legacy exit 红证 `tests/initial/suites/exit_legacy/repro.sh`（仅在已有
  `build/box64/libbox64.so` 时运行，不重建 box64；缺失时显式 `[SKIP]`）。环境缺失的
  extras（如无真实库/打包产物）按脚本既有语义输出 `[SKIP]`；任何失败/超时/空 marker
  均计为失败并返回非 0。
- `--suite-timeout N`、`--extra-timeout N`、`--with-soak`、`--soak-duration N`。
- 默认（无 `--dynarec`）仍为原来的 14 suites 一次运行、无 interposer，输出
  `Summary: X/Y suites passed, Z failed`，保持既有脚本/文档兼容。

## 2. 最终验收矩阵（实际执行命令与结果）

所有命令均在 `/home/wgq/workspace/weft` 执行，返回码均为 0，除非特别标注负向预期。

### 2.1 测试 harness 自检与 `ctest`

```text
$ tests/initial/run_all.sh --self-check
[PASS] self-check: positive dummy suite passed (pass=2)
[PASS] self-check: tampered dummy suite failed as expected (rc=1, fail=2)
[PASS] self-check: runner rejects exit0_fail
[PASS] self-check: runner rejects exit0_empty
[PASS] self-check: runner accepts all-SKIP suite
[PASS] self-check: runner times out hanging suite
[PASS] self-check: runner detects both pass and tampered failure
# rc=0

$ ctest --test-dir build --output-on-failure
100% tests passed, 0 tests failed out of 17
Total Test time (real) = 1.58 sec
# rc=0（含 unit_runtime_context、runtime_fork/memory/thread、signal_forward、stub_ffi 等）
```

### 2.2 默认配置（引擎默认 dynarec）14 suites

```text
$ tests/initial/run_all.sh
[INFO] run_all: mode default (14 suite(s))
...
Summary: 14/14 suites passed, 0 failed
# rc=0，耗时 9.305s
# 每个 suite 自身 PASS 标记合计 170 个，SKIP 3 个（isa 1 个 TLS local-exec、
# loader 2 个工具链相关跳过），FAIL 0 个
```

默认路径下各 runner 使用 `weft_load(NULL)` 或默认配置（dynarec=-1/引擎默认，启用
dynarec），证明默认配置工作正常。

### 2.3 dynarec=0 / dynarec=1 全量 suites 与最终验收 extras

```text
$ tests/initial/run_all.sh --all --dynarec both
[INFO] run_all: mode dynarec=0 (14 suite(s))
[INFO] run_all: forcing weft_config.dynarec=0 via temporary LD_PRELOAD interposer ...
[PASS] suite abi passed (pass=36, skip=0)
[PASS] suite basic passed (pass=7, skip=0)
[PASS] suite callbacks passed (pass=12, skip=0)
[PASS] suite deps_check passed (pass=7, skip=0)
[PASS] suite dummy passed (pass=2, skip=0)
[PASS] suite exit passed (pass=10, skip=0)
[PASS] suite fork passed (pass=12, skip=0)
[PASS] suite isa passed (pass=23, skip=1)
[PASS] suite loader passed (pass=9, skip=2)
[PASS] suite memory passed (pass=5, skip=0)
[PASS] suite negative passed (pass=6, skip=0)
[PASS] suite registry passed (pass=25, skip=0)
[PASS] suite signals passed (pass=8, skip=0)
[PASS] suite threads passed (pass=8, skip=0)
Summary[dynarec=0]: 14/14 suites passed, 0 failed
[INFO] run_all: mode dynarec=1 (14 suite(s))
...
Summary[dynarec=1]: 14/14 suites passed, 0 failed
Summary: 28/28 suite-runs passed across 2 dynarec modes, 0 failed
[PASS] run_all.extra.compat.dyn0
[PASS] run_all.extra.compat.dyn1
[PASS] run_all.extra.real.smoke
[INFO] run_all: real soak not requested (use --with-soak for --soak --duration 30)
[PASS] run_all.extra.perf
[PASS] run_all.extra.packaging.verify
[PASS] run_all.extra.legacy.exit_red
Extras summary: 6 passed, 0 skipped, 0 failed (total 6)
# rc=0，总耗时 68.664s
```

- 每种 dynarec 模式：14/14 suites、170 个 suite 内 `[PASS]`、3 个 `[SKIP]`（isa
  `tls_local_exec`，loader 的 local-exec TLS/工具链未支持项）、0 `[FAIL]`。
- 两种模式合计 28/28 suite-runs、340 个 suite 内 PASS、6 个 SKIP。
- 整份日志（含 extras 输出）`[PASS]` 428 行、`[SKIP]` 6 行、`[FAIL]` 0 行。
- 同一脚本的同一次运行中，dynarec=0 与 dynarec=1 均通过全部功能 suites；测试
  配置切换仅使用 `weft_config.dynarec`，不依赖宿主 `BOX64_DYNAREC` 环境变量。

### 2.4 100 次重复稳定性与资源观测

1. `tests/perf/bench_calls.sh` 默认完整运行（见 2.7）在 dynarec=0 与 dynarec=1 下
   各做 **100 次** `weft_load → dlopen → 解析 add/hello/dup_str/free_str → 调用断言
   → guest 分配/释放 → dlclose → unload` 循环（共 200 次跨模式）：
   - 两模式均 `cycles=100 ok=1`，全部结果正确，无崩溃/超时；
   - fd 数 `4 → 4`，直接子进程数 `0 → 0`，无泄漏；
   - 稳态调用（单库 1000 / 10000 次）RSS 增量均为 `0 KiB`；100 次 load/unload 循环
     RSS 增量 dyn0 `4912 KiB`、dyn1 `9184 KiB`（warmup 后；与 `docs/perf.md` 记录的
     闭包 quarantine/JIT 缓存保留开销一致，低于 64 MiB 阈值）。
   - `--all` 内嵌 perf 亦以相同参数通过（`build/acceptance/perf/`：两模式各 100 次
     循环 `fd 4→4`、`children 0→0`）。
2. 额外关键 suite 重复：`basic` / `negative` / `dummy` 各连续运行 10 轮（共 30 次
   suite 运行），耗时 11.864s，失败 0；shell 自身 fd 计数 `4→4`、直接子进程
   `0→0`。其余 13 个关键 suites 在 `tests/perf/bench_calls.sh` 中另重复 3 轮全部通过。
3. 真实库 smoke/soak 与 `--all` 结束后检查无遗留 `netdisk_service`/`be-server`/
   `baidunetdisk`/`bench_*` 进程，无 XDG runtime socket，未触碰已有其它 Xvfb。

### 2.5 负向自检（确认非“恒通过”）

| 命令 | 预期/实际 |
| --- | --- |
| `tests/initial/run_all.sh --self-check` | `[PASS]`，rc=0（见 2.1） |
| `tests/initial/suites/abi/run.sh --tamper` | rc=1，`[FAIL] abi.sum_i2: got 7, expected 8` |
| `tests/initial/suites/loader/run.sh --tamper` | rc=1，`[FAIL] loader.tamper: intentional negative self-check failure` |
| `tests/initial/suites/callbacks/run.sh --tamper` | rc=1，`[FAIL] callbacks.scalar: r: got 27, expected 26` |
| `tests/initial/suites/deps_check/run.sh --tamper` | rc=1，4 条 `[FAIL]`（bad_symbol/bad_dependency/negative_self_check） |
| `tests/compat/test_nbl_shim_swap.sh --tamper` | 篡改分支子进程失败后输出 `[PASS] compat.tamper_detected`，rc=0（脚本契约：检测到篡改即通过） |
| `tests/perf/bench_calls.sh --tamper --trials 1 --calls 100 --repeat 1 --out /tmp/...` | rc=1，19 条 `[FAIL]`（如 `warmup add(3,4) returned 7, expected 43`） |
| `tests/perf/bench_calls.sh --self-check` | rc=0，`[PASS] perf.self-check: tampered expectation failed as expected (rc=1)` |

### 2.6 2.5 legacy exit 红证（保留且可复现）

```text
$ sha256sum build/box64/libbox64.so   # 运行前
a6721cc844887b1d589cfe7401d34b1ad57ac66805e1048db150f2e1cd925bc1
$ tests/initial/suites/exit_legacy/repro.sh
[PASS] build_legacy: reusing /home/wgq/workspace/weft/build/box64/libbox64.so
[OBS] exit_legacy repro: threads=6 iters=2000000 timeout=5s attempts=8 BOX64_LOG=1
[OBS] attempt 1/8: rc=139 kind=crash (terminated by signal 11 (shell rc=139))
[OBS] evidence excerpt from .../attempt_1.log:
  13:[OBS] exit_legacy: 6 worker threads active, calling guest_exit(42)
  14:[BOX64] Sigfault/Segbus while quitting, exiting silently
[PASS] exit_legacy.reproduced: attempt=1 rc=139 kind=crash ...
# rc=0，耗时 0.227s
```

- `tests/baseline/build_legacy.sh` 仅复用已有 `build/box64/libbox64.so`（未配置/编译
  box64）；运行前后 mtime/size/sha256 完全一致（sha256 同上）。
- `docs/spikes/exit-legacy-repro.md` 保留，未修改/删除；legacy 红证在本次
  `run_all.sh --all --dynarec both` 中同样以 attempt=1 hidden-crash 复现通过。
- 红证产生的 `build/exit_legacy/attempt_1.log` / `repro_sample.log` 仅位于已忽略的
  `build/` 目录。

### 2.7 兼容层 / 真实库 / 性能 / 打包

```text
$ tests/compat/test_nbl_shim_swap.sh
[PASS] shim.generated_wrapper
[PASS] shim.runtime_errors
[PASS] shim.callback_unregister_safe
[PASS] shim.shutdown_reload
[PASS] compat.basic_and_symbols
[PASS] compat.vaargs_callbacks
[PASS] compat.bad_runtime_signature
[PASS] compat.errors_no_abort
[PASS] compat.repeat_load_unload
# rc=0，耗时 1.079s
```

```text
$ tests/real/run_browser_engine.sh --smoke
[PASS] real.version.dyn0
[PASS] real.free_loop.dyn0
[PASS] real.global_init_callback.dyn0
[PASS] real.version.dyn1
[PASS] real.free_loop.dyn1
[PASS] real.global_init_callback.dyn1
[PASS] real.browser_engine_smoke
# rc=0，耗时 4.048s

$ tests/real/run_browser_engine.sh --soak --duration 30
[PASS] real.soak.dyn0: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[PASS] real.soak.dyn1: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[PASS] real.browser_engine_soak
# rc=0，耗时 65.436s（dynarec=0/1 各 30s，临时空 HOME、Xvfb，无遗留进程/socket）
```

```text
$ tests/perf/bench_calls.sh
# rc=0，耗时 41.746s；性能表保存 build/perf/bench_table.md
add(3,4) median:        dynarec=0 6346.96 ns/call | dynarec=1 5933.85 ns/call
hello() median:         dynarec=0 6059.48 ns/call | dynarec=1 5624.49 ns/call
startup median:         dynarec=0 3.640 ms       | dynarec=1 4.013 ms
single-lib RSS 1k/10k:  0 / 0 KiB（两模式）
100-cycle stability:    dyn0 4→4 fd, 0→0 child, +4912 KiB；
                        dyn1 4→4 fd, 0→0 child, +9184 KiB
real get_param+free:    dynarec=0 206597.25 ns/pair | dynarec=1 26058.07 ns/pair
real RSS 1000 pairs:    0 KiB（两模式），fd 4→4，cleaned_children=0
[PASS] perf.initial.full: Summary: 14/14 suites passed, 0 failed
[PASS] perf.initial.key_suites.rep1/2/3: 13/13 suites passed
perf summary: pass_markers=704 fail_markers=0 skip_markers=12 rc_failures=0
[PASS] perf.bench_calls
```

```text
$ packaging/verify_package.sh
[PASS] license/input audit: notices complete, no NBL/box64 binaries in packaging inputs
[PASS] reproducibility: two clean builds produced identical sha256 hashes
[PASS] artifacts: weft-sdk-0.1.0-loongarch64.tar.gz (24765916 bytes),
                   weft_0.1.0_loong64.deb (13976312 bytes)
[PASS] deb metadata: dpkg-deb readable, Package=weft Version=0.1.0 Architecture=loong64
[PASS] contents: SDK and deb contain only the allowed 11 payload files (+ SDK manifest)
[PASS] binary audit: only expected ELF shared objects; byte-identical to build/libweft*.so
[PASS] deb control archive: only control, postinst, postrm
[PASS] license audit: THIRD-PARTY-NOTICES, box64 MIT LICENSE, Weft notice complete in SDK+deb
[PASS] sdk deps/symbols: no libbox64/libnbl DT_NEEDED; libweft 16 weft_*; engine weft_engine_* (13|calloc dlopen dlsym free)
[PASS] deb deps/symbols: no libbox64/libnbl DT_NEEDED; libweft 16 weft_*; engine weft_engine_* (13|calloc dlopen dlsym free)
[PASS] smoke guest: tests/initial/guest_basic.c compiled with zig
[PASS] smoke: add(3,4)=7, staged libweft/engine loaded from prefix, unload ok
[PASS] sdk smoke: clean staged install compiled/linked/ran add(3,4)=7 and loaded $ORIGIN engine
[PASS] smoke: add(3,4)=7, staged libweft/engine loaded from prefix, unload ok
[PASS] deb smoke: clean staged install compiled/linked/ran add(3,4)=7 and loaded $ORIGIN engine
PASS: weft packaging verification complete (13 checks)
# rc=0，耗时 39.057s
```

产物 sha256（`packaging/verify_package.sh` 确定性重建输出）：

```text
c161bde404e3b4354d18d6cabdb3a34ec684a01bb66f7f9aa79b2774d87f4772  build/packaging/weft_0.1.0_loong64.deb
ea00b079ea4d945b43871fdfafadac36511ff2e75a7c59fc9b9c65a6a9b03466  build/packaging/weft-sdk-0.1.0-loongarch64.tar.gz
```

### 2.8 许可证 / 产物 / 符号与依赖核对

- `nm -D --defined-only build/libweft.so`：恰好 **16** 个 `T weft_*` 导出
  （`weft_load/unload/dlopen/dlclose/dlsym/dlsym_with_signature/method_stub/dlinfo/
  dlerror/register_hostfunc/register_hostfunc_with_callback/
  register_hostfunc_with_callback_arg/register_hostfunc_with_vaargs_policy/
  register_hostdata/unregister_hostfunc/handle_signal`），无其它全局导出。
- `nm -D --defined-only --format=posix build/libweft-engine.so`：13 个 GLOBAL
  `T weft_engine_*`（`init/cleanup/dlopen/dlsym/dlclose/dlinfo/dlerror/call/
  make_callback_bridge/set_symbol_resolver/handle_signal/
  set_callback_dispatcher/invalidate_callback_bridge`）；另有 4 个 LOCAL
  `t calloc/dlopen/dlsym/free`（box64 内部 glue，绑定 LOCAL，不对外导出）。
- `ldd build/libweft.so`：仅 `libffi.so.8`、`libm.so.6`、`libc.so.6`、loader/vdso；
  无 `libbox64`/`libnbl`。`ldd build/libweft-engine.so`：仅 `libc.so.6`、`libm.so.6`、
  `libresolv.so.2`、loader/vdso；无 `libbox64`/`libnbl`。
- 仓库（排除 `build/`）中未发现 `libnbl*`、`libbox64-shared*`、`libbox64.so`
  二进制副本；`packaging/` 输入审计无 ELF/禁用文件名（由 verify_package 验证）。
- 许可证文件完整且与仓库原件逐字节一致（verify_package 校验）：
  `THIRD-PARTY-NOTICES.txt` sha256
  `9f1e57f82cf65bfcab130598863e877b57a0d45dc9fb27c701588231e06c6d6b`、
  `third_party/box64/LICENSE` sha256
  `18731c3637a3dfc5859be67db7d315d438c531396a4ed15a9c88421b520e7883`、
  `packaging/Weft-NOTICE.txt` sha256
  `138015971eb56bd97f74f8a2bd5769fb8efd016c3e746e49ee8571327aae3490`；
  包含 box64 MIT 版权/授予/声明/免责、NBL 不包含声明、libffi 系统依赖说明。
- 未修改/删除 legacy baseline（`build/box64/libbox64.so` 时间戳与 sha256 前后相同）。

### 2.9 OpenSpec 校验与任务状态

```text
$ openspec validate weft-generic-nbl --strict
Change 'weft-generic-nbl' is valid
# rc=0
```

`tasks.md` 未由本任务修改。验收时 `tasks.md` 中 52 个任务块有 50 个已勾选；
未勾选的是 **6.1**（`Runtime 上下文/错误/日志模块`）与 **7.5**（本任务）：
- 6.1 的实现/测试实际存在且 `ctest` 中 `unit_runtime_context` 通过（17/17 之列），
  仅 `tasks.md` 复选框尚未勾选，留待主 agent 更新；
- 7.5 本次已完成并通过验收，同样留待主 agent 更新 `tasks.md`。

按任务块达成情况汇总：

| DAG 块 | 任务数 | 当前 tasks.md 勾选 | 验收状态 |
| --- | --- | --- | --- |
| 1 契约/脚手架/测试基础设施（1.1–1.6） | 6 | 6/6 | 全部完成，initial/ctest/文档可用 |
| 2 box64 引擎基线/exit/dynarec spike（2.1–2.8） | 8 | 8/8 | 全部完成；真实库/dynarec/信号/内存结论已记录 |
| 3 签名/布局/ABI/变参/调用桩（3.1–3.8） | 8 | 8/8 | 全部完成，abi suite + ctest 通过 |
| 4 回调/hostfunc/注册表/变参（4.1–4.7） | 7 | 7/7 | 全部完成，callbacks/registry suite 通过 |
| 5 Loader/wrapped/dlclose/工具（5.1–5.7） | 7 | 7/7 | 全部完成，loader/deps_check suite 通过 |
| 6 Runtime 生命周期/线程/信号/内存/fork（6.1–6.7） | 11 | 10/11（6.1 未勾选但 `unit_runtime_context` 通过） | 功能验收通过，仅待勾选 6.1 |
| 7 真实库/迁移/性能/打包/最终验收（7.1–7.5） | 5 | 4/5（7.5 本次完成待勾选） | 真实库、compat、perf、打包、本验收全部通过 |
| **合计** | **52** | **50/52（6.1、7.5 待主 agent 勾选）** | **52 项功能目标均已实现/验证** |

`git status --short` 摘要（仓库初始状态即存在大量未跟踪项目文件，本任务不创建提交）：
`AM .gitmodules`、`AM third_party/box64`、根目录/子目录项目文件以 `??` 列出（16 条
顶层状态项）；`third_party/box64` 工作树干净；`docs/acceptance.md` 为新增，
`tests/initial/run_all.sh` 为修改。`build/`（含 `build/perf/`、`build/acceptance/`、
`build/packaging/`、`build/exit_legacy/`、legacy `build/box64/`）由 `.gitignore` 忽略。

## 3. 已知限制与未验证项（如实记录，不夸大）

- **真实自动登录 HOME 长时 soak 未执行**：真实库 smoke 与 30s Xvfb soak 均使用临时
  空 HOME（避免复制/改动用户账号凭据与配置），未覆盖自动登录业务路径；且嵌入式
  Weft 无 x86-exe CLI 入口，真实库 fork+execve `netdisk_service` 的 helper 仍由宿主
  runner 诊断退出/清理。旧 NBL 自动登录约 14–18s dynarec 崩溃在本次最小/真实库
  benchmark、smoke 与 30s 临时 HOME soak 中未复现，但不能据此断言完整登录业务路径已
  根治；`weft_config.dynarec=0` 回退路径已验证（见 `docs/perf.md`）。
- **打包验证范围**：`verify_package.sh` 只做确定性重建、tar/deb 解包到临时 prefix 的
  干净安装 smoke，不执行真实 `sudo dpkg -i`/`apt` 维护脚本或写入 `/usr/local`。
- **ABI/ISA 已知限制**：含 `long double` 的聚合体（如 `H{D}`）与 va_list 内聚合体/
  `long double` 在宿主桩路径返回 `WEFT_ERR_UNSUPPORTED`；`_Complex` 不支持；
  `isa.tls_local_exec` 因工具链无法在 DSO 生成 `R_X86_64_TPOFF32` 按约定 `[SKIP]`，
  loader 的 local-exec TLS 同类 SKIP；x87 部分边缘异常标志/超越函数细节见
  `docs/api.md`/`docs/architecture.md`。
- **安全边界**：guest 与宿主共享地址空间；Weft 实施 guest 内存区域边界与
  `MAP_FIXED` 保护，但不是恶意 guest 的安全沙箱。
- **卸载契约**：`weft_unload` 调用时不得存在并发 guest 调用/回调；旧句柄/旧调用桩
  在卸载后安全失败，但反复创建/卸载调用桩会按设计保留少量 libffi 闭包 quarantine
  页（已在 `docs/api.md`、`docs/perf.md` 记录）。
- **dynarec 性能/稳定性数字**来自本机样本，存在运行间波动；本报告与 `docs/perf.md`
  记录的是实际观测值而非跨机保证。
- **任务清单**：`tasks.md` 的 6.1/7.5 复选框及最终合入/归档由主 agent 按其流程更新；
  本任务未修改 `tasks.md`、`src/**`、`include/**`、CMake、`third_party/box64`、
  其它测试或文档。
