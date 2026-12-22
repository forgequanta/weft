# Proposal

## Why

最近的 Weft/box64 修复解决了 baidunetdisk 的 dynarec 崩溃，但后续审查仍发现若干正确性问题：`pthread_once` 在回调异常退出或 fork 后可能让等待者永久阻塞；嵌入式 guest `execve` 丢失 Linux 的失败/errno 语义并把宿主环境泄漏到子进程库解析；`la64_next` 信号帧寄存器溢出未正确处理 LBT 标志与非原子溢出窗口；callback 注销后重新注册会经残留 alternate 映射访问已释放记录；宿主与 guest 还共享 errno。打包与文档也与新增的 `weft-exec` 产物及当前导出计数不一致。

## What Changes

- **Guest `pthread_once`**：用 glibc 兼容 `0/1/2` 状态机 + futex 等待/唤醒加每线程嵌套 guest 回调帧替换原裸 futex 实现，保存恢复 errno，并在取消/线程退出/fork/guest `longjmp` 场景恢复 in-progress 控制块；保持 32 位与 `call_once` 路径一致。
- **嵌入式 guest exec / `weft-exec`**：统一 exec 目标解析与预检，使 `execve`/`posix_spawn` 对可检测失败返回 Linux 兼容的 `-1`/`errno`；通过私有结构化通道传递启动配置与 guest argv/envp，不再把 `WEFT_EXEC_*`/`BOX64_ARG0` 泄漏到 guest 环境；helper 路径解析改为绝对路径并失败关闭；`weft-exec` 仅链接 `$ORIGIN`-only `DT_RPATH`；`weft_engine_exec_main` 改为一次性原子入口、可回滚、正确配置信号协作并符合 `WEFT_EXIT_LINUX` 语义；显式处理 shebang/`/proc/self/exe`/PATH/前导短横线/setuid/FD_CLOEXEC 边界。
- **LA64 信号帧状态**：写 `emu->eflags` 前合并 LBT 标志，使 spill 窗口在信号下保持一致，同步 `LinkNext` 返回后的 RIP，并用共享宏与编译期偏移断言覆盖其它宿主 C 调用入口。
- **Callback bridge / alternate 映射**：callback 记录与 bridge 稳定保留到引擎清理，使同一 host entry 注销后重新注册安全复用/退役；让进程全局 alternate 映射支持并发读与安全写入。
- **Errno 隔离**：在 host↔guest 调用边界分别保存恢复宿主与 guest errno，确保内部 wrapper/syscall 不把 errno 变化泄漏到 guest 状态。
- **验证与文档**：为上述边界补充自动化测试，在打包校验中检查 `weft-exec` 的 ELF/依赖/RPATH，并把架构/API/打包/测试文档同步到 14 个引擎导出、12 个 payload 文件与当前 helper 限制。

## Capabilities

### New Capabilities

- `weft-guest-exec`：嵌入式 guest `execve`/`execvp`/`posix_spawn` 的目标解析、错误/errno 语义、helper 配置通道、`weft-exec` 部署与隔离行为。

### Modified Capabilities

- `weft-runtime`：guest `pthread_once` 生命周期/取消/fork 语义与宿主/guest errno 边界隔离。
- `weft-host-bridge-safety`：callback bridge 失效/重新注册生命周期与 alternate 映射并发安全。
- `weft-signal-memory-safety`：dynarec 链接/host-call 窗口信号帧中的完整一致 guest 寄存器/标志状态。
- `weft-loader-policy`：嵌入式 guest-exec helper 保持显式 `library_paths` 与宿主环境隔离。
- `weft-build-verification`：`weft-exec` 打包/ELF/RPATH 校验、新增运行时/exec 回归覆盖与文档/导出计数一致性。

## Impact

- 受影响代码：`third_party/box64/src/libtools/threads.c`、`threads32.c`、`src/dynarec/la64/la64_next.S`、`la64_epilog.S`/共享 helper 宏、`src/dynarec/la64/dynarec_la64_helper.c`、`src/libtools/signals.c`、`src/wrapped/wrappedlibc.c`、`src/core.c`、`libweft/weft_engine.c`、`src/tools/alternate.c`、根 stub/callback/engine-call 路径、`tools/weft-exec.c`、`CMakeLists.txt`。
- 受影响 API：内部 `weft_engine_exec_main` 启动通道与 helper 配置；不破坏 16 个公开 `weft_*` 导出。`libweft-engine.so` 保持显式允许列表（当前为 14 个 `weft_engine_*` 接口）。
- 受影响打包/文档：`packaging/build_package.sh`、`packaging/verify_package.sh`、`packaging/Weft-NOTICE.txt`、`docs/architecture.md`、`docs/api.md`、`docs/packaging.md`、`docs/real-browserengine.md`、`docs/perf.md`、`docs/testing.md`、`docs/acceptance.md`。
- 明确不做：恢复活动 pin / `WEFT_ERR_BUSY` 卸载协商；为不可信 guest 新增进程隔离模式；未列出的更大范围 ABI fuzz/加载策略覆盖/性能重构。
