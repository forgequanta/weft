# Weft 打包与许可证审计

本文档说明 Weft 的构建依赖、SDK tarball / Debian `.deb` 产物结构与内容、安装/卸载、验证脚本、许可证清单、版本/ABI/回滚策略以及已知限制。对应 `openspec/changes/weft-runtime-simplification/` 的打包验收与任务 7.3 文档同步语境。

## 1. 构建依赖与环境

当前打包面向本机 LoongArch64 / Loongnix 25（glibc 2.43），只读取已有构建产物，不修改系统库、不需要 root：

| 依赖 | 用途 | 本机实测 |
| --- | --- | --- |
| `build/libweft.so` | 公开 API 动态库 | 由标准根 CMake 构建生成（`weft` target） |
| `build/libweft-engine.so` | box64 派生嵌入式引擎（内部实现库） | 由标准根 CMake 经 `cmake/WeftEngine.cmake` 自动构建 box64 `weft-engine` 并输出到 `build/`；也可通过 `WEFT_PREBUILT_ENGINE` 复用已有预编译产物 |
| `dpkg-deb` | 构建/检查 `.deb` | 1.22.21；缺失时 `build_package.sh` 自动回退 `ar` + `tar` 手工构造 |
| `tar` / `gzip` | 构建 SDK tarball | GNU tar 1.35 / gzip 1.13 |
| `ar` | 无 `dpkg-deb` 时的 `.deb` 回退 | GNU binutils `ar` |
| `zig` | `verify_package.sh` 编译 x86_64 guest 夹具 | 0.17.1（`tests/initial/build_guest.sh`） |
| `cc`, `nm`, `readelf`, `ldd`, `file`, `sha256sum` | smoke 与审计 | 系统工具 |
| 系统 `libffi.so.8`（`libffi8` 3.4.8-2，MIT-like） | 运行时依赖，不随包分发 | `/usr/lib/loongarch64-linux-gnu/libffi.so.8` |

构建命令（在仓库根执行；标准根 CMake 通过 `cmake/WeftEngine.cmake` 的 `ExternalProject` 自动配置并构建 `third_party/box64` 的 `weft-engine` target，把 `libweft.so` 与 `libweft-engine.so` 输出到同一构建目录；`build/box64/` 只是自动管理的引擎子构建目录，不需要也不要另行手工配置 `cmake -S third_party/box64 -B build/box64`。`third_party/box64` 子模块缺失或引擎配置/编译失败会使根构建非零失败并给出诊断。打包脚本只读取已有产物，不会重建引擎，若 `build/libweft*.so` 缺失会给出提示并退出）：

```sh
cd /home/wgq/workspace/weft
rm -rf build
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
test -f build/libweft.so && test -f build/libweft-engine.so
```

干净目录/非默认构建目录也可用于打包验收（`verify_package.sh` 与 `build_package.sh` 都识别 `WEFT_BUILD_DIR`，默认 `<repo>/build`）：

```sh
rm -rf build-doc-clean
cmake -S . -B build-doc-clean -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-doc-clean -j
WEFT_BUILD_DIR="$PWD/build-doc-clean" packaging/verify_package.sh
```

仅验证根仓或复用已有引擎产物时，可跳过 box64 全量构建（默认不设置选项时仍是干净源码构建）：

```sh
cmake -S . -B build-verify -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DWEFT_PREBUILT_ENGINE="$PWD/build-clean/libweft-engine.so"
cmake --build build-verify --target weft -j
```

- `WEFT_PREBUILT_ENGINE=/path/libweft-engine.so`：不调用 box64，复制该产物到 `WEFT_ENGINE_OUTPUT_DIR` 并提供 `weft-engine` 目标。
- `WEFT_SKIP_ENGINE_BUILD=ON`：不调用 box64，但要求 `WEFT_ENGINE_OUTPUT_DIR/libweft-engine.so` 已存在。
- `WEFT_ENGINE_BUILD_DIR`：可指向已有 box64 子构建目录以复用已编译对象；若完全不想触发 box64 编译，应使用 `WEFT_PREBUILT_ENGINE`。

打包脚本：

```sh
packaging/build_package.sh              # 同时生成 SDK tarball 与 .deb
packaging/build_package.sh --sdk-only   # 只生成 SDK tarball
packaging/build_package.sh --deb-only   # 只生成 .deb
```

环境变量覆盖：`WEFT_BUILD_DIR`（默认 `<repo>/build`）、`WEFT_PACKAGE_DIR`（默认 `<build>/packaging`）、`WEFT_VERSION`（默认从 `CMakeLists.txt` 解析为 `0.1.0`）、`WEFT_DEB_ARCH`（默认 `dpkg --print-architecture`，本机 `loong64`）、`WEFT_TAR_ARCH`（默认 `uname -m` 归一化，本机 `loongarch64`）、`SOURCE_DATE_EPOCH`（默认 `1765929600`）。脚本均使用 `set -euo pipefail`，暂存目录在 `mktemp -d` 中并在退出时清理；重复运行会覆盖输出为完全相同的内容（固定 mtime、owner/group=0、排序 tar、`gzip -n`，`.deb` 由 `dpkg-deb --root-owner-group` 构建）。输出目录 `build/packaging/` 位于已忽略的 `build/` 下，不提交二进制/大文件。

## 2. 产物、结构与内容

产物位于 `build/packaging/`：

| 产物 | 说明 |
| --- | --- |
| `weft-sdk-0.1.0-loongarch64.tar.gz` | SDK tarball，顶层目录 `weft-sdk-0.1.0-loongarch64/`，含 `usr/local/...` 与 `MANIFEST.sha256`（约 24 MiB） |
| `weft_0.1.0_loong64.deb` | Debian 包（Architecture 取自 `dpkg --print-architecture`，使用 `dpkg-deb` 压缩约 14 MiB；无 `dpkg-deb` 的 `ar` 回退约 24 MiB） |

两者 payload 完全一致，仅 12 个允许文件（`.deb` 额外有 `DEBIAN/{control,postinst,postrm}`；SDK 额外有 `MANIFEST.sha256`）：

```text
usr/local/lib/libweft.so
usr/local/lib/libweft-engine.so
usr/local/lib/weft-exec
usr/local/include/weft.h
usr/local/include/weft_types.h
usr/local/include/weft_engine.h
usr/local/share/doc/weft/THIRD-PARTY-NOTICES.txt
usr/local/share/doc/weft/LICENSE.box64.txt
usr/local/share/doc/weft/WEFT-NOTICE.txt
usr/local/share/doc/weft/README.md
usr/local/share/doc/weft/packaging.md
usr/local/share/doc/weft/nbl-migration.md
```

SDK 结构：

```text
weft-sdk-0.1.0-loongarch64/
  MANIFEST.sha256                       # usr/ 下文件的 sha256 清单
  usr/local/lib/libweft.so
  usr/local/lib/libweft-engine.so
  usr/local/include/weft.h
  usr/local/include/weft_types.h
  usr/local/include/weft_engine.h
  usr/local/share/doc/weft/...
```

`.deb` 控制信息（`Weft Maintainers <weft@localhost>`）：

```text
Package: weft
Version: 0.1.0
Section: libs
Priority: optional
Architecture: loong64
Depends: libc6 (>= 2.38), libffi8
Maintainer: Weft Maintainers <weft@localhost>
Installed-Size: <du 计算>
Description: Native LoongArch64 x86_64 dynamic loader runtime (Weft)
 ...
```

`postinst` 仅在真实安装的 `configure` 阶段尝试 `ldconfig`（失败不致命）；`postrm` 在 `remove`/`purge` 时尝试 `ldconfig`。验证过程只使用 `dpkg-deb -x` 解包到临时目录，不执行维护脚本、不写入 `/usr/local`。

`libweft.so` 不 `DT_NEEDED` 引擎库，而是在运行时（`weft_load` 等路径）从自身 `$ORIGIN` 以 `dlopen(..., RTLD_NOW | RTLD_LOCAL)` 加载同目录的 `libweft-engine.so`；因此两个库必须同目录部署。`libweft.so` 的 NEEDED 仅系统库（`libffi.so.8`、`libm.so.6`、`libc.so.6`、`ld-linux-loongarch-lp64d.so.1`），`libweft-engine.so` 的 NEEDED 仅 `libc.so.6`、`ld-linux-loongarch-lp64d.so.1`、`libm.so.6`、`libresolv.so.2`；均无 `libbox64.so`/`libbox64-shared.so`/`libnbl.so`/`libpython3.so`。

## 3. 安装与卸载

以下命令均以仓库根为当前目录；验证脚本不执行这些需要 root 的步骤。

### 3.1 Debian 包

```sh
# 安装（任选其一）
sudo apt install ./build/packaging/weft_0.1.0_loong64.deb
# 或
sudo dpkg -i build/packaging/weft_0.1.0_loong64.deb

# 查看包信息/文件清单/动态库依赖
dpkg-deb -I build/packaging/weft_0.1.0_loong64.deb
dpkg-deb -c build/packaging/weft_0.1.0_loong64.deb
ldconfig -p | grep -E 'libweft(-engine)?\.so'

# 卸载（保留配置/彻底移除）
sudo dpkg -r weft
sudo dpkg -P weft
```

### 3.2 SDK tarball

```sh
# 解包到临时目录查看
TMPD=$(mktemp -d)
tar -xzf build/packaging/weft-sdk-0.1.0-loongarch64.tar.gz -C "$TMPD"
(cd "$TMPD/weft-sdk-0.1.0-loongarch64" && sha256sum -c MANIFEST.sha256)

# 系统安装（需要 root；会写入 /usr/local，请先确认不覆盖已有部署）
sudo cp -a "$TMPD/weft-sdk-0.1.0-loongarch64/usr/local/." /usr/local/
sudo ldconfig

# 不安装系统、仅用临时 prefix 运行（编译宿主时指向 prefix）
PREFIX="$TMPD/weft-sdk-0.1.0-loongarch64/usr/local"
cc -std=c11 -O2 -I"$PREFIX/include" your_host.c \
    -L"$PREFIX/lib" -Wl,-rpath,"$PREFIX/lib" -Wl,--no-as-needed -lweft -o "$TMPD/your_host"
# 运行时无需 LD_PRELOAD/LD_LIBRARY_PATH：RPATH 指向 prefix，libweft 从 $ORIGIN 找到同目录 engine

# SDK 卸载：删除 /usr/local 下对应文件后执行 sudo ldconfig
rm -rf "$TMPD"
```

`verify_package.sh` 的 smoke 正是上述临时 prefix 流程的自动化版本：分别解包 SDK 与 `dpkg-deb -x` 解包 `.deb`，编译一个小宿主仅链接 staged `libweft.so`，用 `zig` 编译 `tests/initial/guest_basic.c`，调用 `weft_load`/`weft_dlopen`/`weft_dlsym_with_signature("add","iFii")` 验证 `add(3,4)==7`、`weft_dlclose`、`weft_unload`，并通过 `dl_iterate_phdr` + `realpath` 确认加载的是 staged `prefix/lib/libweft-engine.so`（而非 `build/` 下的库）。

## 4. 验证脚本与审计内容

```sh
packaging/verify_package.sh
packaging/verify_package.sh --check-artifacts <libweft.so> <libweft-engine.so>
WEFT_BUILD_DIR="$PWD/build-doc-clean" packaging/verify_package.sh
tests/packaging/verify_package_selftest.sh
```

`verify_package.sh` 返回 0 并打印 `[PASS]` 摘要，失败打印 `[FAIL]` 并返回非 0；默认模式生成并审计完整 SDK/.deb（13 项检查），`--check-artifacts <libweft.so> <libweft-engine.so> [weft-exec]` 对给定产物执行第 6/7 项的精确动态依赖/符号白名单与可选 `weft-exec` NEEDED/DT_RPATH 校验，供快速产物检查与负向夹具使用。`tests/packaging/verify_package_selftest.sh` 在临时目录编译假共享库/假 `nm` 输出并伪造 `DT_NEEDED`/传递 `ldd` 依赖，验证公开 16 导出精确匹配、内部引擎显式允许列表（缺失符号报错、未授权导出拒绝、不是固定数量检查）、`my_*`/`my32_*`、未授权 LOCAL、非 `$ORIGIN` 的 RPATH/RUNPATH、`weft-exec` 的 `DT_RUNPATH`/构建目录 RPATH/多余 NEEDED/缺失产物、`weft.map` 额外 wildcard 导出以及 `libbox64`/`libbox64-shared`/`libnbl`/`libpython3` 依赖都会被非零拒绝。实际检查项：

1. **输入许可证/NBL 审计**：`THIRD-PARTY-NOTICES.txt` 含完整 box64 MIT 条款（版权、许可授予、声明保留条件、免责声明）与 NBL 不包含声明；`third_party/box64/LICENSE` 完整；`packaging/` 下无 ELF 二进制、无 `libnbl*`/`libbox64*` 文件名。
2. **可重复构建**：删除 `build/packaging/` 后连续运行 `build_package.sh` 两次，比较两份产物的 sha256，必须完全一致；输出目录仅含两个预期产物。
3. **产物清单**：SDK（12 文件 + `MANIFEST.sha256`，并校验 MANIFEST）与 `.deb` data（12 文件）精确匹配允许清单；无 `libnbl.so`/`libbox64-shared.so`/`libbox64.so`、无 `third_party/box64` 源码、无 `openspec/`、无 `tests/` 测试二进制；`.deb` control 仅 `control`/`postinst`/`postrm`，`dpkg-deb -I/-c` 可读（无 `dpkg-deb` 时用 `ar`/`tar` 回退验证）。
4. **二进制文件审计**：解包树中除两个库与 `weft-exec` 可执行文件外没有任何 ELF；两个库为 ELF shared object、`weft-exec` 为 ELF executable；打包 staging 会对副本执行 `strip --strip-unneeded`（库）与 `strip --strip-all`（`weft-exec`），验证时生成同样的确定性 stripped 参考副本并 `cmp` 逐字节比对，同时确认 payload 中不含 `.symtab`/`.debug_info` 且 `file` 报告 `stripped`，防止被 NBL/box64 二进制替换或回退成未 strip 产物；`build/` 下产物保持未 strip 以便调试。
5. **许可证完整性**：SDK 与 `.deb` 中 `THIRD-PARTY-NOTICES.txt`、`LICENSE.box64.txt`、`WEFT-NOTICE.txt` 分别与仓库原件 `cmp` 一致，且 MIT 五段文本、NBL disclaimer、libffi 说明均在。
6. **动态依赖**：对两个库检查 `readelf -d` 的 `DT_NEEDED` 与 `ldd` 输出，不得出现 `libbox64`、`libbox64-shared`、`libnbl`、`libpython3`（含经间接依赖出现在 `ldd` 中的情况）；`RPATH/RUNPATH` 只能是 `$ORIGIN` 或不存在。`weft-exec` 的 `DT_NEEDED` 只允许宿主 `libc.so.6` 与 `libweft-engine.so`，且必须有且仅有 `$ORIGIN` 的 `DT_RPATH`（拒绝 `DT_RUNPATH`，防止 `LD_LIBRARY_PATH` 抢占 `$ORIGIN`；不得含构建目录）并列入 payload/字节审计；PASS 摘要打印实际 NEEDED 列表作为证明。
7. **符号白名单**：
   - `nm -D --defined-only libweft.so` 必须恰好 16 个公开 `weft_*` 导出（`load/unload/dlopen/dlclose/dlsym/dlsym_with_signature/method_stub/dlinfo/dlerror/register_hostfunc/register_hostfunc_with_callback/register_hostfunc_with_callback_arg/register_hostfunc_with_vaargs_policy/register_hostdata/unregister_hostfunc/handle_signal`），类型为 GLOBAL/WEAK 函数；不得有其它 GLOBAL/WEAK/LOCAL 定义符号。根 `weft.map` 逐项列出这 16 个符号并 `local: *;`，不再使用 `weft_*`/`weft_engine_*` wildcard，因此新增任意 `weft_*` 函数不会自动泄漏。
   - `libweft-engine.so` 是内部实现库，导出不按固定数量验收，而由 `verify_package.sh` 的显式允许列表校验：`ENGINE_REQUIRED_EXPORTS` 中的每个符号都必须存在（缺失即失败并指出符号名），所有 GLOBAL/WEAK（大写类型）导出都必须属于 `ENGINE_ALLOWED_EXPORTS` 白名单，白名单之外的多余导出失败。当前允许列表为 14 个约定接口：`init/cleanup/dlopen/dlsym/dlclose/dlinfo/dlerror/call/make_callback_bridge/set_symbol_resolver/handle_signal/set_callback_dispatcher/invalidate_callback_bridge/exec_main`；内部私有协议演进新增合法导出时，必须同步更新脚本允许列表与本文档，而不是依赖 `weft_*` wildcard 自动泄漏。
   - 引擎 `.dynsym` 中只允许显式列出的 LOCAL（小写 `t`）glue 符号 `calloc`、`dlopen`、`dlsym`、`free`（来自 box64 内部 `guestalloc.c`/`libdl.c` 定义，被引擎 version script 本地化，不对外导出）。脚本按 `ENGINE_ALLOWED_LOCAL_GLUE` 白名单逐项校验，并在文档与输出中记录；其它任何 LOCAL 符号（包括 `my_*`/`my32_*`）以及 `my_*`/`my32_*` GLOBAL/WEAK 符号都会被显式拒绝并返回非零。
   - 上述 4 个引擎 LOCAL glue 的精确说明：它们是 box64 引擎内部替换/包装实现，保留在 `.dynsym` 中为 LOCAL 绑定、不参与动态符号解析；若未来可消除，需同步收缩脚本 `ENGINE_ALLOWED_LOCAL_GLUE` 白名单。
8. **干净安装 smoke**：对 SDK 与 `.deb` 两个临时 prefix 各执行一次（见第 3.2 节），并检查 `ldd` 确认宿主链接的是 staged `libweft.so`；运行环境清除 `LD_PRELOAD`/`LD_LIBRARY_PATH`。
9. **清理与幂等**：所有暂存/解包/临时宿主程序位于 `mktemp -d` 并在退出时删除；不触碰 `build/libweft*.so`、`third_party/box64`、系统库或系统目录。

当前实测输出摘要（完整输出以实际运行 `packaging/verify_package.sh` 为准）：

```text
[INFO] auditing packaging inputs...
[PASS] license/input audit: notices complete, no NBL/box64 binaries in packaging inputs
[INFO] building packages twice to verify repeatability...
[PASS] reproducibility: two clean builds produced identical sha256 hashes
[PASS] artifacts: weft-sdk-0.1.0-loongarch64.tar.gz (<size> bytes), weft_0.1.0_loong64.deb (<size> bytes)
[PASS] deb metadata: dpkg-deb readable, Package=weft Version=0.1.0 Architecture=loong64
[PASS] contents: SDK and deb contain only the allowed 12 payload files (+ SDK manifest)
[PASS] binary audit: only expected ELF shared objects/executable; stripped and byte-identical to deterministic stripped build artifacts; weft-exec RPATH=$ORIGIN
[PASS] deb control archive: only control, postinst, postrm
[PASS] license audit: THIRD-PARTY-NOTICES, box64 MIT LICENSE, Weft notice complete in SDK+deb
[PASS] sdk deps/symbols: libweft.so exports(16): <16 sorted weft_* names>; libweft-engine.so allowed exports(14): <14 sorted allowed weft_engine_* names>; allowed LOCAL glue: calloc dlopen dlsym free; NEEDED libweft.so=[libffi.so.8 libm.so.6 libc.so.6 ld-linux-loongarch-lp64d.so.1] libweft-engine.so=[libc.so.6 ld-linux-loongarch-lp64d.so.1 libm.so.6 libresolv.so.2]
[PASS] deb deps/symbols: libweft.so exports(16): <16 sorted weft_* names>; libweft-engine.so allowed exports(14): <14 sorted allowed weft_engine_* names>; allowed LOCAL glue: calloc dlopen dlsym free; NEEDED libweft.so=[libffi.so.8 libm.so.6 libc.so.6 ld-linux-loongarch-lp64d.so.1] libweft-engine.so=[libc.so.6 ld-linux-loongarch-lp64d.so.1 libm.so.6 libresolv.so.2]
[PASS] smoke guest: tests/initial/guest_basic.c compiled with zig
[PASS] smoke: add(3,4)=7, staged libweft/engine loaded from prefix, unload ok
[PASS] sdk smoke: clean staged install compiled/linked/ran add(3,4)=7 and loaded $ORIGIN engine
[PASS] smoke: add(3,4)=7, staged libweft/engine loaded from prefix, unload ok
[PASS] deb smoke: clean staged install compiled/linked/ran add(3,4)=7 and loaded $ORIGIN engine
PASS: weft packaging verification complete (13 checks)
```

在本机实测约 39 秒完成（含两次完整打包、两个解包树审计、两次 zig guest smoke）。

## 5. 许可证清单

| 组件 | 许可/声明 | 是否随包分发 | 位置 |
| --- | --- | --- | --- |
| Weft（`libweft.so`、头文件、文档） | Weft project notice（本项目自有代码；无额外第三方代码） | 是 | `usr/local/share/doc/weft/WEFT-NOTICE.txt` |
| box64（`libweft-engine.so` 派生自 `third_party/box64` fork，基线 `f9d704df57af33b0c4409cb00e9ef4cb46a2e648`） | MIT License，Copyright (c) 2020 ptitSeb | 是（仅编译后的引擎库 + 许可证文本，不含源码） | `usr/local/share/doc/weft/LICENSE.box64.txt`、`THIRD-PARTY-NOTICES.txt` |
| box64 源树内附加第三方声明 | 见 `third_party/box64/THIRD-PARTY-NOTICES.txt`（若存在） | 未随包复制源码；根 notices 指向源树 | `THIRD-PARTY-NOTICES.txt` 说明 |
| libffi | MIT-like；系统库 `libffi8` 3.4.8 | **否**，作为运行时系统依赖（`Depends: libffi8`） | `THIRD-PARTY-NOTICES.txt` 说明 |
| 龙芯 NBL（`libnbl.so`、`libbox64-shared.so` 等） | 不复制、不链接、不分发、不依赖 | **否** | `THIRD-PARTY-NOTICES.txt` 的 NBL disclaimer、`WEFT-NOTICE.txt` |
| `libbox64.so` | box64 fork 独立共享库构建产物，Weft 不链接/不打包 | **否** | 验证脚本禁止出现其名称/依赖 |

未修改仓库根 `THIRD-PARTY-NOTICES.txt`；`packaging/Weft-NOTICE.txt` 为新增的 Weft 声明副本，随包安装到 `usr/local/share/doc/weft/`。

## 6. 版本、ABI 与回滚策略

- **版本**：CMake 项目版本 `0.1.0`，打包脚本自动读取并支持 `WEFT_VERSION` 覆盖；Debian 包名 `weft`，架构字段使用系统 `dpkg --print-architecture`（`loong64`），SDK 文件名使用归一化 `loongarch64`。
- **ABI**：公开 ABI 为 `libweft.so` 的 16 个 `weft_*` C 符号与 `include/weft*.h` 结构布局（`weft_config`/`weft_status`/`weft_exit_policy`/`weft_guest_regs` 等）；`weft_config` 调用前必须设置 `struct_size == sizeof(weft_config)` 与 `abi_version == WEFT_ABI_VERSION`，旧布局/缺字段初始化会被显式拒绝。`libweft-engine.so` 为内部实现库/内部 ABI（当前允许列表含 14 个 `weft_engine_*` 导出，config 同样带 `struct_size`/`abi_version`），必须与 `libweft.so` 使用同一 Weft 构建/私有协议版本成对部署，不支持 mixed-build（旧 root + 新 engine 或反向）；根 `weft.map` 逐项白名单 + `local: *;` 锁定公开 16 导出，内部引擎导出由打包脚本显式允许列表校验并允许随私有协议演进（演进时同步脚本与本文档）。包内不提供 `libweft-nbl-compat.so`（可选兼容层仍按 `docs/nbl-migration.md` 单独构建）。
- **回滚**：
  - 保留现有 `+rpc1`（旧 RPC/运行时）与 `+nbl-dev1`（NBL dev 运行时）包，不卸载/覆盖它们；Weft 安装路径为 `/usr/local`，与系统/应用自带 NBL 运行时可并存，不修改系统库或 NBL 二进制。
  - 若真实库接入或运行失败：移除/回退 Weft 包（`sudo dpkg -r weft` 或删除 `/usr/local` 下对应文件并 `ldconfig`），恢复应用指向旧 `+rpc1`/`+nbl-dev1` 运行时。
  - 若仅 dynarec 路径异常：配置 `weft_config.dynarec = 0` 强制解释器（推荐，显式配置）；兼容环境变量路径可用 `BOX64_DYNAREC=0`（引擎只读兼容，或迁移适配层的 `WEFT_NBL_DYNAREC=0`）作为临时回退。无需替换系统库。
  - 验证/回退全过程不触碰 `third_party/box64` 源码与既有 `build/box64` 基线，不修改 `libbox64.so`/NBL 二进制。
- **部署要求**：`libweft.so`、`libweft-engine.so` 与 `weft-exec` 必须同目录（`/usr/local/lib` 或自定义 prefix 的 `lib`，`weft-exec` 需可执行）；宿主链接 `-lweft`，运行时由 `$ORIGIN` 自动加载引擎，无需 `LD_PRELOAD`，不预加载 `libpython3.so`，不修改宿主 `LD_LIBRARY_PATH`/`environ`。

## 7. 已知限制

- **不打包/不依赖 NBL 与 `libbox64.so`**：不包含 `libnbl.so`、`libbox64-shared.so`、`libbox64.so` 或 box64/NBL 源码；`libweft-engine.so` 仅由 box64 fork 独立 target 编译（无 `libbox64.c`、无 Python 集成）。
- **系统依赖未打包**：依赖宿主 `libc6`（glibc ≥ 2.38；本机 2.43）、`libffi8`（3.4.x）、`libresolv`/`libm` 等基础系统库；不静态链接/不内嵌 libffi。
- **引擎体积大**：`build/` 下 `libweft-engine.so` 约 105 MiB（RelWithDebInfo，含调试信息未 strip），用于本地调试；SDK/.deb payload 在打包 staging 时执行 `strip --strip-unneeded`（库）与 `strip --strip-all`（`weft-exec`），打包后 `libweft-engine.so` 约 30 MiB、`libweft.so` 约 260 KiB、`weft-exec` 约 68 KiB，压缩后仍占数 MiB，这是嵌入完整 box64 翻译器（含 dynarec）的代价。
- **安装到 `/usr/local`**：按任务要求 payload 使用 `/usr/local/{lib,include,share/doc}`；未提供 `/usr/lib` 或 systemd/ld.so.conf 变更；部分发行版需确认 `/usr/local/lib` 在动态链接器缓存路径中（本包 `postinst` 调 `ldconfig`，临时 prefix 使用 RPATH 不依赖）。
- **无沙箱隔离**：Weft 与 guest 共享地址空间，**不是**恶意代码安全沙箱；guest 分配的指针（如 `FreeStr`）须由 guest 分配器释放。
- **卸载/注销契约**：遵循 Linux 生命周期与调用方顺序责任。最终 `weft_unload`/`weft_dlclose` 要求调用方保证无其它线程使用目标上下文/库/调用桩，不提供 `WEFT_ERR_BUSY` 协商、active pin 或等待在途调用；卸载成功后旧句柄、旧调用桩和旧回调立即失效，再次使用属于调用方 UB（可能崩溃）。`weft_unregister_hostfunc` 立即移除注册/符号解析可见性，旧指针同样失效属于调用方 UB；合法并发下仅保留内部线程安全，不承诺旧指针安全失败或返回零值。
- **不提供 32 位/multiarch 包**：仅本机 LoongArch64 原生；guest 可加载 x86_64 ELF `.so`，guest `execve`/`posix_spawn` 的 x86_64 可执行文件由同目录 `weft-exec` guest helper 启动（32 位 x86 可执行文件不支持）。
- **验证不安装系统**：`verify_package.sh` 仅做临时 prefix smoke，不测试真实 `dpkg -i`/`apt` 维护脚本执行路径（`ldconfig` 调用只是无害 best-effort）。
- **CTest / sanitizer 范围**：CTest 20 项带 `TIMEOUT`/`SKIP_RETURN_CODE=77`，`unit_runtime_thread` 134/0；ASan+UBSan stress 15/15 PASS、TSan stress 11 PASS/4 平台 SKIP/0 FAIL（4 个未插桩 box64 engine/JIT/信号路径夹具显式 SKIP，不计 PASS，plain 15/15 与纯 Weft TSan 夹具替代）；sanitizer 仅作用于测试/工具目标，不是发布库无竞争或安全沙箱证明，详见 `docs/testing.md` 第 8 章。
- **真实浏览器引擎床测**：打包本身不依赖 `/opt/baidunetdisk/libbrowserengine-x86_64.so`；任务 7.3 已用该真实库完成 smoke/soak dynarec=0/1 回归（默认 wrapped 表 `libxcb-render`/`libxcb-render-util` 改 emulated 后通过；临时空 HOME 非自动登录业务、`weft-exec` guest helper 生命周期边界等限制保留），详见 `docs/real-browserengine.md`。
