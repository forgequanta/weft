# 真实 `libbrowserengine-x86_64.so` 接入冒烟与 soak（任务 7.2）

日期：2026-12-17
宿主：LoongArch64（Loongnix 25，Linux 6.6.52-loong64，gcc 14.2，glibc 2.43，zig 0.17.1）

## 1. 环境与真实库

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
  不重建 `build/box64`/`libbox64`）。
- box64 引擎侧前置修复已由主 agent 的 box64 会话合入：
  - `e135e59fe weft-loader: prefer emulated GTK stack and skip wrapped GTK globals`
    （使真实库依赖的 GTK/GLib/Pango/Cairo 栈按 emulated 加载，并修复
    emulated `libgdk-x11` 的 `gdk_display` 全局符号 workaround 空指针崩溃）。
- 宿主已具备 `/usr/bin/Xvfb` 与 `xdpyinfo`。

## 2. 交付文件与命令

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
tests/real/run_browser_engine.sh --compile
tests/real/run_browser_engine.sh --smoke
tests/real/run_browser_engine.sh --smoke --no-fork
tests/real/run_browser_engine.sh --soak --duration 30
```

可选环境变量：`WEFT_BUILD_DIR`、`REAL_ENGINE_LIB`、`WEFT_NBL_SHIM_SRC`、`CC`、
`WEFT_REAL_DISPLAY`；`--soak-home DIR` 可指定 soak 使用的 HOME 目录（默认每次
运行创建临时空 HOME）。

## 3. 实际 smoke 结果

### 3.1 `--compile` / `--no-fork`

```text
$ tests/real/run_browser_engine.sh --compile
[PASS] real.compile

$ tests/real/run_browser_engine.sh --smoke --no-fork
...
[PASS] real.version.dyn0
[PASS] real.free_loop.dyn0
[PASS] real.global_init_callback.dyn0
[PASS] real.version.dyn1
[PASS] real.free_loop.dyn1
[PASS] real.global_init_callback.dyn1
[PASS] real.browser_engine_smoke
（exit 0）
```

### 3.2 `--smoke`（默认 dynarec=0 与 dynarec=1，约 4 秒）

```text
$ tests/real/run_browser_engine.sh --smoke
[INFO] real: engine=/opt/baidunetdisk/libbrowserengine-x86_64.so
[INFO] real: build=/home/wgq/workspace/weft/build/libweft.so (+libweft-engine.so)
[INFO] real: version=ELF 64-bit LSB shared object, x86-64
[INFO] real: HOME=/tmp/weft-real.XXXXXX/home (isolated temp HOME)
[INFO] real: running smoke with weft_config.dynarec=0
[INFO] real.version.dyn0.version=1.3.7.42 status=47 param0=/tmp/weft-real.XXXXXX/home/.config/baidunetdisk
[PASS] real.version.dyn0
[INFO] real.free_loop.dyn0.free_loop iterations=1000 rss_before_kb=68528 rss_after_kb=68528 rss_growth_kb=0
[PASS] real.free_loop.dyn0
[INFO] real: guest execve of x86 netdisk_service is unsupported by embedded Weft (no x86-exe CLI re-exec); helper exiting
ndevice name: tailscale0
[INFO] real.global_init_callback.dyn0.global_init rc=0 global_uninit=0 log_cb_calls=0 event_cb_calls=1 event_type=58 event_payload={"status":"0","text":"百度网盘"}
 bad_log_cb=0 waited_ms=0
[PASS] real.global_init_callback.dyn0
[INFO] real: running smoke with weft_config.dynarec=1
[INFO] real.version.dyn1.version=1.3.7.42 status=47 param0=/tmp/weft-real.XXXXXX/home/.config/baidunetdisk
[PASS] real.version.dyn1
[INFO] real.free_loop.dyn1.free_loop iterations=1000 rss_before_kb=104880 rss_after_kb=104880 rss_growth_kb=0
[PASS] real.free_loop.dyn1
[INFO] real: guest execve of x86 netdisk_service is unsupported by embedded Weft (no x86-exe CLI re-exec); helper exiting
ndevice name: tailscale0
[INFO] real.global_init_callback.dyn1.global_init rc=0 global_uninit=0 log_cb_calls=0 event_cb_calls=1 event_type=58 event_payload={"status":"0","text":"百度网盘"}
 bad_log_cb=0 waited_ms=0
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
| 宿主回调调用 | `event_cb_calls=1`，type=58 | `event_cb_calls=1`，type=58 |
| `browser_engine_global_uninit` | 返回 0 | 返回 0 |
| 超时/信号 | 无 | 无 |

说明：`browser_engine_get_param_by_id(0)` 返回的路径位于测试隔离的临时 HOME
（`status=47` 为当前库对 id 0 返回的状态值；2.8 spike 的 `status=30` 为不同
配置路径/环境下观测，本测试只断言字符串非空与 free 行为）。

### 3.3 global_init 回调验证方式（真实触发，不伪造）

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

## 4. netdisk_service fork+exec 的限制与处理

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

## 5. 真实 Electron / Xvfb soak 结果

执行命令（临时空 HOME、Xvfb `:97`、dynarec=0/1 各 30s；脚本仅在临时目录符号
链接 `/opt/baidunetdisk` 应用树，并用只读参考 `generated/nbl_shim.c` +
`compat/weft_nbl_runtime.c` 重新编译 Weft 后端 `libbrowserengine.so` shim；
不复制 NBL 二进制）：

```sh
$ tests/real/run_browser_engine.sh --soak --duration 30
[INFO] real.soak: dynarec=0 duration=30s display=:97 home=/tmp/weft-real.XXXXXX/run-dyn0/home
[PASS] real.soak.dyn0: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[INFO] real.soak: dynarec=1 duration=30s display=:97 home=/tmp/weft-real.XXXXXX/run-dyn1/home
[PASS] real.soak.dyn1: ran 30s version=1.3.7.42 no-crash no-be-server no-socket
[PASS] real.browser_engine_soak
（exit 0）
```

- 两种模式均观察到应用日志中的 `browser engine version: 1.3.7.42`；30s 内进程
  未出现 `SIGSEGV`/`SIGABRT`/core dump 标记，未出现 `be-server` 进程，XDG
  runtime 目录无遗留 socket；结束后脚本清理自身启动的应用进程与 Xvfb，无遗留
  进程。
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

## 6. 回归与环境假设

- `tests/initial/run_all.sh`：`Summary: 14/14 suites passed, 0 failed`。
- `ctest --test-dir build --output-on-failure`：`100% tests passed, 0 failed out of 17`。
- 假设 `/opt/baidunetdisk` 与 `/usr/gnemul/lat-x86_64` 的 x86 库由外部包提供，
  测试脚本只读引用；smoke 使用临时 HOME 避免改写用户配置。
- 本任务仅修改/新增 `tests/real/**` 与 `docs/real-browserengine.md`；未修改
  `src/**`、`include/**`、`third_party/box64/**`、CMake、tasks.md、
  `tests/compat` 或 `docs/nbl-migration.md`。
