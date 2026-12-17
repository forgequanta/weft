# 真实引擎 / dynarec / 信号与地址空间早期 spike (task 2.8)

日期：2026-12-16
宿主：LoongArch64（Loongson-3A6000, 8 vCPU, 48-bit VA）；Loongnix 25（Linux 6.6.52-loong64）；gcc 14.2；glibc 2.43；zig 0.17.1

## 环境与基线

- box64 submodule：`third_party/box64`，固定 commit `f9d704df57af33b0c4409cb00e9ef4cb46a2e648`。
- 基线产物：复用任务 2.1 已存在的 `build/box64/libbox64.so`（约 103 MB，`RelWithDebInfo`，构建配置 `-DLIBBOX64=ON -DLARCH64=ON -DLARCH64_DYNAREC=ON -DNOBOX64=ON -DNOGIT=ON`）。本任务未重新配置/覆盖 `build/box64`，未修改 `third_party/box64` 任何源码。
- 脚本在 `build/box64/libbox64.so` 缺失时会自行在独立目录 `build/box64-2.8` 按相同参数构建基线，避免与并行任务冲突。
- 真实库：`/opt/baidunetdisk/libbrowserengine-x86_64.so`（18,597,400 bytes，x86-64 ELF shared object，dynamically linked，stripped）。
- 依赖环境：`/opt/baidunetdisk`（应用携带的 x86 库）与 `/usr/gnemul/lat-x86_64/{usr/lib/x86_64-linux-gnu,usr/lib,lib/x86_64-linux-gnu,lib}`（guest 系统库）。脚本仅引用，不复制任何 NBL / 龙芯二进制。
- 宿主探针源码/产物均生成在 `build/spikes/real-engine-probe/`（gitignored），脚本可重复运行。

## 实际探针命令

```bash
cd /home/wgq/workspace/weft
tests/spikes/real_engine_probe.sh
```

脚本流程：

1. 检查 `/opt/baidunetdisk/libbrowserengine-x86_64.so`；缺失时输出 `[SKIP] ...` 并退出 0。
2. 生成并编译宿主探针 `build/spikes/real-engine-probe/probe_host.c`。探针**不直接链接** `libbox64.so`，而是在 `main` 中用 `dlopen` 加载，依次查询信号快照、执行 `libbox64_init()`、加载真实引擎并调用 API。
3. 通过 `timeout -k 3 30` 分别以 `BOX64_DYNAREC=0` 和 `BOX64_DYNAREC=1` 运行探针，设置：
   `BOX64_PREFER_EMULATED=1`、`BOX64_LD_LIBRARY_PATH=<app>:<gnemul paths>`、`BOX64_NOBANNER=1`、`BOX64_LOG=0`。
4. 以 `BOX64_DYNAREC=0` 启动 5 个全新进程做地址空间/ASLR 重复观测。
5. 输出关键证据文件路径和摘要；探测完成即返回 0（dynarec=1 崩溃也会被记录而不会让脚本失败）。

真实库导出符号先用 `nm -D --defined-only` / `readelf -Ws` 只读探测：

- `browser_engine_get_version`：`const char *browser_engine_get_version(void)`（NBL shim 签名 `pFv`）
- `browser_engine_get_param_by_id`：`char *browser_engine_get_param_by_id(int32_t, int32_t *)`（NBL shim 签名 `pFip`）
- `browser_engine_free`：`uint32_t browser_engine_free(const char *)`（NBL shim 签名 `IFp`；库内未导出名为 `FreeStr` 的动态符号，`browser_engine_free` 即对应释放接口）

调用使用 `libbox64_dlsym` + `libbox64_call`（标量格式字符串 `p` / `pip` / `Ip`）。未调用 `browser_engine_global_init`、登录、显示或回调注册等可能挂起/有副作用的接口。

## 实测结果摘要

### 1. dynarec=0 / dynarec=1

两种模式均完成：`probe_host` 退出码 `0`，输出 `LIBBOX64_FINI_OK`。

| 项目 | BOX64_DYNAREC=0 | BOX64_DYNAREC=1 |
|---|---|---|
| `libbox64_init()` | 0 | 0 |
| `libbox64_dlopen(libbrowserengine-x86_64.so)` | 成功（非 NULL） | 成功（非 NULL） |
| `dlsym` 符号 | `get_version=0x7fff0013b180`, `get_param_by_id=0x7fff0016cd40`, `browser_engine_free=0x7fff0013b4b0` | 相同 |
| `browser_engine_get_version()` | `"1.3.7.42"` | `"1.3.7.42"` |
| `browser_engine_get_param_by_id(0, &status)` | `status=30`, `str="/home/wgq/.config/baidunetdisk"` | 相同 |
| `browser_engine_free(str)` | `rc=0`, 返回值 0 | 相同 |
| 100 次 `get_param_by_id` + `free` 循环 | `failures=0` | `failures=0` |
| `libbox64_dlclose` | 0 | 0 |
| `libbox64_fini()` | 正常返回 | 正常返回 |
| 退出码 / 信号 / 超时 | `0` / 无 / 无 | `0` / 无 / 无 |

证据日志：

- `build/spikes/real-engine-probe/probe_dyn0.combined`
- `build/spikes/real-engine-probe/probe_dyn1.combined`

**旧 NBL/box64 dynarec 崩溃是否复现：否（本探针未复现）。**
`loong-apps/.../nbl_runtime.c` 注释记录的旧崩溃是“登录后应用运行约 18 秒，在生成的 dynarec 代码中 SIGSEGV”，属于完整 Electron/登录业务路径。本 spike 仅做加载 + `get_version` + 100 次 `get_param_by_id/free` + 析构，未触发该路径；dynarec=1 在该最小探针上行为与解释器一致。因此不能据此断言旧 dynarec 崩溃已消失，7.2 的真实登录 soak 仍需同时跑 dynarec=0/1 并保留 `BOX64_DYNAREC=0` 回退。

### 2. 真实库加载依赖问题（已定位并规避）

首次试探未设置 `BOX64_PREFER_EMULATED=1` 时，`dlopen(libbrowserengine-x86_64.so)` 返回 NULL，stderr 大量缺失符号（如 `gtk_about_dialog_set_authors`、`g_object_bind_property_full`、`pango_direction_get_type`、`cairo_user_font_face_set_*`、`g_file_*_async`），涉及 `/opt/baidunetdisk/libgtkmm-2.4.so.1`、`libglibmm`、`libpangomm`、`libgiomm`、`libcairomm` 等。原因是宿主/包装库符号集与这些 emulated x86 库期望不一致。
加入 `BOX64_PREFER_EMULATED=1`（与 `nbl_runtime.c` 的默认设置一致，优先使用 `/usr/gnemul/lat-x86_64` 的 x86 系统库）并保证 guest 库路径完整后，引擎加载成功。该结论是后续 5.x loader 策略与 7.2 真实库接入的直接输入：**应用目录的 libgtkmm/glibmm/pangomm/giomm/cairomm 等需要与 gnemul x86 系统库配合，且必须优先 emulated 系统库，不能误用不完整的宿主 wrapped 库。**

### 3. 宿主信号 handler 覆盖观测

探针在 `dlopen(libbox64.so)` 之前为 SIGSEGV/SIGBUS/SIGILL/SIGABRT/SIGUSR1/SIGTERM 安装自定义 `SA_SIGINFO` handler（flags `0x10000004`，即 `SA_SIGINFO|SA_RESTART`），并在关键节点查询 `sigaction`：

| 时点 | SIGSEGV/BUS/ILL/ABRT | SIGUSR1/SIGTERM |
|---|---|---|
| 安装自定义后、dlopen libbox64 前 | 自定义 handler `0x...1740`，flags `0x10000004` | 自定义，flags `0x10000004` |
| dlopen libbox64 后、init 前 | 未被改动 | 未被改动 |
| `libbox64_init()` 后 | **全部被覆盖**为 box64 handler（地址 `0x7fffe84650b8`，位于 libbox64 映射区），flags 变为 `0x50000004`（增加 `SA_NODEFER`） | 保持自定义，flags `0x10000004` |
| 加载真实引擎后 / 调用 API 后 | 仍为 box64 handler | 仍为自定义 |
| `libbox64_fini()` 后 | **被重置为 `SIG_DFL`**，未恢复宿主原自定义 handler；mask 非空（`0x10000000`） | 仍为自定义 |

结论（供 6.3b）：基线 box64 `init_signal_helper()` 会无条件覆盖宿主 SIGSEGV/SIGBUS/SIGILL/SIGABRT，`fini_signal_helper()` 只是 `signal(..., SIG_DFL)`，会丢失 Electron/crashpad 预装的崩溃 handler；SIGUSR1/SIGTERM 当前未受影响。weft 嵌入模式必须按 D6 保存原 `sigaction`、仅对同步异常安装 engine handler、链式转发并条件恢复。真实引擎本身加载/调用期间没有进一步篡改宿主信号 handler。

### 4. 地址空间与 ASLR 观测

探针在加载 libbox64/引擎之前用匿名 `mmap(NULL, 64 MiB, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS)` 预留大块宿主映射并填充 0xA5 模式；加载并调用真实引擎后检查模式未被改写，并解析 `/proc/self/maps`：

- guest 高地址区：`0x7fff00000000` 起；引擎 ELF 代码映射为 `0x7fff00000000-0x7fff01144000 r-xp`（`/proc/self/maps` 中带 `libbrowserengine-x86_64.so` 的映射项），随后 `---p`/`r--p`/`rw-p` 分段；其他 guest 库分布在 `0x7fff02000000` 等固定高地址。
- 原生 `libbox64.so` 映射在约 `0x7fffe8000000` 一带（4 个段）。
- dynarec=0：总映射数 340，`start >= 0x10000000000` 的高地址映射 335 个；dynarec=1：总映射数 399，高地址映射 394 个（多出 JIT 代码/数据映射）。
- 64 MiB 宿主预留在 `0x7fffec000000` 或 `0x7fffee000000`，与 guest `0x7fff00000000` 区及 libbox64 映射均无冲突；5 次全新进程（dynarec=0）全部 `premap_overlap=0`、`PREMAP_CHECK unchanged=1`、`get_version=1.3.7.42`、退出码 0、无崩溃。一次运行中内核把相邻匿名 VMA 与预留区合并导致末尾扩展（`0x7fffebdd4000-0x7ffff0000000`），数据未被改动，不是 guest 覆盖宿主。
- 地址稳定性：guest 引擎符号地址 5 次均为 `0x7fff0013b180`；宿主预留映射地址在 `0x7fffec000000` / `0x7fffee000000` 间变化（宿主 ASLR 生效），但未发生与 guest 高地址区的冲突。

结论（供 6.4b）：box64 高地址 guest 区与宿主普通匿名 mmap 当前可以共存；但 guest 与宿主共享同一地址空间，仍必须按 D6/6.4b 在 guest `mmap/mprotect/brk/MAP_FIXED` 路径强制边界并拒绝覆盖宿主映射，不能依赖内核避开。

## 对后续任务的决策输入

- **7.2（真实库接入/冒烟）**：
  - 使用 `browser_engine_get_version`（期望 `1.3.7.42`）、`browser_engine_get_param_by_id(0, &status)`（返回字符串与 status=30）、`browser_engine_free` 作为最小 smoke 探针；真实库导出的是 `browser_engine_free` 而非 `FreeStr`。
  - `dlopen` 必须准备 `/opt/baidunetdisk` + `/usr/gnemul/lat-x86_64` guest 路径并启用 `prefer_emulated=1` 等价策略，否则会因 GTK/GLib/Pango/Cairo 相关库符号缺失失败。
  - 不要在 smoke 中直接调用 `global_init`/登录直到 7.2 的专用登录 HOME/Xvfb soak 用例；本 spike 已验证不调用它们即可加载和调用 API。
- **7.3（dynarec 定位与回退）**：
  - 本最小探针 dynarec=0/1 均通过，未复现旧 NBL 18 秒崩溃，因此旧崩溃需要 7.2/7.3 的真实登录业务 soak 或压力用例复现。
  - 在修复前，真实引擎默认保留 `BOX64_DYNAREC=0` 回退；dynarec=1 作为实验开关。wasm/Electron 场景应记录 dynarec=1 的进程信号、日志、guest PC 映射（JIT 映射数差异可作为辅助证据）。
- **6.3b（信号协同）**：
  - 必须替换 box64 `init_signal_helper` 的无条件 `sigaction(..., NULL)` 覆盖：初始化时保存宿主原 handler/flags，SIGUSR1/SIGTERM 等无关信号不要触碰；同步异常处理不了时转发给保存的原 handler（crashpad 兼容）；卸载时仅当当前 handler 仍是 engine handler 才恢复，不能像基线 `fini_signal_helper` 那样回落到 `SIG_DFL`。
  - `host_dispatch_signal` 模式可由宿主转发给 `weft_handle_signal` 并回退宿主链；测试需覆盖“宿主预装 SIGSEGV/SIGUSR1/SIGTERM → init → 卸载恢复”的完整快照断言。
- **6.4b（内存边界）**：
  - 当前宿主大块匿名映射与 guest 高区不冲突（5/5 稳定），但仍需边界强制与 `MAP_FIXED` 拒绝；注意 guest 与宿主共享地址空间不是安全沙箱。
  - 引擎 `browser_engine_free` 返回的字符串由 guest 分配器/引擎释放路径处理，宿主/guest 所有权按 D6 明确。

## 假设与阻塞

- 探测依赖真实环境目录 `/opt/baidunetdisk` 及其 x86 依赖、guest 根 `/usr/gnemul/lat-x86_64` 已存在且可读；若缺失，脚本按约定在真实库缺失时输出 `[SKIP]` 并返回 0，若库存在但依赖缺失则会在日志中记录 `ENGINE_DLOPEN`/符号错误并仍完成探测记录。
- 未运行完整 Electron 登录/Xvfb soak，也未修改 `third_party/box64` 或其它共享文件；旧 NBL dynarec 崩溃需在 7.2/7.3 的登录场景继续验证。
- 本任务只新增/修改了 `tests/spikes/real_engine_probe.sh` 与 `docs/spikes/real-engine-dynarec.md`。
