# Weft

Weft 是一个面向 **LoongArch64 Linux** 的进程内 x86_64 用户态运行时。它基于 MIT 许可的
[box64](https://github.com/ptitSeb/box64) fork，提供简洁、确定的 C API，用于在 LoongArch64
宿主进程内加载并调用闭源或已有的 x86_64 共享库（`.so`），以及通过嵌入式 helper 启动
x86_64 可执行文件。

Weft 不依赖、不链接、不打包龙芯 NBL 二进制（`libnbl.so` / `libbox64-shared.so`）或
独立 `libbox64.so`，也不预加载 `libpython3.so`。公开接口面向 Linux 生命周期语义，适合
Electron 等需要把 x86_64 引擎库接入原生 LoongArch64 应用的场景。

## 特性概览

- **进程内执行**：x86_64 共享库与宿主 LoongArch64 进程共享地址空间，无需 RPC 进程桥或
  socket 协议。
- **稳定 C ABI**：`libweft.so` 精确导出 16 个 `weft_*` 公开符号（`weft.map` 白名单 +
  `local: *;`），配置/结构体带 `struct_size`/`abi_version` 握手。
- **签名驱动调用桩**：通过 NBL 风格签名字符串（如 `iFii`、`pFp`）自动完成 SysV
  x86_64 / LoongArch64 ABI 参数布局、返回值、结构体与变参打包。
- **宿主桥接**：支持 `weft_register_hostfunc*`、`weft_register_hostdata`、
  `weft_unregister_hostfunc`，并按入口地址和签名建立 guest → host 回调桥。
- **可配置引擎**：显式 `library_paths`、dynarec 开关、trace/log 路径、guest 信号协作模式、
  guest 栈大小与退出策略（`WEFT_EXIT_LINUX` / `WEFT_EXIT_PARK` /
  `WEFT_EXIT_RETURN_ERROR`）。
- **嵌入式 guest exec**：支持 guest `execve`/`execvpe`/`posix_spawn` 等调用，通过同目录
  `weft-exec` 与私有 memfd 协议传递配置和 guest `argv`/`envp`，执行 x86_64 helper。
- **完整运行时适配**：受保护的 guest 栈、宿主信号共存与链式转发、guest 内存边界与
  `MAP_FIXED` 保护、guest `fork`/`pthread_atfork`/TLS/`atexit` 清理、
  `pthread_once` 异常退出恢复、LA64 dynarec spill/信号帧一致性。
- **可复现打包**：生成 stripped SDK tarball 与 `.deb`，并校验导出符号、依赖、`$ORIGIN`
  加载、RPATH 与负向场景。

## 架构

```text
宿主 LoongArch64 应用
        │
        ├─ include/weft.h
        ▼
   libweft.so                        公开 C API（16 个导出）
        │  $ORIGIN 确定性加载（不走LD_LIBRARY_PATH）
        ▼
   libweft-engine.so                 内部引擎（box64 fork，14 个允许接口）
        │
        ├─ ELF 加载 / 符号解析 / 重定位 / IFUNC
        ├─ 签名调用桩与 libffi closure
        ├─ 回调 bridge（AddBridge + alternate COW 快照）
        ├─ 信号转发 / guest 内存与栈边界 / TLS 与清理
        ▼
   x86_64 guest .so                 运行在同一进程地址空间
        │
        └─ exec*/posix_spawn* ──► weft-exec（同目录，DT_RPATH=$ORIGIN）
                                      └─ 嵌入式 guest 可执行文件
```

### 主要产物

| 产物 | 说明 |
| --- | --- |
| `build/libweft.so` | 公开 API 动态库，导出精确 16 个 `weft_*` |
| `build/libweft-engine.so` | 嵌入式 box64 引擎内部库（由 `third_party/box64` 的 `weft-engine` target 构建） |
| `build/weft-exec` | guest x86_64 可执行文件启动器，需与引擎同目录部署 |

`libweft.so` 与 `libweft-engine.so` 必须由同一 Weft 版本构建并放在同一目录，通过
`$ORIGIN` 成对加载；不支持 mixed-build。

## 环境要求

- LoongArch64 Linux（当前主要目标：Loongnix 25 / Debian trixie）
- CMake ≥ 3.19，支持 C11 与汇编的 GCC/Clang 工具链
- 系统 `libffi` 开发/运行库（`libffi8`，如 `libffi-dev`）
- `pthread`、`libdl`、`libm`
- 可选：`zig`（编译 x86_64 guest 测试夹具）、`dpkg-deb`、`strip`、`nm`、`readelf`、`file`
- 初始化子模块需要访问 `third_party/box64`：

```bash
git submodule update --init --recursive
```

## 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
```

根 CMake 会通过 `cmake/WeftEngine.cmake` 自动配置并编译 `third_party/box64` 的
`weft-engine` target，并把 `libweft.so`、`libweft-engine.so` 与 `weft-exec` 输出到
`build/`。`build/box64/` 只是自动管理的子构建目录。

可选构建变量：

- `-DWEFT_PREBUILT_ENGINE=/path/libweft-engine.so`：复用预编译引擎，跳过 box64 构建；
- `-DWEFT_SKIP_ENGINE_BUILD=ON`：跳过 box64 构建，但要求构建输出目录已有引擎库；
- `-DWEFT_ENGINE_BUILD_DIR=/path`：复用已有 box64 子构建目录中的对象；
- `-DWEFT_BOX64_SOURCE_DIR=/path` / `-DWEFT_ENGINE_OUTPUT_DIR=/path`：覆盖子模块与输出路径。

只构建/验证公开库时可使用：

```bash
cmake -S . -B build-verify -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DWEFT_PREBUILT_ENGINE="$PWD/build/libweft-engine.so"
cmake --build build-verify --target weft -j
```

## 快速使用

```c
#include <dlfcn.h>
#include <stdio.h>
#include "weft.h"

int main(void) {
    /* NULL 使用默认配置；也可显式填写 weft_config 并设置 struct_size/abi_version */
    weft_ctx *w = weft_load(NULL);
    if (!w) {
        fprintf(stderr, "weft_load failed\n");
        return 1;
    }

    void *h = weft_dlopen(w, "/path/to/libexample.so", RTLD_NOW);
    if (!h) {
        fprintf(stderr, "weft_dlopen failed: %s\n", weft_dlerror(w));
        weft_unload(w);
        return 1;
    }

    /* "iFii" = 返回 int32、参数 (int32, int32) 的 C 函数 */
    int (*add)(int, int) =
        (int (*)(int, int))weft_dlsym_with_signature(w, h, "add", "iFii");
    if (!add) {
        fprintf(stderr, "dlsym failed: %s\n", weft_dlerror(w));
        weft_dlclose(w, h);
        weft_unload(w);
        return 1;
    }

    printf("add(2, 3) = %d\n", add(2, 3));

    weft_dlclose(w, h);
    weft_unload(w);
    return 0;
}
```

编译：

```bash
cc example.c -Iinclude -Lbuild -lweft -Wl,-rpath,"$PWD/build" -o example
./example
```

### 配置结构

`weft_config` 定义于 `include/weft_types.h`，主要字段：

| 字段 | 说明 |
| --- | --- |
| `library_paths` | 显式 guest 库搜索路径（`:` 分隔）；NULL/空使用默认策略，不读取宿主 `LD_LIBRARY_PATH` |
| `dynarec` | `0` 解释器，`1` dynarec，`-1` 默认 |
| `trace` | 是否启用 trace/log（0/1） |
| `log_path` | 可选日志文件路径 |
| `exit_policy` | `WEFT_EXIT_LINUX`（默认）、`WEFT_EXIT_PARK`、`WEFT_EXIT_RETURN_ERROR` |
| `host_dispatch_signal` | 是否把信号分发给宿主 handler（0/1） |
| `guest_stack_size` | guest 线程栈大小；0 为默认值，有效范围 64 KiB–1 GiB |
| `struct_size` | 必须等于 `sizeof(weft_config)` |
| `abi_version` | 必须等于 `WEFT_ABI_VERSION` |

## 公开 API 概览

头文件：`include/weft.h`、`include/weft_types.h`。完整语义见 [`docs/api.md`](docs/api.md)。

- **生命周期**：`weft_load`、`weft_unload`
- **加载与符号**：`weft_dlopen`、`weft_dlclose`、`weft_dlsym`、
  `weft_dlsym_with_signature`、`weft_method_stub`、`weft_dlinfo`、`weft_dlerror`
- **宿主桥接**：`weft_register_hostfunc`、`weft_register_hostfunc_with_callback`、
  `weft_register_hostfunc_with_callback_arg`、
  `weft_register_hostfunc_with_vaargs_policy`、`weft_register_hostdata`、
  `weft_unregister_hostfunc`
- **信号转发**：`weft_handle_signal`

签名格式说明：`v` void、`i` int32、`I` uint32、`l` int64、`L` uint64、`p` 指针、
`f` float、`d` double、`D` long double、`B/b` uint8/int8、`S/s` uint16/int16；
`F` 分隔返回值与参数列表。

## 嵌入式 guest exec

当宿主进程内嵌加载真实 x86_64 引擎（例如 Electron 场景）时，guest 代码调用
`execve`、`execvpe`、`posix_spawn` 等需要启动 guest helper（如后台服务进程）。Weft 会：

- 在同一目录解析 `weft-exec`（`dladdr` + `realpath`，不通过 `PATH` 回退，缺失或失效
  fail-closed 返回 `ENOENT`）；
- 通过私有 memfd/高编号 fd 协议传递配置与 guest `argv`/`envp`/`argv0`，不污染 guest
  环境（不注入 `WEFT_EXEC_*`/`BOX64_ARG0`）；
- 在父侧完成权限、ELF 架构、setuid/setgid、PATH、shebang、直接依赖存在性等预检，并让
  可预检失败在调用进程返回 `-1`/`errno`；
- 通过状态通道同步 `posix_spawn` 的加载结果并回收失败子进程；
- 在 helper 中继续使用与父进程一致的显式 `library_paths` / dynarec / 信号 / 栈配置。

`weft-exec` 仅依赖 `libweft-engine.so` 与宿主 `libc.so.6`，使用 `$ORIGIN` 的
`DT_RPATH`（拒绝 `DT_RUNPATH`，避免 `LD_LIBRARY_PATH` 劫持）。

## 打包与安装

`packaging/build_package.sh` 从已有 `build/` 产物生成可复现的 SDK 与 Debian 包：

```bash
packaging/build_package.sh              # SDK tarball + .deb
packaging/build_package.sh --deb-only   # 仅 .deb
packaging/build_package.sh --sdk-only   # 仅 SDK tarball
```

打包 staging 会对副本执行：

- `strip --strip-unneeded`：`libweft.so`、`libweft-engine.so`
- `strip --strip-all`：`weft-exec`

输出位于 `build/packaging/`：

- `weft-sdk-<version>-loongarch64.tar.gz`
- `weft_<version>_loong64.deb`

两者 payload 一致（12 个文件：库、`weft-exec`、头文件与文档），不包含 NBL/box64
二进制或源码。安装：

```bash
sudo apt install ./build/packaging/weft_0.1.0_loong64.deb
```

卸载：

```bash
sudo apt remove weft
```

`build/` 下的产物保持未 strip 以便调试；SDK/.deb 中的二进制已 strip 且经确定性校验。
详见 [`docs/packaging.md`](docs/packaging.md)。

## 测试与验证

```bash
# 单元测试（CTest）
cmake --build build -j
ctest --test-dir build --output-on-failure

# 根构建 smoke：导出符号、$ORIGIN 加载与 LD_LIBRARY_PATH 隔离
tests/spikes/run_root_build_smoke.sh build

# 端到端初始套件（需 zig 编译 x86_64 guest 夹具）
tests/initial/run_all.sh

# 单 suite 示例
tests/initial/suites/guest_exec/run.sh
tests/initial/suites/errno/run.sh
tests/initial/suites/pthread_once/run.sh
tests/initial/suites/dynarec_signal/run.sh

# sanitizer / stress
tests/sanitizer/run_sanitizers.sh
tests/sanitizer/run_sanitizers.sh --stress --plain

# 打包产物与负向自检
packaging/verify_package.sh
tests/packaging/verify_package_selftest.sh

# LA64 信号帧布局与 spill 宏守卫
tests/spikes/check_la64_offsets.sh
```

真实 x86_64 引擎 smoke（需要本机存在 `/opt/baidunetdisk/libbrowserengine-x86_64.so`；
缺失时显式 `[SKIP]`）：

```bash
tests/real/run_browser_engine.sh --smoke --dynarec 1
```

性能基准：

```bash
tests/perf/bench_calls.sh --skip-suites --dynarec 1
```

测试分层、TDD 约定、消毒器跳过策略与实测记录见 [`docs/testing.md`](docs/testing.md)
与 [`docs/acceptance.md`](docs/acceptance.md)。

## 目录结构

```text
include/         公开头文件（weft.h / weft_types.h / weft_engine.h 等）
src/
  abi/           SysV ABI 参数分类与打包
  api/           公开 C API 实现
  bridge/        hostfunc/hostdata 与回调 bridge
  loader/        ELF/动态库加载策略与 dlopen/dlclose
  registry/      符号/函数 token 注册表
  signal/        信号转发与 ucontext 适配
  runtime/       上下文、线程、fork、内存、错误、日志、errno 边界
  stub/          libffi closure 与调用桩
compat/          NBL 兼容适配层（可选构建）
docs/            架构、API、退出、打包、测试、真实引擎与性能文档
openspec/        OpenSpec 变更规格与归档
tests/           单元、端到端、spike、real、perf、sanitizer、stress 与打包测试
packaging/       SDK/.deb 构建与校验脚本
tools/           weft-exec 启动器与依赖检查工具
cmake/           CMake 模块（sources/engine/tests/sanitizers）
third_party/     box64 子模块（MIT）
```

## 设计边界与已知限制

- **不是安全沙箱**：guest 与宿主共享地址空间；内存保护用于防止 guest 误伤宿主映射，不能
  抵御恶意 guest。不可信 guest 请使用独立进程/容器隔离。
- **生命周期契约**：卸载/注销后旧 handle、旧 stub、旧 bridge、旧回调指针立即失效，再次
  使用属调用方 UB；不提供 `WEFT_ERR_BUSY` 活动 pin 或并发卸载等待协议，调用方需保证
  合法顺序与静默条件。
- **架构**：当前以 LoongArch64 为主；其他架构的引擎构建适配需按项目 CMake/文档确认。
- **真实业务限制**：真实闭源引擎的上传、下载、分享、同步、播放器等按账号手动验证；
  `libbrowserengine-x86_64.so` 相关测试需要本机安装该库。
- **x87**：保留必要的 80-bit 精度与返回值路径，不承诺完整 x87 指令/异常标志/
  transcendental 语义覆盖。
- **32 位 guest**：不提供 32 位/multiarch 包；guest 目标以 x86_64 为主。

## 文档

- [`docs/architecture.md`](docs/architecture.md) — 架构、产物、box64 补丁边界与内部机制
- [`docs/api.md`](docs/api.md) — 公开 API 与内部接口契约
- [`docs/exit.md`](docs/exit.md) — guest 退出策略与清理语义
- [`docs/packaging.md`](docs/packaging.md) — 构建、打包、安装、许可证审计与回滚
- [`docs/testing.md`](docs/testing.md) — 测试分层、TDD、消毒器与压力矩阵
- [`docs/acceptance.md`](docs/acceptance.md) — 最终验收记录
- [`docs/real-browserengine.md`](docs/real-browserengine.md) — 真实 x86_64 引擎接入与验证
- [`docs/perf.md`](docs/perf.md) — 性能基准与记录
- [`docs/nbl-migration.md`](docs/nbl-migration.md) — 从 NBL 迁移说明
- [`docs/review-findings.md`](docs/review-findings.md) — 审查发现与处置记录

## 许可证

- Weft 自身代码与本仓库 `THIRD-PARTY-NOTICES.txt` 见仓库根目录。
- `third_party/box64` 为 MIT 许可（版权归 box64 作者），详见
  `third_party/box64/LICENSE`。
- 运行时依赖系统 `libffi`（MIT-like）与 glibc，不随本仓库分发其二进制；打包产物中的许可
  文本见 [`packaging/Weft-NOTICE.txt`](packaging/Weft-NOTICE.txt) 与
  `docs/packaging.md`。
