# 真实 `libbrowserengine-x86_64.so` 接入冒烟与 soak（任务 7.3）

日期：2026-12-19
宿主：LoongArch64（Loongnix 25，Linux 6.6.52-loong64，gcc 14.2，glibc 2.43，zig 0.17.1）

## 1. 环境与基线

- 真实库：`/opt/baidunetdisk/libbrowserengine-x86_64.so`
  - 大小 18,597,400 bytes；`ELF 64-bit LSB shared object, x86-64`；stripped。
  - 导出 439 个动态符号，包括：
    - `browser_engine_get_version` (`pFv`) → `1.3.7.42`
    - `browser_engine_get_param_by_id` (`pFip`)
    - `browser_engine_free` (`IFp`)（库中无 `FreeStr` 动态符号）
    - `browser_engine_global_init` (`IFppp`)：回调参数签名分别为
      `vFIp`（`browserEngineInternalLogCallback`）与 `vFipi`
      （`browserEngineCommonEventCallback`）
    - `browser_engine_global_uninit` (`IFp`)
- 依赖目录（只读引用，不复制、不修改）：
  - `/opt/baidunetdisk`（应用自带 x86 库与 Electron 应用）
  - `/usr/gnemul/lat-x86_64/{usr/lib/x86_64-linux-gnu,usr/lib,lib/x86_64-linux-gnu,lib}`
- Weft 构建产物：`build/libweft.so`、`build/libweft-engine.so`（沿用现有构建，
  不重建 `build/box64`/`libbox64`）。本轮为验证 loader 策略修复执行了
  `cmake --build build -j`。
- box64 基线 HEAD：`fb387b49b673ec65be3200e498f8e805746dbd8d`
  （7.1 的 `wrappedlibdl: raise ERROR_LEN` 提交）。
- 宿主已具备 `/usr/bin/Xvfb` 与 `xdpyinfo`。

### 1.1 修改前失败基线

环境具备真实库，因此 `tests/real/run_browser_engine.sh --smoke --dynarec 0`
不是 SKIP 而是实际加载真实库，并以 RC=1 失败：

```text
[INFO] real: running smoke with weft_config.dynarec=0
[BOX64] Error: Symbol xcb_render_composite_glyphs_32 not found, cannot apply
        R_X86_64_JUMP_SLOT ... in /usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu/libcairo.so.2
[BOX64] Error: Symbol xcb_render_pictscreen_next not found ...
[BOX64] Error: Symbol xcb_render_composite_glyphs_8 not found ...
[BOX64] Error: Symbol xcb_render_free_glyphs not found ...
... 共大量 xcb_render_* JUMP_SLOT 缺失 ...
[BOX64] Error: relocating Plt symbols in elf libcairo.so.2
[FAIL] real.version.dyn0: weft_dlopen(/opt/baidunetdisk/libbrowserengine-x86_64.so) failed:
       ... Symbol xcb_render_composite_glyphs_32 not found in library
       /usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu/libcairo.so.2
[FAIL] real.smoke.dyn0: runner failed with exit code 1
```

完整基线日志归档：`/tmp/opencode/r73_baseline_smoke0.log`（本机临时证据）。

### 1.2 根因

- 真实库依赖 emulated `libcairo.so.2`，后者动态需要
  `libxcb-render.so.0` 的 `xcb_render_composite_glyphs_8/16/32`、
  `xcb_render_create_radial_gradient`、`xcb_render_query_pict_formats_*`
  等 35+ 个 `xcb_render_*` 符号。
- 默认 loader 策略（`src/loader/policy.c` 与 box64
  `src/box64context.c` 的同一默认表）把 `libxcb-render.so` 与
  `libxcb-render-util.so` 归入 wrapped，而 box64 的
  `wrappedlibxcbrender_private.h` 中所需 `xcb_render_composite_glyphs_*` 等 `GO(...)`
  缺失/大量注释，仅保留 14 项 GO，`wrappedlibxcbrenderutil_private.h` 也仅保留 2 项
  GO；wrapped
  `libxcb-render.so.0` 不导出 `libcairo` 所需符号，导致 emulated
  `libcairo.so.2` 重定位失败。
- 宿主/gnemul 的 x86 库
  `/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu/libxcb-render.so.0`
  本身完整导出 234 个函数（含全部所需 `xcb_render_*`）。因此最小正确修复是
  将这两个 xcb 扩展库归为 emulated，由真实 guest 库解析符号，而不是扩充或
  伪造 wrapped 符号表。

## 2. 根因修复与改动范围

1. **根仓库最小生产修复（未 commit，按 7.3 要求）**
   - `src/loader/policy.c`：从 `k_default_wrapped[]` 移除
     `libxcb-render.so`、`libxcb-render-util.so`，并注释说明其 box64 wrapper
     不完整、必须 emulated。
   - `tests/real/runner_browser_engine.c`：在 `weft_config` 初始化中补齐当前
     公共 API 要求的 `cfg.struct_size = sizeof(cfg)` 与
     `cfg.abi_version = WEFT_ABI_VERSION`，避免真实库配置校验先行失败。
2. **box64 同步修复（已提交，子模块干净）**
   - commit：`f30ab73a36acf200900a676b50aa9ab640cf48ef`
     （parent `fb387b49b673ec65be3200e498f8e805746dbd8d`）
   - message：`weft-loader: emulate incomplete libxcb-render wrappers`
   - 文件：`third_party/box64/src/box64context.c`，从
     `weft_default_wrapped_libs[]` 同步移除 `libxcb-render-util.so` 与
     `libxcb-render.so`，保持引擎无 hook 默认策略与 `src/loader/policy.c`
     一致。
3. **影响范围**：仅这两个库由 wrapped 改为 emulated；其余 X11/xcb/GL/ALSA/
   Vulkan wrapped 表项不变。未修改系统库、未复制 NBL 二进制、未改
   `tests/stress/**`、`docs/testing.md`、`docs/perf.md` 或打包/CMake。
4. **7.4 已同步文档**：`docs/api.md` 与 `docs/architecture.md` 的默认
   wrapped 表已更新为 75 项（移除 `libxcb-render.so`/`libxcb-render-util.so`，
   说明其必须 emulated 及 box64 wrapper GO 导出不完整原因）；`docs/testing.md`
   的 baseline/7.3 结果、`docs/exit.md` 与 `docs/review-findings.md` 已同步；
   `loader.direct_engine_policy` 锁定 75 项全表与 box64 默认表一致及两库 emulated。

## 3. 交付文件与命令

- `tests/real/run_browser_engine.sh`
  - `--smoke`：检查真实库存在（缺失输出 `[SKIP]` 并返回 0），编译并运行
    `tests/real/runner_browser_engine.c`，分别以 `weft_config.dynarec=0/1`
    通过 `libweft.so` 公共 API 加载真实库：
    - 断言 `browser_engine_get_version()` == `1.3.7.42`
    - 调用 `browser_engine_get_param_by_id(0, &status)` 并验证
      `browser_engine_free()`：1000 次循环，断言字符串非空、free 返回 0、
      RSS 增量在阈值内
    - 注册 `vFIp` / `vFipi` 宿主回调，调用 `browser_engine_global_init()`，
      再调用 `browser_engine_global_uninit()` 触发真实 common-event 回调，
      断言回调被调用（type=58，payload 非空）
    - 所有调用只走 `libweft.so` 公开 API；配置仅通过
      `weft_config.library_paths` / `dynarec` 传递；不设置宿主
      `LD_LIBRARY_PATH`/`BOX64_*`/`LD_PRELOAD`；smoke 使用临时 HOME 隔离副作用
  - 支持 `--compile`、`--no-fork`、`--dynarec 0|1`、`--timeout`。
  - `--soak` / `--xvfb`：用临时目录**符号链接**引用 `/opt/baidunetdisk`
    应用树（不复制 NBL/Electron 二进制），用只读参考
    `nbl-bridge/generated/nbl_shim.c` + `compat/weft_nbl_runtime.c` 重新编译
    Weft 后端的 `libbrowserengine.so` shim，在 Xvfb 下以 dynarec=0/1 启动
    真实 Electron 应用；检查版本日志、SIGSEGV/SIGABRT 标记、`be-server` 进程、
    XDG runtime 目录 socket，结束后清理应用进程与 Xvfb。
- `tests/real/runner_browser_engine.c`：宿主 smoke runner，逐 case `fork` 隔离；
  对真实库 fork+execve 的 x86 `netdisk_service` 辅助进程做明确诊断并清理。
- `docs/real-browserengine.md`：本文档。

可复现命令：

```sh
cd /home/wgq/workspace/weft
tests/real/run_browser_engine.sh --smoke
tests/real/run_browser_engine.sh --smoke --dynarec 0
tests/real/run_browser_engine.sh --soak --duration 30
```

可选环境变量：`WEFT_BUILD_DIR`、`REAL_ENGINE_LIB`、`WEFT_NBL_SHIM_SRC`、`CC`、
`WEFT_REAL_DISPLAY`；`--soak-home DIR` 可指定 soak 使用的 HOME 目录（默认每次
运行创建临时空 HOME）。

## 4. 实际 smoke 结果（修复后）

### 4.1 `--smoke --dynarec 0`（约 3 秒，RC=0）

```text
$ tests/real/run_browser_engine.sh --smoke --dynarec 0
[INFO] real: engine=/opt/baidunetdisk/libbrowserengine-x86_64.so
[INFO] real: build=/home/wgq/workspace/weft/build/libweft.so (+libweft-engine.so)
[INFO] real: running smoke with weft_config.dynarec=0
[INFO] real.version.dyn0.version=1.3.7.42 status=47 param0=/tmp/weft-real.OdzDwZ/home/.config/baidunetdisk
[PASS] real.version.dyn0
[INFO] real.free_loop.dyn0.free_loop iterations=1000 rss_before_kb=68672 rss_after_kb=68672 rss_growth_kb=0
[PASS] real.free_loop.dyn0
[INFO] real.global_init_callback.dyn0.global_init rc=0 global_uninit=0 log_cb_calls=0 event_cb_calls=1 event_type=58 event_payload={"status":"0","text":"百度网盘"} bad_log_cb=0 waited_ms=0
[PASS] real.global_init_callback.dyn0
[PASS] real.browser_engine_smoke
（exit 0）
```

### 4.2 `--smoke`（默认 dynarec=0 与 dynarec=1 两轮，约 6 秒，RC=0）

```text
$ tests/real/run_browser_engine.sh --smoke
[INFO] real: running smoke with weft_config.dynarec=0
[INFO] real.version.dyn0.version=1.3.7.42 status=47 param0=/tmp/weft-real.qjAd8J/home/.config/baidunetdisk
[PASS] real.version.dyn0
[INFO] real.free_loop.dyn0.free_loop iterations=1000 rss_before_kb=67728 rss_after_kb=67728 rss_growth_kb=0
[PASS] real.free_loop.dyn0
[INFO] real.global_init_callback.dyn0.global_init rc=0 global_uninit=0 log_cb_calls=0 event_cb_calls=1 event_type=58 event_payload={"status":"0","text":"百度网盘"} bad_log_cb=0 waited_ms=0
[PASS] real.global_init_callback.dyn0
[INFO] real: running smoke with weft_config.dynarec=1
[INFO] real.version.dyn1.version=1.3.7.42 status=47 param0=/tmp/weft-real.qjAd8J/home/.config/baidunetdisk
[PASS] real.version.dyn1
[INFO] real.free_loop.dyn1.free_loop iterations=1000 rss_before_kb=103216 rss_after_kb=103216 rss_growth_kb=0
[PASS] real.free_loop.dyn1
[INFO] real.global_init_callback.dyn1.global_init rc=0 global_uninit=0 log_cb_calls=0 event_cb_calls=1 event_type=58 event_payload={"status":"0","text":"百度网盘"} bad_log_cb=0 waited_ms=50
[PASS] real.global_init_callback.dyn1
[PASS] real.browser_engine_smoke
（exit 0）
```

结果要点：

| 项目 | dynarec=0 | dynarec=1 |
|---|---|---|
| `browser_engine_get_version()` | `1.3.7.42` | `1.3.7.42` |
| `get_param_by_id(0,&status)` | 非空路径，`status=47` | 非空路径，`status=47` |
| 1000 次 `get_param_by_id` + `browser_engine_free` | 全成功，free 返回 0，RSS 增量 0 KiB | 全成功，free 返回 0，RSS 增量 0 KiB |
| `browser_engine_global_init` | 返回 0 | 返回 0 |
| 宿主回调调用 | `event_cb_calls=1`，type=58，payload 非空 | `event_cb_calls=1`，type=58，payload 非空 |
| `browser_engine_global_uninit` | 返回 0 | 返回 0 |
| 超时/信号 | 无 | 无 |

说明：`browser_engine_get_param_by_id(0)` 返回的路径位于测试隔离的临时 HOME
（`status=47` 为当前库对 id 0 返回的状态值；2.8 spike 的 `status=30` 为不同
配置路径/环境下观测，本测试只断言字符串非空与 free 行为）。

### 4.3 global_init 回调验证方式（真实触发，不伪造）

- `browser_engine_global_init(log_cb, event_cb, cmdline)` 将两个宿主回调存入库内
  全局对象（反汇编确认 `0x1bc7b0`/`0x1bd4b0` 保存回调）。
- 库内 `log_cb` 仅走可选日志分支：普通日志需要配置
  `application/is_log_callback`，stat-log 分支需要 `application/is_stat_log_callback`
  且 `browser_engine_minos_log` 的 tag 匹配 `user_statistic`；隔离临时 HOME
  默认没有这些配置，因此 `log_cb_calls=0` 属预期行为（回调已注册且未伪造调用）。
- `browser_engine_global_uninit(NULL)` 会通过之前 `global_init` 保存的
  common-event 回调真实回调宿主，实测同步收到 type=`58`、
  payload=`{"status":"0","text":"百度网盘"}`；这验证了真实库
  guest→host 回调桥（`AddBridge + addAlternate` + hostfunc dispatcher）的
  端到端调用，而不是只检查注册返回值。
- smoke 断言 `global_uninit` 后 `event_cb_calls > 0`、event type=58、payload 非空；
  日志输出明确区分 `log_cb_calls=0` 与真实触发的 `event_cb_calls=1`。

## 5. netdisk_service fork+exec 的限制与处理

- 真实库在 `global_init` 过程中会 fork+execve x86_64 辅助程序
  `/opt/baidunetdisk/netdisk_service`（`file` 确认是 x86-64 ELF）。
- Weft 嵌入式 engine 中 `third_party/box64/libweft/weft_engine.c` 将
  `my_context->box64path`/`fullpath` 设为宿主可执行文件路径（`readlink
  /proc/self/exe`，即 `runner_browser_engine`/Electron 宿主）。box64 的
  `my_execve()` 对 x86 ELF 子进程会把 `box64path` 作为 `argv[0]` re-exec，
  使 Weft 当前的 `box64path` 指向宿主进程，于是实际变为
  `execve(runner_browser_engine, [runner_browser_engine, "/opt/baidunetdisk/netdisk_service", ...])`；
  runner 因而会看到 `/opt/baidunetdisk/netdisk_service` 参数并曾报
  `unknown argument: /opt/baidunetdisk/netdisk_service`。
- 当前处理（不修改 src/box64、不改变系统服务）：
  - `runner_browser_engine.c` 入口识别该 helper re-exec 参数，输出明确诊断
    `[INFO] real: guest execve of x86 netdisk_service is unsupported by embedded
    Weft (no x86-exe CLI re-exec); helper exiting` 并返回 126；
  - `global_uninit` 后清理/回收仅由本测试进程直接派生的子进程
    （读取 `/proc/self/task/<pid>/children`，不会触碰用户已有服务），本次
    smoke 后确认无遗留 `netdisk_service`/runner 进程；
  - smoke 核心断言不依赖后台 `netdisk_service`。
- 已知限制/后续建议：Weft 设计 Non-goal 不提供 x86 可执行文件 CLI 入口，因此
  在真实 Electron 宿主中，若要支持库内 fork+execve `netdisk_service`，需要在
  Weft 集成层提供“宿主 CLI/re-exec 入口”或由应用预启动/外部托管该服务；
  当前 embedded 场景记录下来，不通过修改系统库或伪造 `box64path` 绕过。

## 6. 真实 Electron / Xvfb soak 结果

执行命令（临时空 HOME、Xvfb `:97`、dynarec=0/1 各 30s；脚本仅在临时目录符号
链接 `/opt/baidunetdisk` 应用树，并用只读参考 `generated/nbl_shim.c` +
`compat/weft_nbl_runtime.c` 重新编译 Weft 后端 `libbrowserengine.so` shim；
不复制 NBL 二进制），总耗时 68 秒，RC=0：

```sh
$ tests/real/run_browser_engine.sh --soak --duration 30
[INFO] real.soak: dynarec=0 duration=30s display=:97 home=/tmp/weft-real.8aohbh/run-dyn0/home
[PASS] real.soak.dyn0: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[INFO] real.soak: dynarec=1 duration=30s display=:97 home=/tmp/weft-real.8aohbh/run-dyn1/home
[PASS] real.soak.dyn1: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[PASS] real.browser_engine_soak
（exit 0）
```

- 两种模式均观察到应用日志中的 `browser engine version: 1.3.7.42`；30s 内进程
  未出现 `SIGSEGV`/`SIGABRT`/core dump 标记，未出现 `be-server` 进程，XDG
  runtime 目录无遗留 socket；结束后脚本清理自身启动的应用进程与 Xvfb，无遗留
  进程，临时目录已删除。
- 本次 soak 使用**临时空 HOME**，未使用自动登录 HOME，也未复制用户原始
  `/home/wgq/.config/baidunetdisk`（避免改动/复制用户账号与凭据；也因
  `netdisk_service` 嵌入式 re-exec 限制，服务未启动）。因此“真实自动登录
  业务 30s+”仍需在具备可用服务启动方案与账号隔离副本时复测；当前结果证明
  真实 Electron 进程在 Weft 生成式 shim 下加载真实 x86 引擎、版本日志生效、
  无崩溃/无进程/socket 泄漏。
- 旧 NBL/box64 的两个真实负载问题（自动登录 HOME 下 `ExitManager` 调 guest
  `exit()` 触发 `my_exit` 清理竞争 SIGSEGV；dynarec=1 生成代码路径约
  14–18s SIGSEGV）在本次 smoke（dynarec=0/1）与临时 HOME 30s soak
  （dynarec=0/1）中均**未复现**；自动登录 HOME 长时 soak 未执行，不能据此
  断言已完全消除旧崩溃，保留 `WEFT_NBL_DYNAREC=0` 回退建议。

## 7. 回归验证与 7.4/7.5 交接

本轮修复后验证命令与结果：

- `ctest --test-dir build --output-on-failure`：**20/20 passed**，总耗时约 29s。
- `tests/initial/run_all.sh --all`：**Summary: 14/14 suites passed, 0 failed**，
  总耗时约 100s；**Extras summary: 5 passed, 0 skipped, 0 failed (total 5)**：
  - `compat` PASS；
  - `run_all.extra.real.smoke` **PASS**（真实库存在，dynarec=0/1 均通过；
    之前的 `xcb_render_composite_glyphs_32` 失败已消除）；
  - `perf` PASS（dynarec=0/1 benchmark + 100 reload stability）；
  - `packaging.verify` PASS；
  - `legacy.exit_red` PASS（明确复现旧版 hidden-crash 红证）。
- 各 suite 计数：abi 41/0、basic 7/0、callbacks 13/0、deps_check 7/0、dummy 2/0、
  exit 21/0、fork 13/0、isa 23/1（预期 SKIP）、loader 53/2（两项 TLS local-exec
  工具链限制预期 SKIP）、memory 19/0、negative 6/0、registry 31/0、signals 15/0、
  threads 34/0。
- `tests/spikes/run_root_build_smoke.sh build`：PASS（导出 16/13，
  `weft_load(NULL)` 从 `$ORIGIN` 加载引擎并卸载成功）。
- `openspec validate --all`：5 passed / 0 failed。
- `git diff --check`（根仓库与 box64 子模块）：干净；box64 子模块干净，
  HEAD=`f30ab73a36acf200900a676b50aa9ab640cf48ef`。
- 本任务未 commit 根仓库；根改动仅有 `src/loader/policy.c`、
  `tests/real/runner_browser_engine.c`、`docs/real-browserengine.md`，以及
  box64 子模块提交 `f30ab73a3`。

交接：

- **7.2**：ASan/UBSan 与 TSan 压力矩阵已记录在 `docs/testing.md` 第 8 章
  （ASan+UBSan 15/15 PASS、TSan 11 PASS/4 平台 SKIP/0 FAIL、plain 15/15；
  `src/runtime/context.c singleton_ctx_reset` 数据竞争已修复）；7.3 的
  smoke/soak 与 run_all 回归不替代 7.2 消毒器结果。
- **7.4**：已完成文档同步：`docs/api.md`/`docs/architecture.md` 默认 wrapped
  表更新为 75 项（移除 `libxcb-render.so`/`libxcb-render-util.so`，说明两者必须
  emulated 及 GO 导出不完整原因）；`docs/testing.md` 旧 extras 阻塞记录已更新
  为 5/5 PASS 与 7.3 结果；`docs/exit.md`/`docs/packaging.md`/
  `docs/review-findings.md` 已同步；真实库限制（临时空 HOME 非自动登录业务、
  embedded Weft 无 x86 CLI re-exec/netdisk_service、旧 NBL 崩溃未复现不宣称消除）
  保持明确记录。
- **7.5**：从干净 build 目录执行完整最终集成验证时，需包含本次 box64 commit
  `f30ab73a3` 与根 `src/loader/policy.c`/`tests/real/runner_browser_engine.c`
  改动；`run_all.sh --all` 当前 extras 已全绿（含真实库 smoke），可用
  `--with-soak` 复跑 30s soak 作为验收证据。`tests/real/run_browser_engine.sh`
  已修正 soak 提前退出判定：即使应用 rc=0 且已打印版本，只要 elapsed <
  SOAK_DURATION 即判 FAIL（避免伪 PASS），正常 30s 通过；本机短/30s soak 结果
  见 7.4/7.5 验证记录。

环境假设：`/opt/baidunetdisk` 与 `/usr/gnemul/lat-x86_64` 的 x86 库由外部包
只读提供，测试脚本只读引用；smoke/soak 使用临时 HOME 避免改写用户配置。
